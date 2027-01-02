#include <doctest/doctest.h>

#include "davinci/lib/hud.hpp"
#include "input_rig.hpp"

using namespace input_rig;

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
