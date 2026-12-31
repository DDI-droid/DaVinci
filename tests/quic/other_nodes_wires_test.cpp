#include <algorithm>
#include <vector>

#include "wires_rig.hpp"

namespace quic_test {
namespace {

TEST_CASE("other nodes: two machines and an iPad exchange explicitly wired events while one goes away") {
    Wired main{main_node("other-wires-main")};
    Wired first{joining("other-wires-first", dv::MachineKind::Node, main.machine)};
    Wired second{joining("other-wires-second", dv::MachineKind::Node, main.machine)};
    Wired pad{joining("other-wires-pad", dv::MachineKind::IPad, main.machine)};
    Forest forest{main.machine, {&first.machine, &second.machine, &pad.machine}};
    const Id a = join(forest, first.machine), b = join(forest, second.machine), p = join(forest, pad.machine);
    REQUIRE(a != b);
    REQUIRE(a != p);
    REQUIRE(b != p);
    const auto wire = [&](Wired& from, Id tree, Id to) {
        const Id entity = main.world().create(tree);
        main.world().set(entity, SendTo<Ping>{to});
        REQUIRE(forest.until([&] { return from.world().has<SendTo<Ping>>(entity); }));
        return entity;
    };
    const Id ab = wire(first, a, b), ap = wire(first, a, p);
    const Id ba = wire(second, b, a), bp = wire(second, b, p);
    const Id pa = wire(pad, dv::machines::board_of(main.world(), p), a);
    const Id pb = wire(pad, dv::machines::board_of(main.world(), p), b);
    first.world().emit(ab, Ping{1});
    first.world().emit(ap, Ping{2});
    second.world().emit(ba, Ping{3});
    second.world().emit(bp, Ping{4});
    pad.world().emit(pa, Ping{5});
    pad.world().emit(pb, Ping{6});
    const auto heard = [](const Wired& machine, uint32_t n) {
        return std::find(machine.pings.begin(), machine.pings.end(), n) != machine.pings.end();
    };
    REQUIRE(forest.until([&] { return heard(first, 3) && heard(first, 5) && heard(second, 1) && heard(second, 6) && heard(pad, 2) && heard(pad, 4); }));
    first.machine.stack->pause();
    REQUIRE(forest.until([&] { return !up(first.world(), a, kMainMachine); }));
    second.world().emit(bp, Ping{7});
    pad.world().emit(pb, Ping{8});
    REQUIRE(forest.until([&] { return heard(pad, 7) && heard(second, 8); }));
    first.machine.stack->unpause();
    REQUIRE(forest.until([&] { return up(first.world(), a, kMainMachine); }));
}

} // namespace
} // namespace quic_test
