// The program whose asynchronous systems the tests run, each in a process of its own.
#include <unistd.h>

#include <chrono>
#include <map>
#include <stdexcept>
#include <thread>

#include "agent/async_process.hpp"
#include "davinci/copy.hpp"
#include "test_code_process.hpp"

using namespace dv;
using agent_test::Counter;

namespace {

// The one the test made; others are below it.
Id counter(World& w) {
    Id found;
    w.query<const Counter>().each([&](Id id, const Counter&) {
        if (!w.parent(id)) found = id;
    });
    return found;
}

// Says which process it is, then waits.
void waits(World& w) {
    pull(w);
    const Id id = counter(w);
    w.set(id, Counter{uint64_t(getpid())});
    push(w);
    while (wait(w)) {}
}

const std::map<std::string, World::SystemFn> kSystems = {
    {"counts to 50",
     [](World& w) {
         while (pull(w)) {
             const Id id = counter(w);
             const uint64_t value = w.get<Counter>(id)->value;
             if (value >= 50) return;
             w.set(id, Counter{value + 1});
             push(w);
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
         }
     }},
    {"waits", waits},
    {"makes and ends",
     [](World& w) {
         pull(w);
         w.set(w.create(counter(w)), Counter{7});
     }},
    {"never asks",
     [](World& w) {
         pull(w);
         w.set(counter(w), Counter{uint64_t(getpid())});
         push(w);
         for (;;) pause();
     }},
    {"throws",
     [](World& w) {
         pull(w);
         throw std::runtime_error("no such model");
     }},
    {"brings another counter",
     [](World& w) {
         pull(w);
         const Id id = counter(w);
         TypeDesc d = describe<Counter>();
         d.fields.push_back({"more", d.size, 8, 1, Scalar::U64});
         d.size += 8;
         d.defaults = {};
         const uint64_t value[2] = {5, 6};
         w.set_raw(id, w.component(d), value);
         push(w);
         while (wait(w)) {}
     }},
    // The test left the address of the board's memory in the counter.
    {"writes to the board",
     [](World& w) {
         pull(w);
         *reinterpret_cast<volatile char*>(w.get<Counter>(counter(w))->value) = 0;
     }},
};

} // namespace

int main(int argc, char** argv) {
    code_process::run_async_process(code_process::parse_program_args(argc, argv), [](const std::string& what) { return kSystems.at(what); });
}
