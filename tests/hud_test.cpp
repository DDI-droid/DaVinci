#include <doctest/doctest.h>

#include "davinci/lib/hud.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "input_rig.hpp"

using namespace input_rig;

TEST_CASE("hud: screen placement is independent of a distant camera and zoom") {
    Rig r;
    Id group = r.w->create(r.viewer);
    Placement parent;
    parent.pos = {100, 200, 0};
    parent.scale = {2, 2, 1};
    r.w->set(group, parent);
    Id button = r.w->create(group);
    Placement local;
    local.pos = {1, 3, 0};
    r.w->set(button, local);
    r.w->set(button, Bounds{{0, 0, 0}, {10, 20, 0}});
    for (float zoom : {0.001f, 1.0f, 1000.0f}) {
        ViewState view;
        view.camera = {9007199254740992.0, -9007199254740992.0, 0};
        view.zoom = zoom;
        r.w->set(r.viewer, view);
        const auto at = hud::screen_placement(*r.w, r.viewer, button);
        REQUIRE(at);
        CHECK(at->pos.x == doctest::Approx(102));
        CHECK(at->pos.y == doctest::Approx(206));
        CHECK(at->bmax.x == doctest::Approx(122));
        CHECK(at->bmax.y == doctest::Approx(246));
    }
    CHECK_FALSE(hud::screen_placement(*r.w, r.viewer, r.root));
}

TEST_CASE("hud: screen picking is isolated by view and is independent of board coordinates") {
    Rig r;
    Id other = r.w->create(r.device);
    r.w->set(other, ViewState{});
    Id first = r.box(10, 20, 30, 40, r.viewer);
    Id second = r.box(10, 20, 30, 40, other);
    r.settle();
    const auto& mine = r.lib.picking().at_screen(r.viewer, {15, 25}, Source::Finger, 0);
    REQUIRE(mine.size() == 1);
    CHECK(mine.front().element.id == first);
    const auto& theirs = r.lib.picking().at_screen(other, {15, 25}, Source::Finger, 0);
    REQUIRE(theirs.size() == 1);
    CHECK(theirs.front().element.id == second);
    CHECK(r.lib.picking().at({15, 25}, r.w->board_step(), Source::Finger, 0).empty());
    r.w->destroy(first);
    CHECK(r.lib.picking().at_screen(r.viewer, {15, 25}, Source::Finger, 0).empty());
}

TEST_CASE("hud: a pointer reaches the view control before the board") {
    Rig r;
    Id board = r.box(10, 20, 30, 40);
    Id control = r.box(10, 20, 30, 40, r.viewer);
    r.raw_input(board);
    r.raw_input(control);
    r.settle();
    r.feed(pointer(1, Phase::Down, 15, 25));
    r.feed(pointer(1, Phase::Up, 15, 25));
    CHECK((r.raw_phases(control) == std::vector<Phase>{Phase::Down, Phase::Up}));
    CHECK(r.raw_phases(board).empty());
    r.w->destroy(control);
    r.settle();
    r.feed(pointer(2, Phase::Down, 15, 25));
    r.feed(pointer(2, Phase::Up, 15, 25));
    CHECK((r.raw_phases(board) == std::vector<Phase>{Phase::Down, Phase::Up}));
}

TEST_CASE("hud: a screen tap selects a tool at a distant camera") {
    Rig r;
    LocalHolds holds(*r.w);
    install(*r.router, holds);
    Id tool = r.w->create();
    Id control = r.box(10, 20, 30, 40, r.viewer);
    r.w->set(control, hud::ToolChoice{tool});
    r.w->set(control, Gestures{gesture_bit(GestureKind::Tap)});
    ViewState view;
    view.camera = {9007199254740992.0, 9007199254740992.0, 0};
    view.zoom = 0.01f;
    r.w->set(r.viewer, view);
    r.settle();
    Input down = pointer(1, Phase::Down, 0, 0);
    down.screen = {15, 25};
    down.at = {view.camera.x, view.camera.y};
    Input up = down;
    up.phase = Phase::Up;
    r.feed(down);
    r.feed(up);
    const ActiveTool* selected = r.w->get<ActiveTool>(r.viewer);
    REQUIRE(selected);
    CHECK(selected->tool == tool);
}

TEST_CASE("hud: voice is local and not saved") {
    Rig r;
    const TypeId type = r.w->type<hud::Voice>();
    const auto flags = r.w->store().types[type].flags;
    CHECK((flags & kTypeNoSync) != 0);
    CHECK((flags & kTypeNoSave) != 0);
    r.w->set(r.viewer, hud::Voice{hud::VoiceState::Listening, {}, 0.5f, 0.0f});
    CHECK(r.w->get<hud::Voice>(r.viewer)->heard == doctest::Approx(0.5f));
}

TEST_CASE("hud: tapping an added tool control selects its tool for its view") {
    Rig r;
    Id tool = r.w->create(r.device);
    Id palette = r.w->create(r.viewer);
    Id button = r.w->create(palette);
    r.w->set(button, hud::ToolChoice{tool});
    r.w->emit(button, Tap{0, r.viewer, {}});
    r.w->dispatch();
    const ActiveTool* selected = r.w->get<ActiveTool>(r.viewer);
    REQUIRE(selected);
    CHECK(selected->tool == tool);
    r.w->remove<hud::ToolChoice>(button);
    Id other = r.w->create(r.device);
    r.w->set(r.viewer, ActiveTool{other});
    r.w->emit(button, Tap{0, r.viewer, {}});
    r.w->dispatch();
    CHECK(r.w->get<ActiveTool>(r.viewer)->tool == other);
}

TEST_CASE("hud: a colour control changes only its own active ink tool") {
    Rig r;
    Id tool = r.w->create(r.device);
    r.w->set(tool, ink_input::InkTool{});
    r.w->set(r.viewer, ActiveTool{tool});
    Id other_view = r.w->create(r.device);
    r.w->set(other_view, ViewState{});
    Id swatch = r.w->create(r.viewer);
    r.w->set(swatch, hud::ColourChoice{{0.2f, 0.4f, 0.8f, 1}});
    r.w->emit(swatch, Tap{0, other_view, {}});
    r.w->dispatch();
    CHECK(r.w->get<ink_input::InkTool>(tool)->brush.color.x == 0);
    r.w->emit(swatch, Tap{0, r.viewer, {}});
    r.w->dispatch();
    const auto colour = r.w->get<ink_input::InkTool>(tool)->brush.color;
    CHECK(colour.x == doctest::Approx(0.2f));
    CHECK(colour.y == doctest::Approx(0.4f));
    CHECK(colour.z == doctest::Approx(0.8f));
}

TEST_CASE("hud: a tool control cannot change a different view or select a deleted tool") {
    Rig r;
    Id other_view = r.w->create(r.device);
    r.w->set(other_view, ViewState{});
    Id tool = r.w->create(r.device);
    Id button = r.w->create(r.viewer);
    r.w->set(button, hud::ToolChoice{tool});
    r.w->emit(button, Tap{0, other_view, {}});
    r.w->dispatch();
    CHECK_FALSE(r.w->has<ActiveTool>(other_view));
    r.w->destroy(tool);
    r.w->emit(button, Tap{0, r.viewer, {}});
    r.w->dispatch();
    CHECK_FALSE(r.w->has<ActiveTool>(r.viewer));
}
