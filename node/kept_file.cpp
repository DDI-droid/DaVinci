#include "kept_file.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

#include "davinci/step_reads.hpp"

namespace dv {

KeptFile::KeptFile(std::string path) : path_(std::move(path)) {
    const std::string folder = std::filesystem::path(path_).parent_path().string();
    folder_ = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder_ >= 0) ::flock(folder_, LOCK_EX);
}

KeptFile::~KeptFile() {
    if (folder_ >= 0) ::close(folder_);
}

std::optional<std::string> KeptFile::read() const {
    reads_file(path_.c_str());
    std::ifstream file(path_);
    if (!file) return errno == ENOENT ? std::optional(std::string()) : std::nullopt;
    std::string text{std::istreambuf_iterator<char>(file), {}};
    return file.bad() ? std::nullopt : std::optional(std::move(text));
}

bool KeptFile::write(const std::string& text) const {
    const std::string unnamed = path_ + ".new";
    const int fd = ::open(unnamed.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) return false;
    const bool whole = ::write(fd, text.data(), text.size()) == ssize_t(text.size()) && ::fsync(fd) == 0;
    ::close(fd);
    return whole && std::rename(unnamed.c_str(), path_.c_str()) == 0 && folder_ >= 0 && ::fsync(folder_) == 0;
}

} // namespace dv
