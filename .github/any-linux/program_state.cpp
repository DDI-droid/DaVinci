#include <format>
#include <string_view>

#include "agent/api.hpp"
#include "davinci/lib/process.hpp"

// How the program ended, or why it could not start; nothing while it runs.
dv::code_process::once([](dv::World& w) {
    w.query<const dv::process::ProcessState>().each([](dv::Id, const dv::process::ProcessState& state) {
        if (state.doing != dv::process::Doing::Ended) return;
        const std::string_view why = state.why;
        dv::code_process::print(why.empty() ? std::format("the program ended with {}\n", state.exit_code) : std::format("the program can't start: {}\n", why));
    });
});
