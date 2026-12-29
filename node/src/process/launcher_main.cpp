// davinci-launch isolates app trees and updates their private input devices.
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
// The flags of open_tree and move_mount, which an older C library's headers don't name.
constexpr unsigned kCloneTree = 1, kFromEmptyPath = 4;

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
    ssize_t written = ::write(fd, text.data(), text.size());
    int saved = written < 0 ? errno : EIO;
    ::close(fd);
    if (written != ssize_t(text.size())) {
        ::unlink(path);
        errno = saved;
        return false;
    }
    return true;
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
    int fd = -1; // O_PATH, so the node stays reachable once the tmpfs covers its directory
    int mount_fd = -1;
};

std::vector<Device> take_devices(int report) {
    std::vector<Device> devices;
    const char* list = std::getenv(kDevicesVar);
    std::string text = list ? list : "";
    ::unsetenv(kDevicesVar);
    for (size_t start = 0, end; start < text.size(); start = end + 1) {
        end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string path = text.substr(start, end - start);
        if (path.empty()) continue;
        int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
        if (fd < 0) fail(report, "cannot find the device " + path);
        devices.push_back({path, fd, -1});
    }
    return devices;
}

void mount_tmpfs(int report, const char* dir, const char* what) {
    if (::mount("tmpfs", dir, "tmpfs", kRuntimeMountFlags, kSharedDirOptions) != 0) fail_namespace(report, std::string("cannot give the tree its own ") + what);
}

// Only the tree's own input devices in /dev/input: an empty tmpfs, each node bound onto a file of its name.
void show_input_devices(int report, const std::vector<Device>& devices) {
    mount_tmpfs(report, kInputDir, kInputDir);
    for (const auto& d : devices) {
        std::string target = std::string(kInputDir) + d.path.substr(d.path.rfind('/'));
        int file = ::open(target.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, kMountPointMode);
        if (file < 0) fail(report, "cannot place the device " + d.path);
        ::close(file);
        std::string source = "/proc/self/fd/" + std::to_string(d.fd);
        if (::mount(source.c_str(), target.c_str(), nullptr, MS_BIND, nullptr) != 0) fail_namespace(report, "cannot show the tree " + d.path);
    }
}

std::string udev_entry_for(const Device& d) {
    std::string node = std::string(kInputDir) + d.path.substr(d.path.rfind('/'));
    return "E:DEVNAME=" + node + "\n" + (d.path.rfind("/dev/hidraw", 0) == 0 ? kHidrawUdevEntry : kJoystickUdevEntry);
}

std::string udev_data_path(int report, const Device& d) {
    struct stat st {};
    if (::fstat(d.fd, &st) != 0 || !S_ISCHR(st.st_mode)) fail(report, d.path + " is not a character device");
    return std::string(kUdevDataDir) + "/c" + std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
}

// A udev database holding only the tree's input devices, each marked a joystick, so libudev and SDL list exactly those.
void show_udev_entries(int report, const std::vector<Device>& devices) {
    mount_tmpfs(report, kUdevDir, kUdevDir);
    if (::mkdir(kUdevDataDir, kSharedDirMode) != 0) fail(report, "cannot make the tree's udev database");
    if (!write_new_file(kUdevControl, "")) fail(report, "cannot mark udev present for the tree");
    for (const auto& d : devices) {
        std::string entry = udev_data_path(report, d);
        if (!write_new_file(entry.c_str(), udev_entry_for(d))) fail(report, "cannot describe " + d.path + " to udev");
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
    if (is_directory(kInputDir)) show_input_devices(report, devices);
    if (is_directory(kUdevDir)) show_udev_entries(report, devices);
    for (const auto& d : devices) ::close(d.fd);
}

bool numbered_name(const std::string& name, const char* prefix) {
    size_t start = std::strlen(prefix);
    if (name.compare(0, start, prefix) != 0 || start == name.size()) return false;
    for (size_t i = start; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}

std::string device_name(const std::string& path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string{} : path.substr(slash + 1);
}

bool valid_device_path(const std::string& path) {
    std::string name = device_name(path);
    if (path == std::string(kInputDir) + "/" + name) {
        return numbered_name(name, "event") || numbered_name(name, "js");
    }
    if (path == std::string("/dev/") + name) return numbered_name(name, "hidraw");
    return false;
}

std::vector<Device> take_device_paths(int report, char** paths, int count) {
    if (count <= 0) {
        errno = EINVAL;
        fail(report, "the input-device helper needs at least one node");
    }
    std::vector<Device> devices;
    for (int i = 0; i < count; ++i) {
        std::string path = paths[i];
        if (!valid_device_path(path)) {
            errno = EINVAL;
            fail(report, "not a supported input node: " + path);
        }
        int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
        if (fd < 0) fail(report, "cannot open the input node " + path);
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) fail(report, path + " is not a character device");
        devices.push_back({path, fd, -1});
    }
    return devices;
}

void join_tree_user_namespace(int report, int pidfd) {
    if (::setns(pidfd, CLONE_NEWUSER) != 0 && errno != EINVAL) fail_namespace(report, "cannot join the tree's user namespace");
}

void isolate_helper_mount_namespace(int report) {
    if (::unshare(CLONE_NEWNS) != 0 || ::mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) {
        fail_namespace(report, "cannot create the input helper's mount namespace");
    }
}

void prepare_device_mounts(int report, std::vector<Device>& devices) {
    for (auto& d : devices) {
        long fd = ::syscall(SYS_open_tree, AT_FDCWD, d.path.c_str(), kCloneTree | O_CLOEXEC);
        if (fd < 0) fail(report, "cannot prepare the device " + d.path + " for the tree");
        d.mount_fd = int(fd);
    }
}

void join_tree_mount_namespace(int report, int pidfd) {
    if (::setns(pidfd, CLONE_NEWNS) != 0) fail_namespace(report, "cannot join the tree's mount namespace");
}

std::string input_target(const Device& d) { return std::string(kInputDir) + "/" + device_name(d.path); }

void add_input_devices(int report, const std::vector<Device>& devices) {
    if (!is_directory(kInputDir) || !is_directory(kUdevDataDir)) {
        errno = ENOTDIR;
        fail(report, "the tree has no private input directory or udev database");
    }
    std::vector<std::string> entries;
    for (const auto& d : devices) entries.push_back(udev_data_path(report, d));
    std::vector<std::string> targets, created_entries;
    std::string failure;
    int failure_errno = 0;
    for (const auto& d : devices) {
        std::string target = input_target(d);
        int file = ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, kMountPointMode);
        if (file < 0) {
            failure = "cannot place the device " + d.path;
            failure_errno = errno;
            break;
        }
        ::close(file);
        if (::syscall(SYS_move_mount, d.mount_fd, "", AT_FDCWD, target.c_str(), kFromEmptyPath) != 0) {
            failure = "cannot show the tree the device " + d.path;
            failure_errno = errno;
            ::unlink(target.c_str());
            break;
        }
        targets.push_back(std::move(target));
    }
    if (failure.empty()) {
        for (size_t i = 0; i < devices.size(); ++i) {
            if (!write_new_file(entries[i].c_str(), udev_entry_for(devices[i]))) {
                failure = "cannot describe " + devices[i].path + " to udev";
                failure_errno = errno;
                break;
            }
            created_entries.push_back(entries[i]);
        }
    }
    if (!failure.empty()) {
        for (const auto& entry : created_entries) ::unlink(entry.c_str());
        for (auto i = targets.rbegin(); i != targets.rend(); ++i) {
            ::umount2(i->c_str(), MNT_DETACH);
            ::unlink(i->c_str());
        }
        errno = failure_errno;
        fail(report, failure);
    }
}

