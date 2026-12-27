#include <doctest/doctest.h>

#include <chrono>
#include <thread>

#include "agent/commands.hpp"
#include "agent/host.hpp"
#include "test_code_process.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

constexpr uint16_t kCreate = 1, kName = 2;

struct Applied {
    std::vector<uint64_t> created;
    std::vector<std::string> names;
};

CommandApplier applier(Applied& out) {
    CommandApplier a;
    a.on(kCreate, [&out](Reader& r) -> CommandApplier::Action {
        uint64_t id = r.u64();
        return [&out, id] { out.created.push_back(id); };
    });
    a.on(kName, [&out](Reader& r) -> CommandApplier::Action {
        std::string name = r.str();
        return [&out, name] { out.names.push_back(name); };
    });
    return a;
}

} // namespace

TEST_CASE("commands: applied in the order agent code made them, each by its kind") {
    CommandBuffer cb;
    cb.add(kCreate, [](Writer& w) { w.u64(10); });
    cb.add(kName, [](Writer& w) { w.str("ball"); });
    cb.add(kCreate, [](Writer& w) { w.u64(11); });
    CHECK(cb.count() == 3);
    std::vector<std::byte> bytes = cb.take();
    CHECK(cb.empty());
    Applied got;
    CommandApplier::Result r = applier(got).apply(bytes);
    CHECK(r.error.empty());
    CHECK(r.applied == 3);
    CHECK(got.created == std::vector<uint64_t>{10, 11});
    CHECK(got.names == std::vector<std::string>{"ball"});
}

TEST_CASE("commands: one the board process cannot read stops the rest and says which") {
    CommandBuffer cb;
    cb.add(kCreate, [](Writer& w) { w.u64(1); });
    cb.add(kCreate, [](Writer& w) { w.u64(2); });
    std::vector<std::byte> bytes = cb.take();

    Applied cut;
    std::vector<std::byte> short_bytes(bytes.begin(), bytes.end() - 3);
    CommandApplier::Result r = applier(cut).apply(short_bytes);
    CHECK(r.applied == 1);
    CHECK(r.error.find("command 2 is cut short") != std::string::npos);

    CommandBuffer odd;
    odd.add(kCreate, [](Writer& w) { w.u64(1); });
    odd.add(99, [](Writer& w) { w.u64(2); });
    odd.add(kCreate, [](Writer& w) { w.u64(3); });
    Applied unknown;
    r = applier(unknown).apply(odd.take());
    CHECK(r.applied == 1);
    CHECK(r.error.find("unknown kind 99") != std::string::npos);
    CHECK(unknown.created == std::vector<uint64_t>{1});

    CommandBuffer extra;
    extra.add(kCreate, [](Writer& w) {
        w.u64(1);
        w.u8(0);
    });
    Applied left;
    r = applier(left).apply(extra.take());
    CHECK(r.error.find("malformed") != std::string::npos);
    // Bytes left over make it malformed before it applies: nothing of it took effect, and it is not counted.
    CHECK(r.applied == 0);
    CHECK(left.created.empty());
}

TEST_CASE("commands: a turn's commands larger than its message reach the board process whole and in order") {
    auto shared = SharedWorld::create(0, test_place(), nullptr);
    REQUIRE(shared);
    HostSettings s;
    s.program = DV_TEST_CODE_PROCESS;
    s.agent_program = DV_AGENT_PROCESS_BIN;
    s.turn_bytes = size_t(1) << 20;
    Host host(*shared, s);
    host.start();
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (!host.attached() && std::chrono::steady_clock::now() < until) {
        host.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(host.attached());

    constexpr uint64_t kCount = 50000;
    constexpr uint32_t kPad = 50;
    Writer ask;
    ask.u64(kCount);
    ask.u32(kPad);
    std::memcpy(host.message().data(), ask.buf().data(), ask.size());
    REQUIRE(host.call(agent_test::kCommands, ask.size()) == Waited::Answered);
    CHECK(host.answer().size() > s.turn_bytes);

    uint64_t next = 0;
    CommandApplier a;
    a.on(agent_test::kNumbered, [&](Reader& r) -> CommandApplier::Action {
        bool in_order = r.u64() == next++;
        r.raw(kPad);
        if (!in_order) return {};
        return [] {};
    });
    CommandApplier::Result r = a.apply(host.answer());
    CHECK(r.error.empty());
    CHECK(r.applied == kCount);
}
