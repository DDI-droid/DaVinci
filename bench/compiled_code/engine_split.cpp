// Today's engine interface with the compiler in another process, so the agent tests of main run on code compiled elsewhere.
#include <dlfcn.h>

#include <exception>

#include "child.hpp"
#include "loader.hpp"

namespace {

using dv::board_process::Compiled;
using dv::board_process::EngineOptions;

#ifdef DV_SPLIT_OBJECT
constexpr bool kLibrary = false;
#else
constexpr bool kLibrary = true;
#endif

std::unique_ptr<code::Loader> make_loader() {
    if (kLibrary) return code::library_loader();
    void* library = dlopen(DV_OBJECT_LOADER, RTLD_NOW | RTLD_LOCAL);
    if (!library) code::fail(dlerror());
    return std::unique_ptr<code::Loader>(reinterpret_cast<code::MakeLoader>(dlsym(library, code::kMakeLoader))());
}

class SplitEngine final : public dv::board_process::Engine {
public:
    SplitEngine()
        : compiler_(DV_COMPILE_CODE, code::compiler_args(std::filesystem::read_symlink("/proc/self/exe").string(), !kLibrary, kLibrary, "--once"), -1),
          loader_(make_loader().release()) {}

    Compiled compile(std::string_view source) override {
        code::Writer w;
        w.u32(++number_);
        w.str(source);
        code::Frame f = compiler_.ask(code::kCompile, w);
        code::Reader r(f.body);
        code::CompiledCode c = code::get_code(r);
        Compiled out{c.ok, c.diagnostics, c.damaged, std::move(c.records)};
        if (!c.ok) return out;
        std::string error;
        try {
            if (code::Loader::Start* start = loader_->load(c, &error)) start();
        } catch (const std::exception& e) {
            error = e.what();
        }
        if (error.empty()) {
            ++snippets_;
            return out;
        }
        return {false, error, true, {}};
    }

    void* symbol(std::string_view name) override { return loader_->symbol(std::string(name)); }
    uint32_t snippets() const override { return snippets_; }

private:
    code::Child compiler_;
    // Never destroyed: code it loaded may still run.
    code::Loader* loader_;
    uint32_t number_ = 0, snippets_ = 0;
};

} // namespace

extern "C" __attribute__((visibility("default"))) dv::board_process::Engine* dv_make_engine(const EngineOptions&, std::string*) { return new SplitEngine(); }