void remove_input_devices(int report, const std::vector<Device>& devices) {
    int failure_errno = 0;
    std::string failure;
    for (const auto& d : devices) {
        std::string target = input_target(d);
        if (::umount2(target.c_str(), MNT_DETACH) != 0 && errno != EINVAL && errno != ENOENT && failure.empty()) {
            failure = "cannot unmount the device " + d.path;
            failure_errno = errno;
        }
        if (::unlink(target.c_str()) != 0 && errno != ENOENT && failure.empty()) {
            failure = "cannot remove the device file " + target;
            failure_errno = errno;
        }
        std::string entry = udev_data_path(report, d);
        if (::unlink(entry.c_str()) != 0 && errno != ENOENT && failure.empty()) {
            failure = "cannot remove the udev entry for " + d.path;
            failure_errno = errno;
        }
    }
    if (!failure.empty()) {
        errno = failure_errno;
        fail(report, failure);
    }
}

int input_device_helper(int argc, char** argv) {
    int report = argc > 2 ? std::atoi(argv[2]) : -1;
    if (report < 0) return kLaunchFailedExit;
    if (::fcntl(report, F_SETFD, FD_CLOEXEC) != 0) return kLaunchFailedExit;
    if (argc <= kInputDeviceHelperArgs) {
        errno = EINVAL;
        fail(report, "usage: davinci-launch --input-device REPORT_FD PIDFD add|remove NODE...");
    }
    int pidfd = std::atoi(argv[3]);
    if (pidfd < 0) {
        errno = EINVAL;
        fail(report, "invalid tree pidfd");
    }
    bool add;
    if (std::strcmp(argv[4], "add") == 0) add = true;
    else if (std::strcmp(argv[4], "remove") == 0) add = false;
    else {
        errno = EINVAL;
        fail(report, "the input-device helper needs add or remove");
    }
    join_tree_user_namespace(report, pidfd);
    auto devices = take_device_paths(report, argv + kInputDeviceHelperArgs, argc - kInputDeviceHelperArgs);
    if (add) {
        isolate_helper_mount_namespace(report);
        prepare_device_mounts(report, devices);
    }
    join_tree_mount_namespace(report, pidfd);
    if (add) add_input_devices(report, devices);
    else remove_input_devices(report, devices);
    return 0;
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
    if (argc > 1 && std::strcmp(argv[1], kInputDeviceHelperMode) == 0) return input_device_helper(argc, argv);
    const bool only_isolates = argc > 1 && std::strcmp(argv[1], kIsolateMode) == 0;
    const bool only_runs = argc > 1 && std::strcmp(argv[1], kRunMode) == 0;
    if (only_isolates || only_runs) {
        --argc;
        ++argv;
    }
    if (argc <= kFirstProgramArg) {
        std::fprintf(stderr, "usage: davinci-launch [--isolate|--run] REPORT_FD PROGRAM [ARGS...]\n");
        return kLaunchFailedExit;
    }
    int report = std::atoi(argv[1]);
    if (!only_isolates && ::fcntl(report, F_SETFD, FD_CLOEXEC) != 0) return kLaunchFailedExit;
    if (only_runs && ::write(report, kDisplayUp, 1) != 1) return kLaunchFailedExit;
    if (!only_runs) isolate(report);
    if (!only_isolates) restore_loader_variables();
    ::execvp(argv[kFirstProgramArg], argv + kFirstProgramArg);
    fail(report, std::string("cannot run ") + argv[kFirstProgramArg]);
}
