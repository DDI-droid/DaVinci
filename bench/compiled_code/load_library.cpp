#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include "loader.hpp"

// The library way: the system's own loader maps the code and binds it to this program and to earlier snippets.
namespace code {

namespace {

// The loader takes a path it has seen for the library it had, so no descriptor number is used twice in this process.
int g_next_fd = 256;

class LibraryLoader final : public Loader {
public:
    LibraryLoader() {
        rlimit files{};
        getrlimit(RLIMIT_NOFILE, &files);
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }

    Start* load(CompiledCode& code, std::string* error) override {
        // Its code came in a library loaded before.
        if (code.library.empty()) return reinterpret_cast<Start*>(symbol(code.start));
        int file = memfd_create("dv-code", MFD_CLOEXEC);
        if (write(file, code.library.data(), code.library.size()) != ssize_t(code.library.size())) *error = "cannot write the library";
        int fd = fcntl(file, F_DUPFD_CLOEXEC, g_next_fd);
        g_next_fd = fd + 1;
        close(file);
        path_ = "/proc/self/fd/" + std::to_string(fd);
        void* library = dlopen(path_.c_str(), RTLD_NOW | RTLD_GLOBAL);
        close(fd);
        void* start = library ? dlsym(library, code.start.c_str()) : nullptr;
        if (!start) *error = dlerror();
        return reinterpret_cast<Start*>(start);
    }

    // Only now does its library join the scope later ones are bound in, so code that failed to start leaves no name there.
    void started() override {
        if (!path_.empty()) dlopen(path_.c_str(), RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD);
        path_.clear();
    }

    void* symbol(const std::string& name) override { return dlsym(RTLD_DEFAULT, name.c_str()); }

private:
    std::string path_;
};

} // namespace

std::unique_ptr<Loader> library_loader() { return std::make_unique<LibraryLoader>(); }

} // namespace code
