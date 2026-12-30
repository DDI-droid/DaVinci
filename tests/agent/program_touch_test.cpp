// An iPad's fingers and Pencil, and a node's keyboard, in programs with a window: over the wire that agents' code makes, through the real compositor, to what the program says it got.
#include <doctest/doctest.h>
#include <linux/input-event-codes.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/trackpad.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "program_rig.hpp"

using namespace std::chrono_literals;
using namespace program_rig;

namespace {

namespace input = dv::input;
using dv::Vec2;
using dv::Vec2d;
using input::Input;
using input::Phase;

const std::string kButton = "button " + std::to_string(BTN_LEFT);
// A Pencil's samples in one step of 60 a second.
constexpr int kSamplesAStep = 4;
// For what a running program is to do.
constexpr int kSoonMs = 10000;

// What the program wrote after this word on each of its lines, in order.
std::vector<std::string> said(const std::string& log, const std::string& word) {
    const std::string all = slurp(log);
    std::vector<std::string> out;
    for (size_t at = 0, end; at < all.size(); at = end + 1) {
        end = std::min(all.find('\n', at), all.size());
        const std::string line = all.substr(at, end - at);
        if (line.starts_with(word + " ")) out.push_back(line.substr(word.size() + 1));
    }
    return out;
}

// The place a program says of a touch, without the touch's number.
std::string place(const std::string& touch) { return touch.substr(touch.find(' ') + 1); }

std::string pixel(double x, double y) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f %.1f", x, y);
    return text;
}

// An iPad's own fingers and Pencil, as its app feeds them.
struct Hands {
    IPad& pad;
    input::LocalHolds holds{pad.w()};
    input::Router router{pad.w(), pad.library.picking(), pad.view};
    Id finger = part(input::Source::Finger), pencil = part(input::Source::Pencil);
    std::chrono::nanoseconds now = 1s;

    explicit Hands(IPad& on) : pad(on) {
        input::install(router, holds);
        dv::ink_input::install(router, holds);
    }
    Id part(input::Source source) {
        const Id id = pad.w().create(pad.here);
        pad.w().add<dv::InputSource>(id);
        pad.w().set(id, dv::InputCategory{source});
        pad.w().set(id, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        return id;
    }
    Input sample(Id source, uint64_t pointer, Phase phase, Vec2d at) const {
        Input in;
        in.source = source;
        in.pointer = pointer;
        in.phase = phase;
        in.at = at;
        // Far from the edge where the escape gesture begins.
        in.screen = {float(at.x) + 1000, float(at.y) + 1000};
        return in;
    }
    // A finger's sample that long after the last one.
    void touch_after(std::chrono::milliseconds time, uint64_t finger_number, Phase phase, Vec2d at) {
        now += time;
        Input in = sample(finger, finger_number, phase, at);
        in.time_ns = uint64_t(now.count());
        feed(in);
    }
    void feed(const Input& in) {
        router.on_screen(pad.w().board_step(), 1);
        router.feed(in);
    }
    void touch(uint64_t finger_number, Phase phase, Vec2d at) { feed(sample(finger, finger_number, phase, at)); }
};

// Has the iPad's fingers and Pencil reach the program whose window the entity shows, as agents' code does it.
void touchable(Rig& r, IPad& pad, Id window) {
    r.w.set(window, dv::RenderDescription{{}, {float(kWidth), float(kHeight)}});
    r.w.set(window, input::HandlesGestures{input::HandlesGestures::All});
    r.w.set(window, dv::SendTo<Input>{dv::kMainMachine});
    REQUIRE(r.until([&] { return pad.w().has<dv::Bounds>(window) && pad.w().has<dv::SendTo<Input>>(window) && pad.w().has<input::HandlesGestures>(window); }));
}

// A program whose window an iPad shows, wired both ways as agents' code does it.
struct Touched {
    Rig& r;
    IPad& pad;
    std::string log;
    process::LaunchSpec spec;
    Id program, stream, window;

    Touched(Rig& rig, const std::string& client, size_t on = 0, const std::string& name = "program.log")
        : r(rig), pad(rig.pad(on)), log(rig.dir.path + "/" + name), spec(rig.window("echo pid $$; exec " DV_TEST_CLIENT " " + client, name)), program(rig.start(spec)),
          stream(rig.stream_of(program)), window(rig.show(pad, stream)) {
        touchable(r, pad, window);
        REQUIRE_MESSAGE(r.until([&] { return pad.shown() > 0; }), r.why(window));
    }
    void wire() { r.w.set(window, dv::SendTo<Input>{dv::kMainMachine}); }
    // Where on the board a point of the window is now, in its entity's own units.
    Vec2d at(Vec2 local) const {
        const dv::WorldPlacement& placed = *r.w.get<dv::WorldPlacement>(window);
        const dv::Vec3 from = dv::rotate(placed.rot, {local.x * placed.scale.x, local.y * placed.scale.y, 0});
        return {placed.pos.x + from.x, placed.pos.y + from.y};
    }
    bool soon(const std::function<bool()>& done) const { return r.until(done, kSoonMs); }
    bool says(const std::string& line) const {
        const bool there = soon([&] { return ("\n" + slurp(log)).find("\n" + line + "\n") != std::string::npos; });
        CHECK_MESSAGE(there, line << " is not in:\n" << slurp(log));
        return there;
    }
    size_t count(const std::string& word) const { return said(log, word).size(); }
    void ask(process::Wanted wanted) { r.w.set(program, process::DaVinciProcess{process::store(r.w, spec), wanted}); }
};

// Makes the window a trackpad, as agents' code does it.
void as_trackpad(Rig& r, IPad& pad, Id window, float speed = 1) {
    r.w.set(window, process::TouchMode{.as = process::TouchAs::Trackpad, .speed = speed});
    REQUIRE(r.until([&] {
        const auto* cursor = pad.w().get<process::WindowCursor>(window);
        return cursor && cursor->picture;
    }, kSoonMs));
}

std::vector<Id> cursors(IPad& pad) {
    std::vector<Id> all;
    pad.w().query<const input::CursorPlace>().each([&](Id id, const input::CursorPlace&) { all.push_back(id); });
    return all;
}

// The iPad's one cursor, where it is in its window, and whether it is drawn.
Id cursor(IPad& pad) {
    const std::vector<Id> all = cursors(pad);
    REQUIRE(all.size() == 1);
    return all.front();
}
bool points_at(IPad& pad, Vec2 at) {
    const Vec2 is = pad.w().get<input::CursorPlace>(cursor(pad))->at;
    return std::hypot(is.x - at.x, is.y - at.y) < 0.01;
}
bool drawn(IPad& pad) { return pad.w().has<dv::image::Image>(cursor(pad)); }

// The window on that iPad as dv.share made it there, once a finger on it can reach the program.
Id shared_with(Rig& r, Id window, IPad& pad) {
    const auto there = [&] { return dv::share::in_tree(r.w, window, pad.here); };
    REQUIRE(r.until([&] {
        const Id on = there();
        return on && pad.w().has<dv::Bounds>(on) && pad.w().has<dv::SendTo<Input>>(on) && pad.w().has<input::HandlesGestures>(on);
    }, kSoonMs));
    return there();
}

// The iPad that the entity says controls the program; null while it says nothing.
Id said_on(World& w, Id on) {
    const auto* by = w.get<process::ControlledBy>(on);
    return by ? by->iPad : Id{};
}

// A program whose window is on two iPads.
struct Both {
    Rig r{2};
    Touched t;
    IPad &one, &other;
    Id theirs;
    Hands first, second;

