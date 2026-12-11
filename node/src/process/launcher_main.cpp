// davinci-launch REPORT_FD PROGRAM [ARGS...]: gives a new tree its own namespaces, then becomes the app.
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "davinci/process/launcher.hpp"

extern char** environ;

namespace {

using namespace dv::process;

constexpr int kFirstProgramArg = 2;
constexpr unsigned long kViewMountFlags = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RELATIME;
constexpr unsigned long kRuntimeMountFlags = MS_NOSUID | MS_NODEV | MS_RELATIME;
constexpr const char* kUnderlayOptions = "mode=0755,size=4k";
constexpr const char* kRuntimeOptions = "mode=0700";
// As systemd's tmpfiles create /tmp/.X11-unix where it is missing.
constexpr mode_t kX11SocketDirMode = 01777;
constexpr const char* kSharedDirOptions = "mode=0755";
constexpr mode_t kSharedDirMode = 0755;
constexpr mode_t kSharedFileMode = 0644;
constexpr mode_t kMountPointMode = 0600;
constexpr const char* kUdevDataDir = "/run/udev/data";
constexpr const char* kUdevControl = "/run/udev/control";
// The tree's own /dev, as bubblewrap's --dev makes it: these host devices, links, a new devpts and its own shm.
constexpr const char* kDevDir = "/dev";
constexpr const char* kBaseDevices[] = {"/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", "/dev/tty"};
constexpr std::pair<const char*, const char*> kDevLinks[] = {
    {"/dev/stdin", "/proc/self/fd/0"}, {"/dev/stdout", "/proc/self/fd/1"}, {"/dev/stderr", "/proc/self/fd/2"},
    {"/dev/fd", "/proc/self/fd"},      {"/dev/ptmx", "pts/ptmx"},
};
constexpr const char* kPtsDir = "/dev/pts";
constexpr const char* kPtsOptions = "newinstance,ptmxmode=0666,mode=620";
constexpr const char* kShmDir = "/dev/shm";
constexpr const char* kShmOptions = "mode=1777";
// The host's GPUs where it has them, as Flatpak's "dri" permission passes them, and ntsync, which Flatpak always passes.
constexpr const char* kGpuDevices[] = {"/dev/dri",  "/dev/udmabuf", "/dev/nvidiactl", "/dev/nvidia-modeset", "/dev/nvidia-uvm",
                                       "/dev/nvidia-uvm-tools", "/dev/kfd", "/dev/mali", "/dev/mali0", "/dev/umplock",
                                       "/dev/ntsync"};
constexpr const char* kNvidiaGpuPrefix = "/dev/nvidia";
constexpr int kNvidiaGpus = 20;

[[noreturn]] void fail(int report, const std::string& what) {
    std::string msg = std::to_string(errno) + " " + what;
    [[maybe_unused]] ssize_t n = ::write(report, msg.data(), msg.size());
    ::_exit(kLaunchFailedExit);
}

[[noreturn]] void fail_namespace(int report, const std::string& what) {
    fail(report, what + " (" + kNamespaceHint + ")");
}

bool write_file(const char* path, const std::string& text) {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
    ::close(fd);
    return ok;
}

bool write_new_file(const char* path, const std::string& text) {
    int fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, kSharedFileMode);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
    ::close(fd);
    return ok;
}

