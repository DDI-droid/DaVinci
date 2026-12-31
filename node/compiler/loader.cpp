#include "compiler/loader.hpp"

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <exception>
#include <filesystem>

#include "davinci/base.hpp"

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

// The mark --build-id leaves among a program's notes, in hex; empty if it isn't there.
std::string mark_in(const std::byte* notes, size_t size) {
    constexpr std::string_view kOwner("GNU", 4);
    const auto padded = [](size_t n) { return (n + 3) & ~size_t(3); };
    for (size_t at = 0; at + sizeof(ElfW(Nhdr)) <= size;) {
        const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(notes + at);
        const std::byte *owner = notes + at + sizeof(*note), *mark = owner + padded(note->n_namesz);
        at = size_t(mark - notes) + padded(note->n_descsz);
        if (note->n_type != NT_GNU_BUILD_ID || std::string_view(reinterpret_cast<const char*>(owner), note->n_namesz) != kOwner) continue;
        std::string hex;
        for (size_t i = 0; i < note->n_descsz; ++i)
            for (int digit : {int(mark[i]) >> 4, int(mark[i]) & 15}) hex += "0123456789abcdef"[digit];
        return hex;
    }
    return {};
}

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

std::string build() {
    std::string mark;
    dl_iterate_phdr(
        [](dl_phdr_info* program, size_t, void* found) {
            for (const ElfW(Phdr)& part : std::span(program->dlpi_phdr, program->dlpi_phnum))
                if (auto& all = *static_cast<std::string*>(found); all.empty() && part.p_type == PT_NOTE)
                    all = mark_in(reinterpret_cast<const std::byte*>(program->dlpi_addr + part.p_vaddr), part.p_memsz);
            // The program comes first, and its libraries don't count.
            return 1;
        },
        &mark);
    DV_CHECK(!mark.empty(), "this program was linked without --build-id");
    return has_lse() ? mark + " with LSE" : mark;
}

Loader::Loader() {
    // Every piece of code takes a descriptor number of its own.
    rlimit files{};
    getrlimit(RLIMIT_NOFILE, &files);
    files.rlim_cur = files.rlim_max;
    setrlimit(RLIMIT_NOFILE, &files);
}

Loader::Started Loader::start(const Code& code) {
    if (const std::string problem = library_processor_problem(code); !problem.empty()) return {false, problem};
    if (code.processor != kHostProcessor) return {false, "library processor does not match this machine"};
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
