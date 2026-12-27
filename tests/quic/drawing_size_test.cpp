// An agent's drawing that says how big it is, made on the main node and shown on an iPad: each works out its bounds itself.
#include <array>
#include <vector>

#include "davinci/lib/picking.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "wires_rig.hpp"

namespace quic_test {
namespace {

TEST_CASE("drawing: one with a size is hit by a touch and has its bounds on the main node and on the iPad, though bounds never cross") {
    Rig r;
    World& w = r.w();
    const Id board = dv::machines::board_of(w, r.pad_machine);
    const Id drawing = w.create(board), plain = w.create(board);
    dv::Placement at;
    at.pos = {100, 50, 0};
    w.set(drawing, at);
    const std::array<std::byte, 4> recipe{};
    w.set(drawing, dv::RenderDescription{w.payloads().put(recipe.data(), recipe.size()), {200, 80}});
    w.set(plain, dv::Bounds{{0, 0, 0}, {10, 10, 0}});
    REQUIRE(r.forest.until([&] { return r.pw().has<dv::RenderDescription>(drawing) && r.pw().alive(plain); }));
    r.forest.run(kSettle);
    for (Wired* m : {&r.main, &r.pad}) {
        CAPTURE(m == &r.main);
        const dv::Bounds* bounds = m->world().get<dv::Bounds>(drawing);
        REQUIRE(bounds);
        CHECK(bounds->max.x == 200);
        CHECK(bounds->max.y == 80);
        const auto touched = [&](double x, double y) {
            const std::vector<dv::input::Hit>& hits = m->library.picking().at({x, y}, m->world().board_step(), dv::input::Source::Finger, 0);
            return !hits.empty() && hits.front().element.id == drawing;
        };
        CHECK(touched(250, 100));
        CHECK(!touched(350, 100));
    }
    CHECK(w.has<dv::Bounds>(plain));
    CHECK(!r.pw().has<dv::Bounds>(plain));
}

} // namespace
} // namespace quic_test
