// davinci-launch REPORT_FD PROGRAM [ARGS...]: gives a new tree its own namespaces, then becomes the app.
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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
