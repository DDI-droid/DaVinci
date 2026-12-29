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

TEST_CASE("program touch: two iPads hold a finger down in one window, and when one of them is gone the other's doesn't stay down") {
    std::string client = "show 336699", down = "touch-down", up = "touch-up";
    size_t lifted = 1;
    SUBCASE("touches") {}
    SUBCASE("the mouse") {
        client = "mouse 336699";
        down = up = "button";
        lifted = 4;
    }
    Rig r(2);
    Touched t(r, client);
    touchable(r, r.pad(1), r.show(r.pad(1), t.stream));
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
    const auto in_two_seconds = [&] {
        r.run_for(300ms);
        const uint64_t before = r.pictures.came();
        r.run_for(2s);
        return double(r.pictures.came() - before);
    };
    const double at_60 = in_two_seconds();
    r.pad().show_at(120);
    const double at_120 = in_two_seconds();
    r.w.set(window, dv::PictureStream{.video_rate = 30});
    const double at_30 = in_two_seconds();
    r.w.remove<dv::StreamSink>(window);
    const double unseen = in_two_seconds();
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

TEST_CASE("program touch: how long a touch takes to the program, and to the picture it drew because of it") {
    using Clock = std::chrono::steady_clock;
    constexpr int kTouches = 25;
    Rig r;
    Touched t(r, "answer 336699");
    Hands hands(t.pad);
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
            hands.touch(++number, Phase::Down, t.at({40, 50}));
            step_until(period, [&] { return t.pad.shown() > shown; });
            seen.push_back(std::chrono::duration<double, std::milli>(Clock::now() - raised).count());
            step_until(period, [&] { return t.count("answered") == number; });
            const auto answered = Clock::time_point(std::chrono::nanoseconds(std::stoll(said(t.log, "answered").back())));
            reached.push_back(std::chrono::duration<double, std::milli>(answered - raised).count());
            hands.touch(number, Phase::Up, t.at({40, 50}));
        }
        std::sort(reached.begin(), reached.end());
        std::sort(seen.begin(), seen.end());
        MESSAGE(hz << " steps a second: the program has a touch after " << reached[kTouches / 2] << " ms, at most " << reached.back() << "; the iPad has the picture after "
                   << seen[kTouches / 2] << " ms, at most " << seen.back());
        CHECK(reached[kTouches / 2] < 3000.0 / hz);
    }
}