    explicit Both(const std::string& client) : t(r, client), one(t.pad), other(r.pad(1)), theirs(shared_with(r, t.window, other)), first(one), second(other) {}
    void trackpads() {
        as_trackpad(r, one, t.window);
        REQUIRE(t.soon([&] { return other.w().has<process::WindowCursor>(theirs); }));
    }
    void control(const process::ControlledBy& by) { r.w.set(t.program, by); }
    // Whether the program and both windows come to say that this one controls it.
    bool controls(const IPad& iPad) {
        return t.soon([&] { return said_on(r.w, t.program) == iPad.here && said_on(one.w(), t.window) == iPad.here && said_on(other.w(), theirs) == iPad.here; });
    }
    // As long as what shouldn't arrive would take.
    void settle() { r.run_for(200ms); }
};

// What the programs draw in two seconds, once what changed last has reached them.
double frames_in_two_seconds(Rig& r) {
    r.run_for(300ms);
    const uint64_t before = r.pictures.came();
    r.run_for(2s);
    return double(r.pictures.came() - before);
}

// An event on the main node, as a keyboard there or agents' code raises it.
Input key(Id source, uint32_t usage, Phase phase) {
    Input in;
    in.kind = input::Kind::Key;
    in.source = source;
    in.code = usage;
    in.phase = phase;
    return in;
}

Input text(std::string_view what) {
    Input in;
    in.kind = input::Kind::Text;
    in.text_len = uint8_t(what.copy(in.text, sizeof(in.text)));
    return in;
}

constexpr uint32_t kUsageA = dv::hid::usage(dv::hid::kKeyboardKeypad, 0x04);
const std::string kKeyA = "key " + std::to_string(KEY_A);

} // namespace

TEST_CASE("program touch: a finger on the iPad is a touch on the pixel under it, also when the window is moved, scaled and turned") {
    Rig r;
    Touched t(r, "show 336699");
    Hands hands(t.pad);
    size_t touches = 0;
    const auto lands = [&](const dv::Placement& placed, Vec2 size) {
        r.w.set(t.window, placed);
        r.w.set(t.window, dv::RenderDescription{{}, size});
        REQUIRE(r.until([&] {
            const dv::WorldPlacement* there = t.pad.w().get<dv::WorldPlacement>(t.window);
            const dv::Bounds* covers = t.pad.w().get<dv::Bounds>(t.window);
            return there->pos.x == placed.pos.x && there->scale.x == placed.scale.x && covers && covers->max.x == size.x;
        }));
        r.run_for(100ms);
        // A quarter across and three quarters down.
        const Vec2d at = t.at({size.x / 4, size.y * 3 / 4});
        ++touches;
        hands.touch(touches, Phase::Down, at);
        hands.touch(touches, Phase::Up, at);
        REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-up") == touches; }), slurp(t.log));
        CHECK(place(said(t.log, "touch-down").back()) == pixel(kWidth / 4, kHeight * 3 / 4));
    };
    lands({}, {float(kWidth), float(kHeight)});
    dv::Placement placed;
    placed.pos = {700, -300, 0};
    lands(placed, {float(kWidth), float(kHeight)});
    placed.scale = {1.5f, 0.5f, 1};
    lands(placed, {float(kWidth), float(kHeight)});
    const float half_turn = 0.4f;
    placed.rot = {0, 0, std::sin(half_turn), std::cos(half_turn)};
    lands(placed, {float(kWidth), float(kHeight)});
    // The picture covers the entity, however large that is.
    lands(placed, {80, 90});
}

