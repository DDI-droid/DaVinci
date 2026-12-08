#include "davinci/process/cgroup.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <sstream>

namespace dv::process {

namespace {

constexpr size_t kReadChunk = 4096;
constexpr mode_t kDirMode = 0755;
// The line of /proc/<pid>/cgroup that names the cgroup v2 path.
constexpr const char* kUnifiedPrefix = "0::";
constexpr const char* kDelegateAttrs[] = {"user.delegate", "trusted.delegate"};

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

std::optional<std::string> read_path(const std::string& path) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd) return std::nullopt;
    return read_all(fd.get());
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

std::optional<uint64_t> keyed_value(const std::string& text, const char* key) {
    std::istringstream in(text);
    for (std::string k, v; in >> k >> v;) {
        if (k == key) return std::stoull(v);
    }
    return std::nullopt;
}

} // namespace

bool Cgroup::unified() {
    struct statfs fs {};
    return ::statfs(kCgroupMount, &fs) == 0 && fs.f_type == CGROUP2_SUPER_MAGIC;
}

std::optional<std::string> Cgroup::of(pid_t pid) {
    auto text = read_path(pid ? "/proc/" + std::to_string(pid) + "/cgroup" : "/proc/self/cgroup");
    if (!text) return std::nullopt;
    std::istringstream in(*text);
    size_t prefix = std::strlen(kUnifiedPrefix);
    for (std::string line; std::getline(in, line);) {
        if (line.compare(0, prefix, kUnifiedPrefix) == 0) return line.substr(prefix);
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
    if (n >= 0 && n != ssize_t(value.size())) errno = EIO;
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

bool Cgroup::delegated() const {
    for (const char* attr : kDelegateAttrs) {
        char value[2] = {};
        if (::fgetxattr(dir_.get(), attr, value, sizeof(value)) == 1 && value[0] == '1') return true;
    }
    return false;
}

bool Cgroup::lock() const {
    return ::flock(dir_.get(), LOCK_EX | LOCK_NB) == 0;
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

std::vector<pid_t> Cgroup::procs_below() const {
    auto out = procs();
    for (const auto& name : children()) {
        if (auto c = child(name)) {
            auto more = c->procs_below();
            out.insert(out.end(), more.begin(), more.end());
        }
    }
    return out;
}

bool Cgroup::move_in(pid_t pid) const {
    return write("cgroup.procs", std::to_string(pid));
}

CgroupEvents Cgroup::events() const {
    CgroupEvents ev;
    if (auto text = read("cgroup.events")) {
        ev.populated = keyed_value(*text, "populated").value_or(0) != 0;
        ev.frozen = keyed_value(*text, "frozen").value_or(0) != 0;
    }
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
    return s ? keyed_value(*s, key) : std::nullopt;
}

std::optional<uint64_t> Cgroup::number(const char* file) const {
    auto s = read(file);
    if (!s || s->empty() || !std::isdigit(static_cast<unsigned char>((*s)[0]))) return std::nullopt;
    return std::stoull(*s);
}

} // namespace dv::process
