#include <doctest/doctest.h>

#include <chrono>
#include <string>
#include <thread>

#include "node_support.hpp"

using namespace node_run;

namespace {

constexpr const char* kMakeProgram = R"(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "exit 7"};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
)";

constexpr const char* kReadState = R"(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::process::ProcessState>().each([](dv::Id, const dv::process::ProcessState& state) {
        if (state.doing != dv::process::Doing::Ended) return;
        dv::code_process::print(state.why[0] ? std::string("it could not start: ") + state.why : "it ended with " + std::to_string(state.exit_code));
    });
});
)";

} // namespace

// Where CI runs this test no program can start, as its machine gives the node no cgroup of its own; tests/process has one that runs.
TEST_CASE("node: agents' code makes a program on the board and reads how it ended, or why the machine can't run one") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const Run made = clang(board, "", kMakeProgram);
    REQUIRE_MESSAGE(made.code == 0, made.output);

    Run read;
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (read.output.find("it ") == std::string::npos && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        read = clang(board, "", kReadState);
        REQUIRE_MESSAGE(read.code == 0, read.output);
    }
    const bool ran = read.output.find("it ended with 7") != std::string::npos, refused = read.output.find("it could not start: cgroup ") != std::string::npos;
    CHECK_MESSAGE((ran || refused), read.output);
}
