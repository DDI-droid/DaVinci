// An agent says what runs on an iPad, with the programs the user runs: davinci-node, its code process and davinci-clang, and an iPad over QUIC.
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "davinci/lib/media.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;

namespace {

using dv::World;

bool runs(World& w, const std::string& name) { return w.has_system(name) || w.has_observer(name); }

// Those of DaVinci's own that an iPad's library has without a screen and hands.
std::vector<std::string> in_library(World& w) {
    std::vector<std::string> out;
    for (const std::string& name : dv::tree_systems::davincis(dv::MachineKind::IPad))
        for (const World::LibraryInfo& s : w.library())
            if (s.name == name && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    return out;
}

// ... and that run.
std::vector<std::string> running(World& w) {
    std::vector<std::string> out = in_library(w);
    std::erase_if(out, [&](const std::string& name) { return !runs(w, name); });
    return out;
}

bool joined(Pad& pad) {
    return pad.until([&] { return pad.machine.sync->joined() && pad.board() && quic_test::has_systems(pad.machine); });
}

// Agent code that does this for every iPad, in a turn.
std::string for_every_ipad(const std::string& body) {
    return R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
dv::code_process::once([](dv::World& w) {
    std::vector<dv::Machine> ipads;
    w.query<const dv::IPad>().each([&](dv::Id id, const dv::IPad&) { ipads.push_back({id}); });
    for (const dv::Machine ipad : ipads) {
        )cpp" + body + R"cpp(
    }
});
)cpp";
}

// Agent code that puts its own version in the place of on_join_ipad.
constexpr const char* kOwnJoin = R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
dv::code_process::once([](dv::World& w) { w.remove_observer("on_join_ipad"); });
dv::code_process::on_add<dv::IPad>("only_places", [](dv::World& w, dv::Id ipad) {
    w.system(dv::Machine{ipad}, "dv.derive");
    w.system(dv::Machine{ipad}, "dv.lifetime");
});
)cpp";

} // namespace

TEST_CASE("tree systems: an agent's own version of on_join_ipad gives a new iPad other systems, also after the main node starts again; an iPad there before keeps DaVinci's") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", again = dir.path + "/again.log";
    {
        Node node(board, log, kCompileMs, kForIPads);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        Pad first(pairing_in(log));
        REQUIRE_MESSAGE(joined(first), text_of(log));
        CHECK(running(first.w()) == in_library(first.w()));

        const Run own = clang(board, "", kOwnJoin);
        REQUIRE_MESSAGE(own.code == 0, own.output);
        Pad second(pairing_in(log), {}, 0, "systems-second");
        REQUIRE_MESSAGE(joined(second), text_of(log));
        CHECK_MESSAGE(second.until([&] { return running(second.w()) == std::vector<std::string>{"dv.lifetime", "dv.derive"}; }), text_of(log));
        first.run(20);
        CHECK(running(first.w()) == in_library(first.w()));
        node.stop();
    }
    Node node(board, again, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(again));
    Pad third(pairing_in(again), {}, 0, "systems-third");
    REQUIRE_MESSAGE(joined(third), text_of(again));
    CHECK_MESSAGE(third.until([&] { return running(third.w()) == std::vector<std::string>{"dv.lifetime", "dv.derive"}; }), text_of(again));
}

TEST_CASE("tree systems: what an agent switches off for an iPad stays off when the app opens again and after the main node starts again; the agent reads the iPad's list, and is told when a name is wrong") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", again = dir.path + "/again.log";
    const auto as_left = [](Pad& pad) {
        std::vector<std::string> left = in_library(pad.w());
        std::erase(left, "dv.lifetime");
        std::erase(left, "dv.ink.shape");
        return running(pad.w()) == left;
    };
    {
        Node node(board, log, kCompileMs, kForIPads);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        {
            Pad pad(pairing_in(log));
            REQUIRE_MESSAGE(joined(pad), text_of(log));
            const Run off = clang(board, "", for_every_ipad(R"cpp(
                w.enable_system(ipad, "dv.lifetime", false);
                w.remove_system(ipad, "dv.ink.shape");
                w.set_how_often(ipad, "dv.video.clock", dv::every(5));
                w.system(ipad, "dv.nothing");
            )cpp"));
            CHECK_MESSAGE(off.output.find("no system or observer named dv.nothing") != std::string::npos, off.output);
            CHECK_MESSAGE(pad.until([&] { return as_left(pad) && pad.w().how_often("dv.video.clock") == dv::every(5); }), text_of(log));
            const Run list = clang(board, "", for_every_ipad(R"cpp(
                for (const auto& s : w.systems(ipad))
                    if (!s.on || s.how_often.seconds) dv::code_process::print(s.name + (s.on ? " every " + std::to_string(int(s.how_often.seconds)) : " off") + "\n");
            )cpp"));
            CHECK_MESSAGE(list.output.find("dv.lifetime off\n") != std::string::npos, list.output);
            CHECK_MESSAGE(list.output.find("dv.video.clock every 5\n") != std::string::npos, list.output);
        }
        Pad opened(found_in(log));
        REQUIRE_MESSAGE(joined(opened), text_of(log));
        opened.run(20);
        CHECK(as_left(opened));
        opened.library.reset();
        opened.machine.stop();
        node.stop();
    }
    Node node(board, again, kCompileMs, kForIPads);
    Pad pad(found_in(again));
    REQUIRE_MESSAGE(joined(pad), text_of(again));
    pad.run(20);
    CHECK(as_left(pad));
}
