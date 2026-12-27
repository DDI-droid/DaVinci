// Agents' code already compiled, for a code process where Clang isn't installed: its one snippet makes a program and keeps the exit code it reads.
#include <string>

#include "agent/api.hpp"
#include "agent/engine.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

namespace {

using namespace dv;
using namespace dv::code_process;
using process::DaVinciProcess;
using process::ProcessState;

void snippet() {
    once([](World& w) {
        process::LaunchSpec spec;
        spec.argv = {DV_PROCESS_PROBE, "exit", "7"};
        w.set(w.create(root(w)), DaVinciProcess{process::store(w, spec), process::Wanted::Running});
    });
    dv::code_process::system("test.exit_code", [](World& w) {
        w.query<const ProcessState>().each([&](Id program, const ProcessState& state) {
            if (state.doing == process::Doing::Ended && !w.has<StepRate>(program)) w.set(program, StepRate{float(state.exit_code)});
        });
    });
}

class CompiledEngine : public Engine {
public:
    Compiled compile(std::string_view) override {
        snippet();
        ++snippets_;
        return {true};
    }
    void* symbol(std::string_view) override { return nullptr; }
    uint32_t snippets() const override { return snippets_; }

private:
    uint32_t snippets_ = 0;
};

} // namespace

extern "C" __attribute__((visibility("default"))) dv::code_process::Engine* dv_make_engine(const dv::code_process::EngineOptions&, std::string*) {
    return new CompiledEngine;
}