TEST_CASE("program touch: without the wire for input nothing arrives, though the picture does; with it no other program hears anything") {
    Rig r;
    Touched t(r, "show 336699");
    Hands hands(t.pad);
    Touched other(r, "show 996633", 0, "other.log");
    dv::Placement aside;
    aside.pos = {2 * kWidth, 0, 0};
    r.w.set(other.window, aside);
    r.w.remove<dv::SendTo<Input>>(t.window);
    REQUIRE(r.until([&] { return !t.pad.w().has<dv::SendTo<Input>>(t.window) && t.pad.w().get<dv::WorldPlacement>(other.window)->pos.x == aside.pos.x; }));
    hands.touch(1, Phase::Down, t.at({10, 20}));
    hands.touch(1, Phase::Up, t.at({10, 20}));
    r.run_for(500ms);
    CHECK(slurp(t.log).find("touch") == std::string::npos);

    t.wire();
    REQUIRE(r.until([&] { return t.pad.w().has<dv::SendTo<Input>>(t.window); }));
    hands.touch(2, Phase::Down, t.at({10, 20}));
    hands.touch(2, Phase::Up, t.at({10, 20}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-up") == 1; }), slurp(t.log));
    r.run_for(200ms);
    CHECK(slurp(other.log).find("touch") == std::string::npos);
}

TEST_CASE("program touch: two fingers are two touches at once, and every sample of each arrives in order") {
    constexpr int kSteps = 30;
    Rig r;
    Touched t(r, "show 336699");
    Hands hands(t.pad);
    hands.touch(1, Phase::Down, t.at({10, 20}));
    hands.touch(2, Phase::Down, t.at({200, 20}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-down") == 2; }), slurp(t.log));
    const std::vector<std::string> down = said(t.log, "touch-down");
    const auto number = [](const std::string& touch) { return touch.substr(0, touch.find(' ')); };
    REQUIRE(number(down[0]) != number(down[1]));

    std::vector<std::string> first, second;
    for (int i = 1; i <= kSteps * kSamplesAStep; ++i) {
        hands.touch(1, Phase::Move, t.at({10, 20 + float(i)}));
        hands.touch(2, Phase::Move, t.at({200, 20 + float(i)}));
        first.push_back(number(down[0]) + " " + pixel(10, 20 + i));
        second.push_back(number(down[1]) + " " + pixel(200, 20 + i));
        if (i % kSamplesAStep == 0) r.run_for(1ms);
    }
    hands.touch(1, Phase::Up, t.at({10, 140}));
    hands.touch(2, Phase::Up, t.at({200, 140}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-up") == 2; }), slurp(t.log));
    std::vector<std::string> got[2];
    for (const std::string& moved : said(t.log, "touch-motion")) got[number(moved) == number(down[1])].push_back(moved);
    CHECK(got[0] == first);
    CHECK(got[1] == second);
}

TEST_CASE("program touch: a Pencil stroke arrives with every sample, and with the pressure it settled at") {
    constexpr int kSamples = 80, kLate = 6;
    Rig r;
    Touched t(r, "pen 336699");
    Hands hands(t.pad);
    bool estimated = false;
    SUBCASE("measured at once") {}
    SUBCASE("estimated first, and settled some samples later") { estimated = true; }
    const auto pressure = [](int i) { return 0.2f + float(i) / 200; };
    const auto wrote = [](float pressed) { return std::to_string(uint32_t(double(pressed) * 65535)); };

    hands.feed(hands.sample(hands.pencil, 1, Phase::Hover, t.at({20, 30})));
    REQUIRE_MESSAGE(t.says("pen-motion " + pixel(20, 30)), slurp(t.log));
    std::vector<std::string> places{pixel(20, 30)}, pressures;
    const auto settle = [&](int i) {
        Input in = hands.sample(hands.pencil, 2, Phase::Move, t.at({20 + float(i), 40}));
        in.kind = input::Kind::Settle;
        in.of = uint64_t(i + 1);
        in.pressure = pressure(i);
        hands.feed(in);
        pressures.push_back(wrote(pressure(i)));
    };
    for (int i = 0; i < kSamples; ++i) {
        Input in = hands.sample(hands.pencil, 2, i ? Phase::Move : Phase::Down, t.at({20 + float(i), 40}));
        in.altitude = 0.8f;
        in.pressure = estimated ? 0.9f : pressure(i);
        in.flags = estimated ? uint8_t(input::kEstimated) : uint8_t(0);
        in.of = uint64_t(i + 1);
        hands.feed(in);
        places.push_back(pixel(20 + i, 40));
        // The hover's end comes after the touch that follows it.
        if (!i) hands.feed(hands.sample(hands.pencil, 1, Phase::HoverEnd, t.at({20, 30})));
        if (!estimated) pressures.push_back(wrote(pressure(i)));
        else if (i >= kLate) settle(i - kLate);
        if (i % kSamplesAStep == 0) r.run_for(1ms);
    }
    if (estimated)
        for (int i = kSamples - kLate; i < kSamples; ++i) settle(i);
    hands.feed(hands.sample(hands.pencil, 2, Phase::Up, t.at({20 + float(kSamples), 40})));
    places.push_back(pixel(20 + kSamples, 40));
    REQUIRE_MESSAGE(t.says("pen-out"), slurp(t.log));
    CHECK(said(t.log, "pen-motion") == places);
    CHECK(slurp(t.log).find("pen-down") != std::string::npos);
    CHECK(slurp(t.log).find("pen-tilt") != std::string::npos);
    std::vector<std::string> got = said(t.log, "pen-pressure");
    if (!got.empty() && got.back() == "0") got.pop_back();
    if (!got.empty() && estimated) got.erase(got.begin());
    CHECK(got == pressures);
}

TEST_CASE("program touch: a program that doesn't listen for touch gets the mouse, and so does one whose window's TouchMode says so") {
    Rig r;
    std::optional<process::TouchAs> as;
    std::string client = "mouse 336699";
    SUBCASE("it doesn't listen") {}
    SUBCASE("TouchMode") {
        client = "show 336699";
        as = process::TouchAs::Mouse;
    }
    Touched t(r, client);
    Hands hands(t.pad);
    if (as) r.w.set(t.window, process::TouchMode{*as});
    hands.touch(1, Phase::Down, t.at({40, 50}));
    REQUIRE(t.says(kButton + " 1"));
    CHECK(t.says("pointer-enter " + pixel(40, 50)));
    hands.touch(1, Phase::Up, t.at({40, 50}));
    CHECK(t.says(kButton + " 0"));
    CHECK(slurp(t.log).find("touch") == std::string::npos);
}

TEST_CASE("program touch: whatever ends a touch early lifts it in the program") {
    Rig r;
    Touched t(r, "show 336699");
    auto hands = std::make_unique<Hands>(t.pad);
    hands->touch(1, Phase::Down, t.at({40, 50}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-down") == 1; }), slurp(t.log));
    CHECK(slurp(t.log).find("touch-cancel") == std::string::npos);
    SUBCASE("the wire is taken away") { r.w.remove<dv::SendTo<Input>>(t.window); }
    SUBCASE("the entity is deleted") { r.w.destroy(t.window); }
    SUBCASE("the picture is no longer drawn") { r.w.remove<dv::StreamSource>(t.stream); }
    SUBCASE("the escape gesture") { hands->router.escape(); }
    SUBCASE("the iPad is gone") {
        hands.reset();
        r.forest.machines.clear();
        r.pads.clear();
    }
    t.says("touch-cancel");
    CHECK(r.runs(t.program));
}

TEST_CASE("program touch: a window that is no longer drawn lifts the Pencil, and once it is again the next stroke arrives") {
    Rig r;
    Touched t(r, "pen 336699");
    Hands hands(t.pad);
    const auto pencil = [&](uint64_t contact, Phase phase, Vec2 at) { hands.feed(hands.sample(hands.pencil, contact, phase, t.at(at))); };
    std::function<void()> take, give;
    SUBCASE("the program's entity has no StreamSource any more") {
        take = [&] { r.w.remove<dv::StreamSource>(t.stream); };
        give = [&] { r.w.set(t.stream, dv::StreamSource{}); };
    }
    SUBCASE("the window's entity has no RenderOn any more") {
        take = [&] { r.w.remove<dv::RenderOn>(t.window); };
        give = [&] { r.w.set(t.window, dv::RenderOn{dv::RenderMethod::Process}); };
    }
    pencil(1, Phase::Down, {20, 30});
    REQUIRE(t.says("pen-down"));
    take();
    r.run_for(200ms);
    pencil(1, Phase::Up, {20, 30});
    t.says("pen-out");
    const size_t shown = t.pad.shown();
    give();
    REQUIRE_MESSAGE(r.until([&] { return t.pad.shown() > shown; }), r.why(t.window));
    pencil(2, Phase::Down, {60, 70});
    t.says("pen-motion " + pixel(60, 70));
}

TEST_CASE("program touch: an iPad whose app ends without a goodbye and is back between two steps holds nothing down any more") {
    int away = 0;
    Rig r(0);
    quic_test::UdpRelay relay(quic_test::address_of(*r.main.stack));
    const auto app = [&](std::unique_ptr<World> world) {
        quic_test::Start how;
        how.world = std::move(world);
        how.main_address = relay.address();
        return std::make_unique<IPad>("programs-pad", r.main, std::move(how));
    };
    r.join(app(nullptr));
    Touched t(r, "mouse 336699");
    const std::string saved = r.dir.path + "/pad";
    auto saver = std::make_unique<dv::save::Saver>(r.pad().w(), saved, 1);
    const Id iPad = r.pad().here;
    const auto link = r.main.network->link_of(dv::machines::end_to(r.w, dv::kMainMachine, iPad));
    r.w.on_set<dv::ConnectionState>("test.away", [&](World& w, Id end, const dv::ConnectionState& now) { away += w.parent(end) == dv::kMainMachine && now.status != dv::ConnectionStatus::Up; });
    auto hands = std::make_unique<Hands>(r.pad());
    hands->touch(1, Phase::Down, t.at({40, 50}));
    REQUIRE(t.says(kButton + " 1"));

    relay.block(true);
    hands.reset();
    const std::unique_ptr<World> ended = std::move(r.pad().machine.world);
    r.forest.machines.clear();
    r.pads.clear();
    saver.reset();
    relay.block(false);
    std::unique_ptr<World> again = dv::save::load(saved, [] { return test_world(900); }).world;
    REQUIRE(again);
    again->payloads().backing = dv::save::payload_reader(saved);
    // The main node takes no step before the new connection is there.
    std::unique_ptr<IPad> back = app(std::move(again));
    REQUIRE(quic_test::wait_until([&] {
        back->w().step();
        return r.main.stack->link_stats(link)->connections == 2 && quic_test::up(back->w(), iPad, dv::kMainMachine);
    }, quic_test::kJoinMs));
    std::this_thread::sleep_for(50ms);
    r.join(std::move(back));
    CHECK(away == 0);
    t.says(kButton + " 0");

    // A finger that is still down would make the next one a scroll.
    Hands next(r.pad());
    next.touch(1, Phase::Down, t.at({60, 70}));
    CHECK_MESSAGE(t.soon([&] { return t.count("button") == 3; }), slurp(t.log));
    next.touch(1, Phase::Up, t.at({60, 70}));
    CHECK_MESSAGE(t.soon([&] { return t.count("button") == 4; }), slurp(t.log));
}

TEST_CASE("program touch: two iPads whose touches code merges hold a finger down in one window, and when one of them is gone the other's doesn't stay down") {
    std::string client = "show 336699", down = "touch-down", up = "touch-up", leaves_behind = "touch-cancel";
    size_t lifted = 1;
    SUBCASE("touches") {}
    SUBCASE("the mouse") {
        client = "mouse 336699";
        down = up = "button";
        leaves_behind = kButton + " 0";
        lifted = 4;
    }
    Rig r(2);
    Touched t(r, client);
    touchable(r, r.pad(1), r.show(r.pad(1), t.stream));
    r.w.set(t.program, process::ControlledBy{.how = process::Control::Merge});
    const Id gone = r.pad(0).here;
    const Vec2d at = t.at({40, 50});
    auto leaves = std::make_unique<Hands>(r.pad(0));
    Hands stays(r.pad(1));
    leaves->touch(1, Phase::Down, at);
    REQUIRE_MESSAGE(t.soon([&] { return t.count(down) == 1; }), slurp(t.log));
    // Over a program that doesn't know touch the second finger makes it a scroll, and the button goes up.
    stays.touch(1, Phase::Down, at);
    REQUIRE_MESSAGE(t.soon([&] { return t.count(down) == 2; }), slurp(t.log));

    leaves.reset();
    r.forest.machines.erase(r.forest.machines.begin());
    r.pads.erase(r.pads.begin());
    REQUIRE(r.until([&] { return !quic_test::up(r.w, dv::kMainMachine, gone); }));
    t.says(leaves_behind);
    r.run_for(200ms);
    stays.touch(1, Phase::Up, at);
    stays.touch(2, Phase::Down, at);
    CHECK_MESSAGE(t.soon([&] { return t.count(down) == 3; }), slurp(t.log));
    stays.touch(2, Phase::Up, at);
    CHECK_MESSAGE(t.soon([&] { return t.count(up) == lifted; }), slurp(t.log));
}

TEST_CASE("program touch: a keyboard bound to a program sends it key codes, and text that code raises is written") {
    Rig r;
    SUBCASE("keys") {
        Touched t(r, "show 336699");
        const Id keyboard = r.w.create(r.root);
        r.w.add<dv::InputSource>(keyboard);
        r.w.set(keyboard, dv::InputCategory{input::Source::Keyboard});
        r.w.emit(t.program, key(keyboard, kUsageA, Phase::Down));
        CHECK(t.says(kKeyA + " 1"));
        r.w.emit(t.program, key(keyboard, kUsageA, Phase::Up));
        CHECK(t.says(kKeyA + " 0"));
        r.w.emit(t.window, key(keyboard, kUsageA + 1, Phase::Down));
        CHECK(t.says("key " + std::to_string(KEY_B) + " 1"));
        // Unplugged while it is held.
        r.w.destroy(keyboard);
        CHECK(t.says("key " + std::to_string(KEY_B) + " 0"));
    }
    SUBCASE("text") {
        Touched t(r, "text 336699");
        REQUIRE(t.says("text-enabled"));
        r.w.emit(t.program, text("héllo"));
        CHECK(t.says("commit héllo"));
    }
}

TEST_CASE("program touch: another size in its launch spec resizes a running program's display, and the program isn't started again") {
    Rig r;
    Touched t(r, "show 336699");
    Hands hands(t.pad);
    t.spec.display = {640, 300};
    t.ask(process::Wanted::Running);
    CHECK(t.says("resized 640x300"));
    CHECK(t.soon([&] {
        const surface::Surface& s = t.pad.pixels.shown.back().head.surface;
        return s.width == 640 && s.height == 300;
    }));
    CHECK(t.count("pid") == 1);
    CHECK(r.runs(t.program));
    hands.touch(1, Phase::Down, t.at({float(kWidth) / 2, float(kHeight) / 2}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-down") == 1; }), slurp(t.log));
    CHECK(place(said(t.log, "touch-down").back()) == pixel(320, 150));

    // Anything else starts it anew.
    t.spec.env = {"DV_TEST_OTHER=1"};
    t.ask(process::Wanted::Running);
    CHECK(t.soon([&] { return t.count("pid") == 2; }));
}

TEST_CASE("program touch: a program draws as often as the display of the iPad that shows it, but no more than code allows") {
    Rig r;
    const Id program = r.start(r.window(kAnimate)), window = r.show(r.pad(), r.stream_of(program));
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 0; }), r.why(window));
    const double at_60 = frames_in_two_seconds(r);
    r.pad().show_at(120);
    const double at_120 = frames_in_two_seconds(r);
    r.w.set(window, dv::PictureStream{.video_rate = 30});
    const double at_30 = frames_in_two_seconds(r);
    r.w.remove<dv::StreamSink>(window);
    const double unseen = frames_in_two_seconds(r);
    MESSAGE("frames in two seconds: " << at_60 << " at 60 a second, " << at_120 << " at 120, " << at_30 << " with a video_rate of 30, " << unseen << " unseen");
    CHECK(at_120 > 1.6 * at_60);
    CHECK(at_30 < 0.7 * at_60);
    CHECK(unseen > 0.8 * at_60);
    CHECK(unseen < 1.2 * at_60);
}

TEST_CASE("program touch: a program that reads nothing holds up no step, and gets everything in order once it reads again") {
    constexpr int kSteps = 100, kMoves = 5000;
    Rig r;
    Touched t(r, "show 336699");
    Hands hands(t.pad);
    hands.touch(1, Phase::Down, t.at({0, 0}));
    REQUIRE_MESSAGE(t.soon([&] { return t.count("touch-down") == 1; }), slurp(t.log));
    t.ask(process::Wanted::Paused);
    REQUIRE(t.soon([&] { return r.w.get<process::ProcessState>(t.program)->doing == process::Doing::Paused; }));

    const auto place_of = [](int i) { return Vec2{float(i % int(kWidth)), float(i / int(kWidth))}; };
    std::vector<double> took;
    for (int i = 1; i <= kMoves; ++i) {
        hands.touch(1, Phase::Move, t.at(place_of(i)));
        if (i % (kMoves / kSteps)) continue;
        const auto before = std::chrono::steady_clock::now();
        r.w.step();
        took.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count());
        t.pad.w().step();
        std::this_thread::sleep_for(2ms);
    }
    std::sort(took.begin(), took.end());
    MESSAGE("a step with " << kMoves / kSteps << " samples for a program that is paused: " << took[took.size() / 2] << " ms, at most " << took.back());
    CHECK(took[took.size() / 2] < 5);
    CHECK(t.count("touch-motion") == 0);

    t.ask(process::Wanted::Running);
    CHECK(t.soon([&] { return t.count("touch-motion") == size_t(kMoves); }));
    const std::vector<std::string> got = said(t.log, "touch-motion");
    int wrong = 0;
    for (int i = 0; i < int(got.size()); ++i) wrong += place(got[size_t(i)]) != pixel(place_of(i + 1).x, place_of(i + 1).y);
    CHECK(wrong == 0);
}

TEST_CASE("program touch: a program starts on the GPU that makes its pictures, unless code names another") {
    Rig r(1, settings(), [](process::Windows& windows) { windows.gpu = [] { return std::string("/dev/dri/renderD200"); }; });
    process::LaunchSpec spec = r.window("echo gpu $WLR_RENDER_DRM_DEVICE; " + kShow);
    spec.env = {"WLR_RENDERER=pixman"};
    r.start(spec);
    CHECK(r.until([&] { return said(spec.log, "gpu") == std::vector<std::string>{"/dev/dri/renderD200"}; }, kSoonMs));
    spec.log = r.dir.path + "/other.log";
    spec.env.push_back("WLR_RENDER_DRM_DEVICE=/dev/dri/renderD201");
    r.start(spec);
    CHECK(r.until([&] { return said(spec.log, "gpu") == std::vector<std::string>{"/dev/dri/renderD201"}; }, kSoonMs));
}

TEST_CASE("program touch: on a trackpad window a finger moves the iPad's cursor in the same step and the program's pointer as far, by the window's scale and the speed") {
    constexpr int kSteps = 30;
    Rig r;
    Touched t(r, "mouse 336699");
    Hands hands(t.pad);
    const Vec2 size{float(kWidth) / 2, float(kHeight) / 2};
    dv::Placement placed;
    placed.pos = {700, -300, 0};
    placed.scale = {1.5f, 0.5f, 1};
    placed.rot = {0, 0, std::sin(0.4f), std::cos(0.4f)};
    r.w.set(t.window, placed);
    r.w.set(t.window, dv::RenderDescription{{}, size});
    as_trackpad(r, t.pad, t.window, 2);
    REQUIRE(r.until([&] {
        const dv::Bounds* covers = t.pad.w().get<dv::Bounds>(t.window);
        return t.pad.w().get<dv::WorldPlacement>(t.window)->pos.x == placed.pos.x && covers && covers->max.x == size.x;
    }));
    r.run_for(100ms);

    hands.touch(1, Phase::Down, t.at({10, 10}));
    REQUIRE(t.says("pointer-enter " + pixel(kWidth / 2, kHeight / 2)));
    std::vector<std::string> places;
    for (int i = 1; i <= kSteps * kSamplesAStep; ++i) {
        hands.touch(1, Phase::Move, t.at({10 + float(i) / 4, 10 + float(i) / 8}));
        places.push_back(pixel(kWidth / 2 + i, kHeight / 2 + i / 2.0));
        if (i % kSamplesAStep) continue;
        t.pad.w().step();
        CHECK(points_at(t.pad, {size.x / 2 + float(i) / 2, size.y / 2 + float(i) / 4}));
        CHECK(drawn(t.pad));
        r.run_for(1ms);
    }
    CHECK(t.soon([&] { return t.count("motion") >= places.size(); }));
    CHECK(said(t.log, "motion") == places);
    CHECK(t.count("button") == 0);
}

TEST_CASE("program touch: on a trackpad window a tap clicks where the cursor is, a finger that is down again soon after it holds the button, and two that tap are the right one") {
    Rig r;
    Touched t(r, "mouse 336699");
    Hands hands(t.pad);
    as_trackpad(r, t.pad, t.window);
    const auto buttons = [&](size_t count) {
        t.soon([&] { return t.count("button") >= count; });
        r.run_for(200ms);
        return said(t.log, "button");
    };
    const auto finger = [&](std::chrono::milliseconds after, uint64_t number, Phase phase, Vec2 at) { hands.touch_after(after, number, phase, t.at(at)); };
    const std::string left = std::to_string(BTN_LEFT), right = std::to_string(BTN_RIGHT);
    std::vector<std::string> pressed{left + " 1", left + " 0"};
    finger(0ms, 1, Phase::Down, {10, 10});
    finger(20ms, 1, Phase::Move, {13, 11});
    finger(30ms, 1, Phase::Up, {13, 11});
    REQUIRE(buttons(2) == pressed);
    CHECK(said(t.log, "pointer-enter") == std::vector<std::string>{pixel(160, 100)});
    CHECK(said(t.log, "motion") == std::vector<std::string>{pixel(163, 101)});

    SUBCASE("a drag") {
        finger(100ms, 2, Phase::Down, {50, 50});
        pressed.push_back(left + " 1");
        CHECK(buttons(3) == pressed);
        finger(500ms, 2, Phase::Move, {90, 60});
        CHECK(t.says("motion " + pixel(203, 111)));
        SUBCASE("to its end") { finger(20ms, 2, Phase::Up, {90, 60}); }
        SUBCASE("whose wire is taken away") { r.w.remove<dv::SendTo<Input>>(t.window); }
        SUBCASE("whose mode is taken away") {
            r.w.remove<process::TouchMode>(t.window);
            r.run_for(200ms);
            finger(20ms, 2, Phase::Move, {100, 60});
        }
        pressed.push_back(left + " 0");
        CHECK(buttons(4) == pressed);
        CHECK(said(t.log, "motion").back() == pixel(203, 111));
    }
    SUBCASE("a double click") {
        finger(100ms, 2, Phase::Down, {50, 50});
        finger(50ms, 2, Phase::Up, {50, 50});
        pressed.insert(pressed.end(), {left + " 1", left + " 0"});
        CHECK(buttons(4) == pressed);
    }
    SUBCASE("a finger that comes later only moves") {
        finger(1000ms, 2, Phase::Down, {50, 50});
        finger(20ms, 2, Phase::Move, {90, 60});
        finger(20ms, 2, Phase::Up, {90, 60});
        CHECK(t.says("motion " + pixel(203, 111)));
        CHECK(buttons(2) == pressed);
    }
    SUBCASE("a finger that rests is no tap") {
        finger(1000ms, 2, Phase::Down, {50, 50});
        finger(600ms, 2, Phase::Up, {50, 50});
        CHECK(buttons(2) == pressed);
    }
    SUBCASE("two fingers") {
        finger(1000ms, 2, Phase::Down, {50, 50});
        finger(20ms, 3, Phase::Down, {90, 50});
        finger(60ms, 2, Phase::Up, {50, 50});
        finger(20ms, 3, Phase::Up, {90, 50});
        pressed.insert(pressed.end(), {right + " 1", right + " 0"});
        CHECK(buttons(4) == pressed);
    }
}

TEST_CASE("program touch: on a trackpad window two fingers scroll the program under its cursor by their mean way") {
    Rig r;
    Touched t(r, "mouse 336699");
    Hands hands(t.pad);
    as_trackpad(r, t.pad, t.window, 3);
    hands.touch(1, Phase::Down, t.at({50, 90}));
    hands.touch(2, Phase::Down, t.at({90, 90}));
    REQUIRE(t.says("pointer-enter " + pixel(160, 100)));
    hands.touch(1, Phase::Move, t.at({50, 40}));
    hands.touch(2, Phase::Move, t.at({90, 60}));
    CHECK(t.says("axis 0 25.0"));
    CHECK(t.says("axis 0 15.0"));
    CHECK(slurp(t.log).find("axis-stop") == std::string::npos);
    hands.touch(1, Phase::Up, t.at({50, 40}));
    hands.touch(2, Phase::Up, t.at({90, 60}));
    CHECK(t.says("axis-stop 0"));
    CHECK(t.count("axis") == 2);
    CHECK(t.count("motion") == 0);
    CHECK(t.count("button") == 0);
    CHECK(points_at(t.pad, {160, 100}));
}

TEST_CASE("program touch: a program that locks the pointer of a trackpad window gets the finger's movements and has no cursor, which then stands where the program says") {
    Rig r;
    Touched t(r, "lock 336699");
    Hands hands(t.pad);
    as_trackpad(r, t.pad, t.window);
    hands.touch(1, Phase::Down, t.at({10, 10}));
    REQUIRE(t.says("locked"));
    REQUIRE(t.soon([&] { return !drawn(t.pad); }));
    hands.touch(1, Phase::Move, t.at({18, 6}));
    CHECK(t.says("relative " + pixel(8, -4) + " " + pixel(8, -4)));
    CHECK(points_at(t.pad, {160, 100}));
    // The program ends the lock with its second movement, and hints at a place.
    hands.touch(1, Phase::Move, t.at({20, 8}));
    REQUIRE(t.says("unlock-requested"));
    CHECK(t.count("motion") == 0);
    CHECK(t.soon([&] { return drawn(t.pad); }));
    CHECK(points_at(t.pad, {11, 22}));
    hands.touch(1, Phase::Move, t.at({25, 13}));
    CHECK(t.says("motion " + pixel(16, 27)));
}

TEST_CASE("program touch: a trackpad window's cursor has the picture and the hot spot that the program sets, an arrow before that, and is gone once the program hides it") {
    Rig r;
    std::string client = "cursor-image 336699";
    SUBCASE("a picture") {}
    SUBCASE("a named shape") { client = "cursor-shape 336699"; }
    Touched t(r, client);
    Hands hands(t.pad);
    as_trackpad(r, t.pad, t.window);
    const auto shown = [&] { return *t.pad.w().get<process::WindowCursor>(t.window); };
    const dv::Hash128 arrow = shown().picture;
    hands.touch_after(0ms, 1, Phase::Down, t.at({10, 10}));
    REQUIRE(t.soon([&] { return shown().picture != arrow && drawn(t.pad); }));
    const process::WindowCursor now = shown();
    const dv::image::Image drawn_now = *t.pad.w().get<dv::image::Image>(cursor(t.pad));
    CHECK(drawn_now.encoded == now.picture);
    const dv::PayloadBytes* file = t.pad.w().payloads().get(now.picture);
    REQUIRE(file);
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    REQUIRE(dv::image::decode_rgba({file->data(), file->size()}, rgba, width, height));
    CHECK(width == drawn_now.width);
    CHECK(height == drawn_now.height);
    if (client.starts_with("cursor-shape")) return;

    CHECK(width == 16);
    CHECK(height == 16);
    CHECK((rgba[0] << 16 | rgba[1] << 8 | rgba[2]) == int(kColour));
    CHECK(rgba[3] == 255);
    // Its hot spot is 3 pixels across and 4 down.
    const dv::Vec3d at = t.pad.w().get<dv::WorldPlacement>(cursor(t.pad))->pos;
    const Vec2d corner = t.at({160 - 3, 100 - 4});
    CHECK(at.x == doctest::Approx(corner.x));
    CHECK(at.y == doctest::Approx(corner.y));
    // This program hides it with the first click.
    hands.touch_after(50ms, 1, Phase::Up, t.at({10, 10}));
    CHECK(t.soon([&] { return !drawn(t.pad); }));
}

TEST_CASE("program touch: only the iPad whose finger is on a trackpad window has a cursor there, and without the wire none has and nothing arrives") {
    Rig r(2);
    Touched t(r, "mouse 336699");
    IPad& other = r.pad(1);
    as_trackpad(r, t.pad, t.window);
    // The same window on the other iPad, which dv.share made.
    const Id theirs = dv::share::in_tree(r.w, t.window, other.here);
    REQUIRE(r.until([&] { return other.w().has<process::WindowCursor>(theirs) && other.w().has<dv::SendTo<Input>>(theirs); }, kSoonMs));
    Hands hands(t.pad);
    hands.touch(1, Phase::Down, t.at({10, 10}));
    hands.touch(1, Phase::Move, t.at({20, 10}));
    REQUIRE(t.says("motion " + pixel(170, 100)));
    r.run_for(200ms);
    CHECK(cursors(t.pad).size() == 1);
    CHECK(cursors(other).empty());
    CHECK(other.w().get<process::WindowCursor>(theirs)->picture == t.pad.w().get<process::WindowCursor>(t.window)->picture);

    r.w.remove<dv::SendTo<Input>>(t.window);
    CHECK(t.soon([&] { return cursors(t.pad).empty(); }));
    hands.touch(1, Phase::Move, t.at({30, 10}));
    hands.touch(1, Phase::Up, t.at({30, 10}));
    hands.touch(2, Phase::Down, t.at({10, 10}));
    r.run_for(200ms);
    CHECK(cursors(t.pad).empty());
    CHECK(t.count("motion") == 1);
}

TEST_CASE("program touch: one iPad controls a program at a time: nothing of another arrives while it holds something down, and after that the next one that touches takes over") {
    Both b("mouse 336699");
    b.first.touch(1, Phase::Down, b.t.at({40, 50}));
    REQUIRE(b.t.says(kButton + " 1"));
    CHECK(b.controls(b.one));
    b.second.touch(1, Phase::Down, b.t.at({100, 60}));
    b.second.touch(1, Phase::Move, b.t.at({110, 60}));
    b.settle();
    b.first.touch(1, Phase::Move, b.t.at({45, 50}));
    CHECK(b.t.says("motion " + pixel(45, 50)));
    CHECK(b.t.count("motion") == 1);
    CHECK(b.t.count("button") == 1);
    CHECK(b.controls(b.one));

    b.first.touch(1, Phase::Up, b.t.at({45, 50}));
    CHECK(b.t.says(kButton + " 0"));
    // Its finger has to come down again.
    b.second.touch(1, Phase::Move, b.t.at({120, 60}));
    b.second.touch(1, Phase::Up, b.t.at({120, 60}));
    b.settle();
    CHECK(b.t.count("button") == 2);
    b.second.touch(2, Phase::Down, b.t.at({100, 60}));
    CHECK(b.t.soon([&] { return b.t.count("button") == 3; }));
    CHECK(said(b.t.log, "motion").back() == pixel(100, 60));
    CHECK(b.controls(b.other));
}

TEST_CASE("program touch: code hands a program over in a drag, which lifts the button, and the pointer is the other iPad's") {
    process::Control how = process::Control::TakeOver;
    SUBCASE("until another one touches") {}
    SUBCASE("until code names another") { how = process::Control::Exclusive; }
    Both b("mouse 336699");
    b.trackpads();
    b.first.touch_after(0ms, 1, Phase::Down, b.t.at({10, 10}));
    b.first.touch_after(30ms, 1, Phase::Up, b.t.at({10, 10}));
    b.first.touch_after(100ms, 2, Phase::Down, b.t.at({10, 10}));
    REQUIRE(b.t.soon([&] { return b.t.count("button") == 3; }));
    b.first.touch_after(500ms, 2, Phase::Move, b.t.at({20, 10}));
    REQUIRE(b.t.says("motion " + pixel(170, 100)));

    b.control({b.other.here, how});
    CHECK(b.t.soon([&] { return b.t.count("button") == 4; }));
    b.first.touch_after(20ms, 2, Phase::Move, b.t.at({30, 10}));
    b.settle();
    CHECK(said(b.t.log, "motion").back() == pixel(170, 100));
    b.second.touch(1, Phase::Down, b.t.at({50, 50}));
    b.second.touch(1, Phase::Move, b.t.at({70, 50}));
    CHECK(b.t.says("motion " + pixel(180, 100)));
    CHECK(b.controls(b.other));

    b.second.touch(1, Phase::Up, b.t.at({70, 50}));
    b.first.touch_after(20ms, 2, Phase::Up, b.t.at({30, 10}));
    b.settle();
    b.first.touch_after(1000ms, 3, Phase::Down, b.t.at({10, 10}));
    b.first.touch_after(20ms, 3, Phase::Move, b.t.at({40, 10}));
    b.settle();
    const bool stays = how == process::Control::Exclusive;
    CHECK(b.controls(stays ? b.other : b.one));
    CHECK(said(b.t.log, "motion").back() == (stays ? pixel(180, 100) : pixel(210, 100)));
    CHECK(b.t.count("button") == 4);
}

TEST_CASE("program touch: a program that code gave to one iPad hears no other") {
    Both b("show 336699");
    b.control({b.other.here, process::Control::Exclusive});
    CHECK(b.controls(b.other));
    const auto touches = [&](Hands& hands, uint64_t number, Vec2 at) {
        hands.touch(number, Phase::Down, b.t.at(at));
        hands.touch(number, Phase::Up, b.t.at(at));
        b.settle();
    };
    touches(b.first, 1, {40, 50});
    CHECK(b.t.count("touch-down") == 0);
    touches(b.second, 1, {100, 60});
    touches(b.first, 2, {40, 50});
    REQUIRE(b.t.soon([&] { return b.t.count("touch-down") > 0; }));
    CHECK(b.t.count("touch-down") == 1);
    CHECK(place(said(b.t.log, "touch-down").back()) == pixel(100, 60));

    b.control({b.one.here, process::Control::Exclusive});
    CHECK(b.controls(b.one));
    touches(b.first, 3, {40, 50});
    CHECK(b.t.soon([&] { return b.t.count("touch-down") == 2; }));
}

TEST_CASE("program touch: the iPad in control goes offline with a finger down, which is lifted, and the next one that touches has control") {
    Rig r(2);
    Touched t(r, "show 336699");
    const Id next = r.pad(1).here;
    shared_with(r, t.window, r.pad(1));
    auto leaves = std::make_unique<Hands>(r.pad(0));
    Hands stays(r.pad(1));
    leaves->touch(1, Phase::Down, t.at({40, 50}));
    REQUIRE(t.soon([&] { return t.count("touch-down") == 1; }));
    const Id gone = r.pad(0).here;
    CHECK(t.soon([&] { return said_on(r.w, t.program) == gone; }));
    leaves.reset();
    r.forest.machines.erase(r.forest.machines.begin());
    r.pads.erase(r.pads.begin());
    REQUIRE(r.until([&] { return !quic_test::up(r.w, dv::kMainMachine, gone); }));
    t.says("touch-cancel");
    stays.touch(1, Phase::Down, t.at({100, 60}));
    CHECK(t.soon([&] { return t.count("touch-down") == 2; }));
    CHECK(t.soon([&] { return said_on(r.w, t.program) == next; }));
}

TEST_CASE("program touch: a program draws as often as the display of the iPad that controls it, and before any does as the fastest that shows it") {
    Both b("animate 336600");
    b.other.show_at(120);
    const auto taps = [&](Hands& hands, const IPad& iPad) {
        hands.touch(1, Phase::Down, b.t.at({40, 50}));
        hands.touch(1, Phase::Up, b.t.at({40, 50}));
        CHECK(b.controls(iPad));
        return frames_in_two_seconds(b.r);
    };
    const double before = frames_in_two_seconds(b.r), at_60 = taps(b.first, b.one), at_120 = taps(b.second, b.other);
    MESSAGE("frames in two seconds: " << before << " before a touch, " << at_60 << " with the iPad of 60 a second in control, " << at_120 << " with that of 120");
    CHECK(before > 1.6 * at_60);
    CHECK(at_120 > 1.6 * at_60);
}

TEST_CASE("program touch: every window of a program says who controls it, also on an iPad that joins later, and only while it shows that program; what else is written there counts for nothing") {
    Both b("show 336699");
    b.control({b.one.here, process::Control::Exclusive});
    CHECK(b.controls(b.one));
    const process::ControlledBy wrong{b.other.here, process::Control::Exclusive};
    b.r.w.set(b.t.window, wrong);
    b.other.w().set(b.theirs, wrong);
    b.second.touch(1, Phase::Down, b.t.at({100, 60}));
    b.first.touch(1, Phase::Down, b.t.at({40, 50}));
    b.settle();
    REQUIRE(b.t.count("touch-down") == 1);
    CHECK(place(said(b.t.log, "touch-down").back()) == pixel(40, 50));
    CHECK(b.controls(b.one));

    b.r.join(std::make_unique<IPad>("programs-pad-late", b.r.main));
    IPad& late = b.r.pad(2);
    const Id there = shared_with(b.r, b.t.window, late);
    CHECK(b.t.soon([&] { return said_on(late.w(), there) == b.one.here; }));
    b.control({late.here, process::Control::Exclusive});
    CHECK(b.controls(late));
    CHECK(b.t.soon([&] { return said_on(late.w(), there) == late.here; }));

    const auto silent = [&] { return !said_on(b.one.w(), b.t.window) && !said_on(b.other.w(), b.theirs) && !said_on(late.w(), there); };
    b.r.w.remove<process::ControlledBy>(b.t.program);
    CHECK(b.t.soon(silent));
    b.control({b.one.here, process::Control::Exclusive});
    CHECK(b.controls(b.one));
    b.r.w.remove<dv::StreamSink>(b.t.window);
    CHECK(b.t.soon(silent));
    CHECK(said_on(b.r.w, b.t.program) == b.one.here);
}

TEST_CASE("program touch: an iPad whose window has no wire for input never gets control") {
    Both b("show 336699");
    const dv::TypeId wire[] = {b.r.w.type<dv::SendTo<Input>>()};
    dv::share::keep_own(b.r.w, b.theirs, wire);
    b.r.w.remove<dv::SendTo<Input>>(b.theirs);
    REQUIRE(b.t.soon([&] { return !b.other.w().has<dv::SendTo<Input>>(b.theirs); }));
    b.second.touch(1, Phase::Down, b.t.at({100, 60}));
    b.settle();
    CHECK_FALSE(b.r.w.has<process::ControlledBy>(b.t.program));
    CHECK(b.t.count("touch-down") == 0);
    b.first.touch(1, Phase::Down, b.t.at({40, 50}));
    CHECK(b.t.soon([&] { return b.t.count("touch-down") == 1; }));
    CHECK(b.controls(b.one));
}

TEST_CASE("program touch: on a trackpad window only the iPad in control has its cursor drawn") {
    Both b("mouse 336699");
    b.trackpads();
    b.first.touch_after(0ms, 1, Phase::Down, b.t.at({10, 10}));
    CHECK(b.controls(b.one));
    CHECK(drawn(b.one));
    b.second.touch_after(0ms, 1, Phase::Down, b.t.at({10, 10}));
    b.settle();
    CHECK(drawn(b.one));
    CHECK_FALSE(drawn(b.other));
    b.first.touch_after(400ms, 1, Phase::Up, b.t.at({10, 10}));
    b.second.touch_after(400ms, 1, Phase::Up, b.t.at({10, 10}));
    b.settle();
    b.second.touch_after(400ms, 2, Phase::Down, b.t.at({10, 10}));
    CHECK(b.t.soon([&] { return drawn(b.other) && !drawn(b.one); }));
    CHECK(b.t.count("button") == 0);
}

TEST_CASE("program touch: with a single iPad no cursor waits for the main node, which says once who controls the program") {
    constexpr int kTouches = 5;
    Rig r;
    Touched t(r, "mouse 336699");
    Hands hands(t.pad);
    as_trackpad(r, t.pad, t.window);
    int times = 0;
    t.pad.w().on_set<process::ControlledBy>("test.said", [&](World&, Id, const process::ControlledBy&) { ++times; });
    for (int i = 1; i <= kTouches; ++i) {
        const Vec2 before{160 + 20 * float(i - 1), 100};
        hands.touch_after(1000ms, uint64_t(i), Phase::Down, t.at({10, 10}));
        t.pad.w().step();
        CHECK(drawn(t.pad));
        CHECK(points_at(t.pad, before));
        if (i == 1) CHECK_FALSE(t.pad.w().has<process::ControlledBy>(t.window));
        hands.touch_after(20ms, uint64_t(i), Phase::Move, t.at({30, 10}));
        hands.touch_after(20ms, uint64_t(i), Phase::Up, t.at({30, 10}));
        CHECK(t.says("motion " + pixel(double(before.x) + 20, 100)));
        CHECK(t.soon([&] { return said_on(t.pad.w(), t.window) == t.pad.here; }));
        CHECK(drawn(t.pad));
    }
    CHECK(times == 1);
}

TEST_CASE("program touch: whatever ends a scroll on a trackpad window early ends it in the program") {
    Both b("mouse 336699");
    b.trackpads();
    b.first.touch(1, Phase::Down, b.t.at({50, 90}));
    b.first.touch(2, Phase::Down, b.t.at({90, 90}));
    b.first.touch(1, Phase::Move, b.t.at({50, 40}));
    REQUIRE(b.t.says("axis 0 25.0"));
    CHECK(b.t.count("axis-stop") == 0);
    SUBCASE("the wire is taken away") { b.r.w.remove<dv::SendTo<Input>>(b.t.window); }
    SUBCASE("the mode is taken away") { b.r.w.remove<process::TouchMode>(b.t.window); }
    SUBCASE("another iPad gets control") { b.control({b.other.here}); }
    CHECK(b.t.says("axis-stop 0"));
    b.settle();
    const std::vector<std::string> stops = said(b.t.log, "axis-stop");
    CHECK(std::count(stops.begin(), stops.end(), "0") == 1);
}

TEST_CASE("program touch: a Pencil that only hovers neither takes control nor keeps it") {
    Both b("pen 336699");
    const auto pencil = [&](Hands& hands, uint64_t contact, Phase phase, Vec2 at) { hands.feed(hands.sample(hands.pencil, contact, phase, b.t.at(at))); };
    pencil(b.first, 1, Phase::Hover, {20, 30});
    REQUIRE(b.t.says("pen-motion " + pixel(20, 30)));
    CHECK_FALSE(b.r.w.has<process::ControlledBy>(b.t.program));
    pencil(b.second, 2, Phase::Down, {60, 70});
    CHECK(b.t.says("pen-out"));
    CHECK(b.t.says("pen-down"));
    const std::string log = slurp(b.t.log);
    CHECK(log.find("pen-out") < log.find("pen-down"));
    CHECK(b.controls(b.other));
    pencil(b.first, 1, Phase::Hover, {25, 30});
    pencil(b.second, 2, Phase::Up, {60, 70});
    b.settle();
    pencil(b.first, 1, Phase::Hover, {30, 30});
    b.settle();
    CHECK(said(b.t.log, "pen-motion").back() == pixel(60, 70));
    pencil(b.first, 3, Phase::Down, {40, 30});
    CHECK(b.t.says("pen-motion " + pixel(40, 30)));
    CHECK(b.controls(b.one));
}

TEST_CASE("program touch: how long a touch takes to the program, and to the picture it drew because of it") {
    using Clock = std::chrono::steady_clock;
    constexpr int kTouches = 25;
    Rig r;
    Touched t(r, "answer 336699");
    Hands hands(t.pad);
    std::string what = "a touch";
    SUBCASE("a touch") {}
    SUBCASE("a movement on a trackpad window") {
        what = "a movement";
        as_trackpad(r, t.pad, t.window);
        hands.touch(1, Phase::Down, t.at({40, 50}));
        REQUIRE(t.says("pointer-enter " + pixel(160, 100)));
    }
    // Both machines take their steps in their own time, the iPad's halfway between the main node's.
    auto main_step = Clock::now(), pad_step = main_step;
    const auto step_until = [&](Clock::duration period, const std::function<bool()>& done) {
        const auto end = Clock::now() + 5s;
        while (!done()) {
            const auto now = Clock::now();
            REQUIRE(now < end);
            if (now >= main_step) {
                r.w.step();
                main_step += period * ((now - main_step) / period + 1);
            }
            if (now >= pad_step) {
                t.pad.w().step();
                t.pad.take();
                pad_step += period * ((now - pad_step) / period + 1);
            }
            std::this_thread::sleep_for(100us);
        }
    };
    uint64_t number = 0;
    for (const int hz : {60, 120}) {
        const auto period = std::chrono::nanoseconds(1000000000 / hz);
        r.w.set(r.root, dv::StepRate{float(hz)});
        t.pad.show_at(float(hz));
        main_step = Clock::now();
        pad_step = main_step + period / 2;
        const auto settled = main_step + 500ms;
        step_until(period, [&] { return Clock::now() > settled; });
        std::vector<double> reached, seen;
        for (int i = 0; i < kTouches; ++i) {
            // Touches come at any time between two steps.
            const auto begin = Clock::now() + 60ms + i * period / kTouches;
            step_until(period, [&] { return Clock::now() >= begin; });
            const size_t shown = t.pad.shown();
            const auto raised = Clock::now();
            ++number;
            if (what == "a touch") hands.touch(number, Phase::Down, t.at({40, 50}));
            else hands.touch(1, Phase::Move, t.at({40 + float(number % 2), 50}));
            step_until(period, [&] { return t.pad.shown() > shown; });
            seen.push_back(std::chrono::duration<double, std::milli>(Clock::now() - raised).count());
            step_until(period, [&] { return t.count("answered") == number; });
            const auto answered = Clock::time_point(std::chrono::nanoseconds(std::stoll(said(t.log, "answered").back())));
            reached.push_back(std::chrono::duration<double, std::milli>(answered - raised).count());
            if (what == "a touch") hands.touch(number, Phase::Up, t.at({40, 50}));
        }
        std::sort(reached.begin(), reached.end());
        std::sort(seen.begin(), seen.end());
        MESSAGE(hz << " steps a second: the program has " << what << " after " << reached[kTouches / 2] << " ms, at most " << reached.back() << "; the iPad has the picture after "
                   << seen[kTouches / 2] << " ms, at most " << seen.back());
        CHECK(reached[kTouches / 2] < 3000.0 / hz);
    }
}
