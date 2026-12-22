#include "agent/engine.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <climits>

namespace dv::board_process {

namespace {
constexpr const char* kEngineFile = "libdv_clang.so";
constexpr const char* kHeaders = "include";

// A file that came with this process's executable, beside it.
std::string beside_executable(const char* name) {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return name;
    std::string exe(buf, size_t(n));
    return exe.substr(0, exe.rfind('/') + 1) + name;
}
}

EngineOptions default_engine_options() {
    EngineOptions o;
    o.resource_dir = DV_CLANG_RESOURCE_DIR;
    // The programs CI hands out carry DaVinci's headers; a build tree reads the source's.
    const std::string carried = beside_executable(kHeaders);
    if (access(carried.c_str(), R_OK) == 0) o.include_dirs = {carried};
    else o.include_dirs = {DV_CORE_INCLUDE_DIR, DV_NODE_INCLUDE_DIR};
    return o;
}

std::string engine_beside_executable() { return beside_executable(kEngineFile); }

std::unique_ptr<Engine> load_engine(const std::string& path, const EngineOptions& options, std::string* error) {
    void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        if (error) *error = std::string("cannot load the Clang engine: ") + dlerror();
        return nullptr;
    }
    auto make = reinterpret_cast<MakeEngine>(dlsym(lib, kMakeEngine));
    if (!make) {
        if (error) *error = path + " has no " + kMakeEngine;
        return nullptr;
    }
    return std::unique_ptr<Engine>(make(options, error));
}

} // namespace dv::board_process
