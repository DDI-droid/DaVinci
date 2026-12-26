#include "compiler/loader.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <exception>
#include <filesystem>

namespace dv::compiler {

namespace {

// A library in memory, by a path the system's loader can open.
class LibraryFile {
public:
    explicit LibraryFile(std::span<const std::byte> library) {
        const int file = memfd_create("dv-code", MFD_CLOEXEC);
        if (write(file, library.data(), library.size()) == ssize_t(library.size())) fd_ = fcntl(file, F_DUPFD_CLOEXEC, next_fd_);
        close(file);
        next_fd_ = std::max(next_fd_, fd_ + 1);
    }
    ~LibraryFile() { close(fd_); }
    LibraryFile(const LibraryFile&) = delete;
    LibraryFile& operator=(const LibraryFile&) = delete;

    std::string path() const { return "/proc/self/fd/" + std::to_string(fd_); }

private:
    // The system's loader takes a path it has seen for the library it had, so no descriptor number is used twice.
    static inline int next_fd_ = 256;
    int fd_ = -1;
};

} // namespace

std::vector<std::string> exporting_files() {
    std::vector<std::string> files = {std::filesystem::read_symlink("/proc/self/exe").string()};
    dl_iterate_phdr(
        [](dl_phdr_info* library, size_t, void* all) {
            const std::string_view path = library->dlpi_name;
            // Agents' own code is under /proc, and what the kernel brings has no path.
            if (path.starts_with('/') && !path.starts_with("/proc/")) static_cast<std::vector<std::string>*>(all)->emplace_back(path);
            return 0;
        },
        &files);
    return files;
}

Loader::Loader() {
    // Every piece of code takes a descriptor number of its own.
    rlimit files{};
    getrlimit(RLIMIT_NOFILE, &files);
    files.rlim_cur = files.rlim_max;
    setrlimit(RLIMIT_NOFILE, &files);
}

Loader::Started Loader::start(const Code& code) {
    const LibraryFile file(code.library);
    void* library = dlopen(file.path().c_str(), RTLD_NOW | RTLD_LOCAL);
    auto* run = library ? reinterpret_cast<void (*)()>(dlsym(library, code.start.c_str())) : nullptr;
    if (!run) return {false, dlerror()};
    try {
        run();
    } catch (const std::exception& e) {
        return {false, e.what()};
    } catch (...) {
        return {false, "something that is no std::exception"};
    }
    // Only now do its names join those later code is bound to.
    dlopen(file.path().c_str(), RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD);
    return {true, {}};
}

void* Loader::symbol(std::string_view name) const { return dlsym(RTLD_DEFAULT, std::string(name).c_str()); }

} // namespace dv::compiler
