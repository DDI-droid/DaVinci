// The real agent process beside threads that wait for, read and write agents' replies all the time, with systems of the tests; it first says what nobody asked for.
#include <stdexcept>

#include "agent/protocol.hpp"
#include "agent/wire.hpp"
#include "agent_process/agent_process.hpp"
#include "compiler/other_threads.hpp"
#include "davinci/copy.hpp"
#include "test_code_process.hpp"

namespace {

using namespace dv;
using agent_test::Counter;

// The one the test made; others are below it.
Id counter(World& w) {
    Id found;
    w.query<const Counter>().each([&](Id id, const Counter&) {
        if (!w.parent(id)) found = id;
    });
    return found;
}

void add(World& w, uint64_t n) { w.set(counter(w), Counter{w.get<Counter>(counter(w))->value + n}); }

const agent_process::Systems kSystems = {
    {"counts to 50",
     [](World& w) {
         while (pull(w) && w.get<Counter>(counter(w))->value < 50) {
             add(w, 1);
             push(w);
         }
     }},
    {"adds one and waits",
     [](World& w) {
         pull(w);
         add(w, 1);
         push(w);
         while (wait(w)) {}
     }},
    {"keeps a change to itself",
     [](World& w) {
         pull(w);
         w.set(w.create(counter(w)), Counter{1});
         push(w);
         add(w, 1000);
         while (wait(w)) {}
     }},
    {"makes and ends",
     [](World& w) {
         pull(w);
         w.set(w.create(counter(w)), Counter{7});
     }},
    {"removes lifts",
     [](World& w) {
         pull(w);
         w.remove_system("lifts");
         w.set(w.create(counter(w)), Counter{7});
     }},
    {"throws",
     [](World& w) {
         pull(w);
         throw std::runtime_error("no such model");
     }},
};

} // namespace

int main(int argc, char** argv) {
    using namespace dv::code_process;
    send_frame(kAgentSocketFd, uint32_t(Msg::Code), encode(CompiledCode{uint64_t(-1), false, "nobody asked for this", {}, false}));
    test::OtherThreads replies;
    dv::agent_process::run_agent_process(argc, argv, kSystems);
}
