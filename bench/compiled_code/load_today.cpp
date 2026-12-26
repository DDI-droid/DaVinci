#include "loader.hpp"

// Today's way: the source is compiled here, and its top-level code runs while it compiles.
namespace code {

namespace {

class TodayLoader final : public Loader {
public:
    explicit TodayLoader(const std::string& path) {
        std::string error;
        dv::board_process::EngineOptions options = dv::board_process::default_engine_options();
        options.include_dirs.push_back(DV_BENCH_INCLUDE_DIR);
        engine_ = dv::board_process::load_engine(path, options, &error);
        if (!engine_) fail(error);
    }

    Start* load(CompiledCode& code, std::string* error) override {
        dv::board_process::Compiled c = engine_->compile(code.source);
        code.records = c.records;
        if (!c.ok) *error = c.diagnostics;
        return c.ok ? +[] {} : nullptr;
    }

    void* symbol(const std::string& name) override { return engine_->symbol(name); }

private:
    std::unique_ptr<dv::board_process::Engine> engine_;
};

} // namespace

std::unique_ptr<Loader> today_loader(const std::string& path) { return std::make_unique<TodayLoader>(path); }

} // namespace code
