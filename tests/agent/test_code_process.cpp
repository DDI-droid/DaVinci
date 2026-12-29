// The real code process the tests start, plus calls that write the world, crash, sleep or answer big on demand.
#include "test_code_process.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "agent/api.hpp"
#include "agent/code_process.hpp"
#include "agent/commands.hpp"
#include "davinci/bytes.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

Answer echo(std::span<const std::byte> call) { return {agent_test::kEcho, {call.begin(), call.end()}}; }

Answer write_counter(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    Id id = r.id();
    uint64_t value = r.u64();
    rt.world().write<agent_test::Counter>(id)->value = value;
    return {agent_test::kWrite, {}};
}

Answer crash(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    rt.turns().set_running(r.u64());
    std::abort();
}

Answer sleep_then_answer(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    rt.turns().set_running(r.u64());
    std::this_thread::sleep_for(std::chrono::milliseconds(r.u32()));
    return {agent_test::kSleep, {}};
}

Answer commands(std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    uint64_t n = r.u64();
    std::vector<std::byte> pad(r.u32());
    CommandBuffer cb;
    for (uint64_t i = 0; i < n; ++i)
        cb.add(agent_test::kNumbered, [&](Writer& w) {
            w.u64(i);
            w.raw(pad.data(), pad.size());
        });
    return {agent_test::kCommands, cb.take()};
}

Answer descriptors(std::span<const std::byte>) {
    std::string lines;
    for (const auto& e : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code ec;
        lines += e.path().filename().string() + " " + std::filesystem::read_symlink(e.path(), ec).string() + "\n";
    }
    auto* p = reinterpret_cast<const std::byte*>(lines.data());
    return {agent_test::kDescriptors, {p, p + lines.size()}};
}

[[noreturn]] Answer endless_parts(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    size_t bytes = std::min<size_t>(r.u32(), rt.turns().capacity());
    uint32_t sleep_ms = r.u32();
    for (;;) {
        rt.turns().reply(agent_test::kEndlessParts, bytes, true);
        rt.turns().next();
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
}

[[noreturn]] Answer fault_and_hang(CodeProcessRuntime& rt) {
    rt.turns().set_faulted(Faulted::Turn);
    for (;;) pause();
}

Answer big(std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    Answer a{agent_test::kBig, std::vector<std::byte>(size_t(r.u64()))};
    for (size_t i = 0; i < a.bytes.size(); ++i) a.bytes[i] = std::byte(i % agent_test::kPattern);
    return a;
}

template <class T> constexpr int kNumber = 0;
template <> constexpr int kNumber<agent_test::B> = 1;
template <> constexpr int kNumber<agent_test::C> = 2;
template <> constexpr int kNumber<agent_test::D> = 3;

// The order of two of these shows in the result.
uint64_t mixed(uint64_t a, uint64_t b) { return (a ^ b) * 0x9E3779B97F4A7C15ull + (a >> 7); }

// Who reads and writes which of the four right now.
std::atomic<int> reading[4], writing[4];
class Use {
public:
    Use(int writes, int reads) : w_(writes), r_(reads) {
        ++reading[r_];
        if (writing[w_]++ || reading[w_] || writing[r_]) std::abort();
        for (const auto from = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - from < std::chrono::microseconds(25 * w_);) {}
    }
    ~Use() { --reading[r_], --writing[w_]; }

private:
    int w_, r_;
};

template <class W, class R> void changes(Query<W, const R> q) {
    const Use use(kNumber<W>, kNumber<R>);
    q.each([](Id, W& w, const R& r) { w.v = mixed(w.v, r.v + 1); });
}

template <class W, class R> void folds(Query<const R> from, Query<W> to) {
    const Use use(kNumber<W>, kNumber<R>);
    uint64_t all = 2;
    from.each([&](Id, const R& r) { all = mixed(all, r.v); });
    to.par_each([&](Id, W& w) { w.v = mixed(w.v, all); });
}

template <class W, class R> void moves(Query<W, const R> q, Commands& c) {
    const Use use(kNumber<W>, kNumber<R>);
    q.each([&](Id id, W& w, const R& r) {
        w.v = mixed(w.v, r.v + 3);
        const uint64_t pick = w.v % 97;
        if (pick < 4) c.create(pick < 2 ? id : Id{}, W{w.v}, R{r.v});
        else if (pick < 8) c.destroy(id);
        else if (pick < 12) c.remove<R>(id);
        else if (pick < 14) c.set_parent(id, c.create({}, W{r.v}));
    });
}

// What it sets is in none of its queries, so others may be reading it meanwhile.
template <class W, class R> void sets(Query<const R> q, Commands& c) {
    q.each([&](Id id, const R& r) {
        if (r.v % 5 == 0) c.set(id, W{r.v});
    });
}

template <class W, class R> void takes_all(World& w) {
    w.query<W, const R>().each([](Id, W& to, const R& r) { to.v = mixed(to.v, r.v + 4); });
    std::vector<Id> gone;
    w.query<const W>().each([&](Id id, const W& one) {
        if (one.v % 61 == 0) gone.push_back(id);
    });
    for (const Id id : gone) w.destroy(id);
}

template <class W, class R> SystemCode code_of(uint32_t kind) {
    switch (kind) {
    case 0: return changes<W, R>;
    case 1: return folds<W, R>;
    case 2: return moves<W, R>;
    case 3: return sets<W, R>;
    default: return takes_all<W, R>;
    }
}

} // namespace

extern "C" void agent_test_add_plan(uint32_t seed) {
    using namespace agent_test;
    using Make = SystemCode (*)(uint32_t);
    constexpr Make kMake[4][3] = {{code_of<A, B>, code_of<A, C>, code_of<A, D>}, {code_of<B, C>, code_of<B, D>, code_of<B, A>}, {code_of<C, D>, code_of<C, A>, code_of<C, B>}, {code_of<D, A>, code_of<D, B>, code_of<D, C>}};
    std::mt19937 random(seed);
    const uint32_t systems = 2 + random() % 11;
    for (uint32_t i = 0; i < systems; ++i) {
        // One in twelve takes the World.
        const uint32_t kind = random() % 12, writes = random() % 4, reads = random() % 3;
        dv::code_process::system("plan " + std::to_string(i), kMake[writes][reads](kind == 11 ? 4 : kind % 4));
    }
}

int main(int argc, char** argv) {
    run_code_process(argc, argv, [](CodeProcessRuntime& rt) {
        rt.on(agent_test::kEcho, echo);
        rt.on(agent_test::kWrite, [&rt](auto call) { return write_counter(rt, call); });
        rt.on(agent_test::kCrash, [&rt](auto call) { return crash(rt, call); });
        rt.on(agent_test::kSleep, [&rt](auto call) { return sleep_then_answer(rt, call); });
        rt.on(agent_test::kBig, big);
        rt.on(agent_test::kCommands, commands);
        rt.on(agent_test::kDescriptors, descriptors);
        rt.on(agent_test::kEndlessParts, [&rt](auto call) { return endless_parts(rt, call); });
        rt.on(agent_test::kFaultAndHang, [&rt](auto) { return fault_and_hang(rt); });
    });
}
