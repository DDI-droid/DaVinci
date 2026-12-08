#include "davinci/process/cgroup.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>

namespace dv::process {

namespace {

constexpr size_t kReadChunk = 4096;
constexpr mode_t kDirMode = 0755;

std::string join(const std::string& parent, const std::string& name) {
    return parent == "/" ? "/" + name : parent + "/" + name;
}

std::optional<std::string> read_all(int fd) {
    std::string out;
    char buf[kReadChunk];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return std::nullopt;
        if (n == 0) return out;
        out.append(buf, size_t(n));
    }
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

} // namespace

bool Cgroup::unified() {
    struct statfs fs {};
    return ::statfs(kCgroupMount, &fs) == 0 && fs.f_type == CGROUP2_SUPER_MAGIC;
}

std::optional<std::string> Cgroup::own_path() {
    std::ifstream in("/proc/self/cgroup");
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("0::", 0) == 0) return line.substr(3);
    }
    return std::nullopt;
}

std::optional<Cgroup> Cgroup::open(const std::string& path) {
    std::string full = std::string(kCgroupMount) + (path == "/" ? "" : path);
    int fd = ::open(full.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    return Cgroup(Fd(fd), path);
}

std::optional<Cgroup> Cgroup::child(const std::string& name) const {
    int fd = ::openat(dir_.get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    return Cgroup(Fd(fd), join(path_, name));
}

std::optional<Cgroup> Cgroup::make_child(const std::string& name) const {
    if (::mkdirat(dir_.get(), name.c_str(), kDirMode) != 0) return std::nullopt;
    return child(name);
}

std::optional<Cgroup> Cgroup::child_or_make(const std::string& name) const {
    if (auto c = child(name)) return c;
    return make_child(name);
}

bool Cgroup::remove_child(const std::string& name) const {
    return ::unlinkat(dir_.get(), name.c_str(), AT_REMOVEDIR) == 0 || errno == ENOENT;
}

std::vector<std::string> Cgroup::children() const {
    std::vector<std::string> out;
    int fd = ::openat(dir_.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return out;
    DIR* d = ::fdopendir(fd);
    if (!d) {
        ::close(fd);
        return out;
    }
    while (dirent* e = ::readdir(d)) {
        if (e->d_type == DT_DIR && std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) {
            out.emplace_back(e->d_name);
        }
    }
    ::closedir(d);
    return out;
}

bool Cgroup::write(const char* file, const std::string& value) const {
    Fd fd(::openat(dir_.get(), file, O_WRONLY | O_CLOEXEC));
    if (!fd) return false;
    ssize_t n;
    do n = ::write(fd.get(), value.data(), value.size());
    while (n < 0 && errno == EINTR);
    return n == ssize_t(value.size());
}

std::optional<std::string> Cgroup::read(const char* file) const {
    Fd fd(::openat(dir_.get(), file, O_RDONLY | O_CLOEXEC));
    if (!fd) return std::nullopt;
    return read_all(fd.get());
}

bool Cgroup::has(const char* file) const {
    return ::faccessat(dir_.get(), file, F_OK, 0) == 0;
}

std::vector<std::string> Cgroup::controllers() const {
    auto s = read("cgroup.controllers");
    return s ? words(*s) : std::vector<std::string>{};
}

bool Cgroup::enable_for_children(const std::vector<std::string>& controllers) const {
    std::string line;
    for (const auto& c : controllers) line += (line.empty() ? "+" : " +") + c;
    return line.empty() || write("cgroup.subtree_control", line);
}

std::vector<pid_t> Cgroup::procs() const {
    std::vector<pid_t> out;
    if (auto s = read("cgroup.procs")) {
        for (const auto& w : words(*s)) out.push_back(pid_t(std::stol(w)));
    }
    return out;
}

bool Cgroup::move_in(pid_t pid) const {
    return write("cgroup.procs", std::to_string(pid));
}

CgroupEvents Cgroup::events() const {
    CgroupEvents ev;
    ev.populated = keyed("cgroup.events", "populated").value_or(0) != 0;
    ev.frozen = keyed("cgroup.events", "frozen").value_or(0) != 0;
    return ev;
}

bool Cgroup::freeze(bool frozen) const {
    return write("cgroup.freeze", frozen ? "1" : "0");
}

bool Cgroup::kill() const {
    return write("cgroup.kill", "1");
}

std::optional<uint64_t> Cgroup::keyed(const char* file, const char* key) const {
    auto s = read(file);
    if (!s) return std::nullopt;
    std::istringstream in(*s);
    for (std::string k, v; in >> k >> v;) {
        if (k == key) return std::stoull(v);
    }
    return std::nullopt;
}

std::optional<uint64_t> Cgroup::number(const char* file) const {
    auto s = read(file);
    if (!s || s->empty() || !std::isdigit(static_cast<unsigned char>((*s)[0]))) return std::nullopt;
    return std::stoull(*s);
}

} // namespace dv::process
