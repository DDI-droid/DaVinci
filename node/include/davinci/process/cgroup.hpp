#pragma once
#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "davinci/process/fd.hpp"

// One cgroup v2 directory, reached through an open directory fd so renames cannot redirect writes.
namespace dv::process {

constexpr const char* kCgroupMount = "/sys/fs/cgroup";

// The fields of cgroup.events.
struct CgroupEvents {
    bool populated = false;
    bool frozen = false;
};

class Cgroup {
public:
    // Opens an existing cgroup by its absolute path in the hierarchy ("/" is the root).
    static std::optional<Cgroup> open(const std::string& path);
    // The calling process's own cgroup, from /proc/self/cgroup.
    static std::optional<std::string> own_path();
    // True when /sys/fs/cgroup is a cgroup v2 mount.
    static bool unified();

    const std::string& path() const { return path_; }
    int dir_fd() const { return dir_.get(); }

    // Creates a new child; fails if it already exists.
    std::optional<Cgroup> make_child(const std::string& name) const;
    std::optional<Cgroup> child(const std::string& name) const;
    std::optional<Cgroup> child_or_make(const std::string& name) const;
    bool remove_child(const std::string& name) const;
    std::vector<std::string> children() const;

    bool write(const char* file, const std::string& value) const;
    std::optional<std::string> read(const char* file) const;
    bool has(const char* file) const;

    // Controllers this cgroup may hand to its children, and those it does.
    std::vector<std::string> controllers() const;
    bool enable_for_children(const std::vector<std::string>& controllers) const;

    std::vector<pid_t> procs() const;
    bool move_in(pid_t pid) const;

    CgroupEvents events() const;
    bool freeze(bool frozen) const;
    // SIGKILL to every process below, atomically against forks.
    bool kill() const;
    // A value from a flat keyed file such as memory.events or cpu.stat.
    std::optional<uint64_t> keyed(const char* file, const char* key) const;
    std::optional<uint64_t> number(const char* file) const;

private:
    Cgroup(Fd dir, std::string path) : dir_(std::move(dir)), path_(std::move(path)) {}
    Fd dir_;
    std::string path_;
};

} // namespace dv::process