bool is_directory(const char* path) {
    struct stat st {};
    return path && ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// The tree keeps the node's user id; inside its own user namespace that id maps to itself.
bool map_own_ids(uid_t uid, gid_t gid) {
    return write_file("/proc/self/setgroups", "deny") &&
           write_file("/proc/self/uid_map", std::to_string(uid) + " " + std::to_string(uid) + " 1") &&
           write_file("/proc/self/gid_map", std::to_string(gid) + " " + std::to_string(gid) + " 1");
}

// The tree sees only its own cgroup; the kernel refuses cgroup2 straight onto the host's, so a tmpfs goes between.
void mount_cgroup_view(int report) {
    if (::mount("tmpfs", kCgroupMount, "tmpfs", kViewMountFlags, kUnderlayOptions) != 0 ||
        ::mount("cgroup2", kCgroupMount, "cgroup2", kViewMountFlags, nullptr) != 0) {
        fail_namespace(report, "cannot mount the tree's own cgroup view");
    }
}

// An empty runtime directory hides the user's session bus, systemd's socket and other trees' displays.
void mount_private_runtime_dir(int report) {
    const char* dir = std::getenv(kRuntimeDirVar);
    if (!is_directory(dir)) {
        errno = ENOTDIR;
        fail(report, std::string(kRuntimeDirVar) + " must name a directory");
    }
    if (::mount("tmpfs", dir, "tmpfs", kRuntimeMountFlags, kRuntimeOptions) != 0) {
        fail_namespace(report, "cannot give the tree its own runtime directory");
    }
    ::unsetenv(kSessionBusVar);
}

// Its own X socket directory: the host's is root's, who is nobody in the user namespace, and X servers refuse that.
void mount_private_x11_dir(int report) {
    if (::mkdir(kX11SocketDir, kX11SocketDirMode) != 0 && errno != EEXIST) fail(report, "cannot make the X socket directory");
    if (::mount("tmpfs", kX11SocketDir, "tmpfs", kRuntimeMountFlags, kRuntimeOptions) != 0) {
        fail_namespace(report, "cannot give the tree its own X socket directory");
    }
}

struct Device {
    std::string path;
    std::string kind;
    int fd = -1; // O_PATH, so the host's node stays reachable once the tree's /dev covers it
};

// Holds a host device for the tree; a device every tree gets is skipped where the host lacks it.
void add_device(int report, std::vector<Device>& out, const std::string& path, const std::string& kind, bool required) {
    int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
    if (fd < 0 && !required && errno == ENOENT) return;
    if (fd < 0) fail(report, "cannot find the device " + path);
    out.push_back({path, kind, fd});
}

std::vector<Device> take_devices(int report) {
    std::vector<Device> devices;
    for (const char* path : kBaseDevices) add_device(report, devices, path, kHostClass, false);
    for (const char* path : kGpuDevices) add_device(report, devices, path, kHostClass, false);
    for (int i = 0; i < kNvidiaGpus; ++i) add_device(report, devices, kNvidiaGpuPrefix + std::to_string(i), kHostClass, false);
    const char* list = std::getenv(kDevicesVar);
    std::istringstream lines(list ? list : "");
    ::unsetenv(kDevicesVar);
    for (std::string line; std::getline(lines, line);) {
        auto space = line.find(' ');
        if (space != std::string::npos) add_device(report, devices, line.substr(space + 1), line.substr(0, space), true);
    }
    return devices;
}

void mount_tmpfs(int report, const char* dir, const char* options, const char* what) {
    if (::mount("tmpfs", dir, "tmpfs", kRuntimeMountFlags, options) != 0) fail_namespace(report, std::string("cannot give the tree its own ") + what);
}

// Where a device shows in the tree's /dev: its parent directories, then an empty file or directory to bind onto.
void make_mount_point(int report, const Device& d) {
    struct stat st {};
    if (::fstat(d.fd, &st) != 0) fail(report, "cannot look at the device " + d.path);
    for (size_t at = d.path.find('/', std::strlen(kDevDir) + 1); at != std::string::npos; at = d.path.find('/', at + 1)) {
        if (::mkdir(d.path.substr(0, at).c_str(), kSharedDirMode) != 0 && errno != EEXIST) fail(report, "cannot place the device " + d.path);
    }
    if (S_ISDIR(st.st_mode)) {
        if (::mkdir(d.path.c_str(), kSharedDirMode) != 0 && errno != EEXIST) fail(report, "cannot place the device " + d.path);
        return;
    }
    int file = ::open(d.path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, kMountPointMode);
    if (file < 0 && errno != EEXIST) fail(report, "cannot place the device " + d.path);
    if (file >= 0) ::close(file);
}

// A /dev holding only the basic devices, the host's GPUs and the tree's own devices, as bubblewrap's --dev.
void make_private_dev(int report, const std::vector<Device>& devices) {
    mount_tmpfs(report, kDevDir, kSharedDirOptions, kDevDir);
    for (const auto& d : devices) {
        make_mount_point(report, d);
        std::string source = "/proc/self/fd/" + std::to_string(d.fd);
        if (::mount(source.c_str(), d.path.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) fail_namespace(report, "cannot show the tree " + d.path);
    }
    for (const auto& [link, target] : kDevLinks) {
        if (::symlink(target, link) != 0) fail(report, std::string("cannot link ") + link);
    }
    if (::mkdir(kInputDir, kSharedDirMode) != 0 && errno != EEXIST) fail(report, "cannot make the tree's /dev/input");
    if (::mkdir(kPtsDir, kSharedDirMode) != 0 || ::mount("devpts", kPtsDir, "devpts", MS_NOSUID | MS_NOEXEC, kPtsOptions) != 0) {
        fail_namespace(report, "cannot give the tree its own terminals");
    }
    if (::mkdir(kShmDir, kSharedDirMode) != 0) fail(report, "cannot make the tree's /dev/shm");
    mount_tmpfs(report, kShmDir, kShmOptions, kShmDir);
}

const char* udev_entry(const std::string& kind) {
    if (kind == kJoystickClass) return kJoystickUdevEntry;
    if (kind == kAccelerometerClass) return kAccelerometerUdevEntry;
    if (kind == kTouchpadClass) return kTouchpadUdevEntry;
    if (kind == kOtherInputClass) return kOtherInputUdevEntry;
    return nullptr;
}

// A udev database holding only the tree's input devices, each marked as what it is, so libudev and SDL list exactly
// those.
void show_udev_entries(int report, const std::vector<Device>& devices) {
    mount_tmpfs(report, kUdevDir, kSharedDirOptions, kUdevDir);
    if (::mkdir(kUdevDataDir, kSharedDirMode) != 0) fail(report, "cannot make the tree's udev database");
    if (!write_new_file(kUdevControl, "")) fail(report, "cannot mark udev present for the tree");
    for (const auto& d : devices) {
        const char* entry = udev_entry(d.kind);
        if (!entry) continue;
        struct stat st {};
        if (::fstat(d.fd, &st) != 0 || !S_ISCHR(st.st_mode)) fail(report, d.path + " is not a character device");
        std::string name = std::string(kUdevDataDir) + "/c" + std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
        if (!write_new_file(name.c_str(), entry)) fail(report, "cannot describe " + d.path + " to udev");
    }
}

void isolate(int report) {
    uid_t uid = ::geteuid();
    gid_t gid = ::getegid();
    int flags = CLONE_NEWNS | CLONE_NEWCGROUP | (uid == 0 ? 0 : CLONE_NEWUSER);
    if (::unshare(flags) != 0) fail_namespace(report, "cannot give the tree its own namespaces");
    if (uid != 0 && !map_own_ids(uid, gid)) fail_namespace(report, "cannot map the user id into the tree's user namespace");
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) fail_namespace(report, "cannot make the tree's mounts private");
    mount_cgroup_view(report);
    mount_private_runtime_dir(report);
    mount_private_x11_dir(report);
    auto devices = take_devices(report);
    make_private_dev(report, devices);
    if (is_directory(kUdevDir)) show_udev_entries(report, devices);
    for (const auto& d : devices) ::close(d.fd);
}

// Puts the app's loader variables back under their own names.
void restore_loader_variables() {
    std::vector<std::string> stashed;
    size_t prefix = std::strlen(kLauncherPrefix);
    for (char** e = environ; *e; ++e) {
        if (std::strncmp(*e, kLauncherPrefix, prefix) == 0) stashed.emplace_back(*e);
    }
    for (const auto& entry : stashed) {
        auto eq = entry.find('=');
        ::setenv(entry.substr(prefix, eq - prefix).c_str(), entry.substr(eq + 1).c_str(), 1);
        ::unsetenv(entry.substr(0, eq).c_str());
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc <= kFirstProgramArg) {
        std::fprintf(stderr, "usage: davinci-launch REPORT_FD PROGRAM [ARGS...]\n");
        return kLaunchFailedExit;
    }
    int report = std::atoi(argv[1]);
    if (::fcntl(report, F_SETFD, FD_CLOEXEC) != 0) return kLaunchFailedExit;
    isolate(report);
    restore_loader_variables();
    ::execvp(argv[kFirstProgramArg], argv + kFirstProgramArg);
    fail(report, std::string("cannot run ") + argv[kFirstProgramArg]);
}
