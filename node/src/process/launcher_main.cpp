// davinci-launch REPORT_FD PROGRAM [ARGS...]: gives a new tree its own namespaces, then becomes the app.
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "davinci/process/launcher.hpp"

namespace {

constexpr int kFirstProgramArg = 2;
constexpr unsigned long kCgroupMountFlags = MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RELATIME;
constexpr const char* kUnderlayOptions = "mode=0755,size=4k";

[[noreturn]] void fail(int report, const char* what) {
    std::string msg = std::to_string(errno) + " " + what;
    [[maybe_unused]] ssize_t n = ::write(report, msg.data(), msg.size());
    ::_exit(dv::process::kLaunchFailedExit);
}

bool write_file(const char* path, const std::string& text) {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
    ::close(fd);
    return ok;
}

// The tree keeps the node's user id; inside its own user namespace that id maps to itself.
bool map_own_ids(uid_t uid, gid_t gid) {
    return write_file("/proc/self/setgroups", "deny") &&
           write_file("/proc/self/uid_map", std::to_string(uid) + " " + std::to_string(uid) + " 1") &&
           write_file("/proc/self/gid_map", std::to_string(gid) + " " + std::to_string(gid) + " 1");
}

void isolate(int report) {
    uid_t uid = ::geteuid();
    gid_t gid = ::getegid();
    int flags = CLONE_NEWNS | CLONE_NEWCGROUP | (uid == 0 ? 0 : CLONE_NEWUSER);
    if (::unshare(flags) != 0) fail(report, dv::process::kNamespaceError);
    if (uid != 0 && !map_own_ids(uid, gid)) fail(report, "cannot map the user id into the tree's user namespace");
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) fail(report, "cannot make the tree's mounts private");
    // The kernel refuses cgroup2 straight onto the host's cgroup2 mount, so a tmpfs goes between them.
    if (::mount("tmpfs", dv::process::kCgroupMount, "tmpfs", kCgroupMountFlags, kUnderlayOptions) != 0 ||
        ::mount("cgroup2", dv::process::kCgroupMount, "cgroup2", kCgroupMountFlags, nullptr) != 0) {
        fail(report, "cannot mount the tree's own cgroup view");
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc <= kFirstProgramArg) {
        std::fprintf(stderr, "usage: davinci-launch REPORT_FD PROGRAM [ARGS...]\n");
        return dv::process::kLaunchFailedExit;
    }
    int report = std::atoi(argv[1]);
    if (::fcntl(report, F_SETFD, FD_CLOEXEC) != 0) return dv::process::kLaunchFailedExit;
    isolate(report);
    if (const char* preload = std::getenv(dv::process::kStashedPreloadVar)) {
        ::setenv(dv::process::kPreloadVar, preload, 1);
        ::unsetenv(dv::process::kStashedPreloadVar);
    }
    ::execvp(argv[kFirstProgramArg], argv + kFirstProgramArg);
    fail(report, (std::string("cannot run ") + argv[kFirstProgramArg]).c_str());
}
