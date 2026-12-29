// Agents' code compiled to WebAssembly, in a world that was compiled ahead of time.
#include <doctest/doctest.h>
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <thread>

#include "davinci/bytes.hpp"
#include "davinci/ipad_code/ipad_code.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/routing.hpp"
#include "modules.hpp"
#include "worlds.hpp"

using namespace dv;

namespace {

std::string add(World& w, const std::string& name, const std::string& module, const ipad_code::Place& place = {}) {
    return ipad_code::add(w, name, module_bytes(module), place, Author{kNodeDevice, 3});
}

void steps(World& w, int n) {
    for (int i = 0; i < n; ++i) w.step();
}

// What the world reports from here on.
std::vector<std::string>& reports_of(World& w, std::vector<std::string>& reports) {
    w.on_error = [&reports](const std::string& text) { reports.push_back(text); };
    return reports;
}

World::SystemInfo info(const World& w, const std::string& name) {
    for (const World::SystemInfo& s : w.systems())
        if (s.name == name) return s;
    return {};
}

// Runs code natively as the main node runs agents' code: values in place, everything else when the turn ends.
void turn_as_on_the_main_node(World& w, void (*code)(World&)) {
    w.set_deferred(true);
    code(w);
    const std::vector<StructChange> changes = w.take_structure();
    w.set_deferred(false);
    for (const StructChange& c : changes) {
        const void* value = c.value.empty() ? nullptr : c.value.data();
        switch (c.kind) {
        case StructChange::Kind::Create: w.create_with_id(c.id, c.parent); break;
        case StructChange::Kind::Destroy: w.destroy(c.id); break;
        case StructChange::Kind::Set: c.has_value ? w.set_raw(c.id, c.type, value) : w.add_raw(c.id, c.type, value); break;
        case StructChange::Kind::Remove: w.remove_raw(c.id, c.type); break;
        case StructChange::Kind::Parent: w.set_parent(c.id, c.parent); break;
        case StructChange::Kind::Copy: w.copy_as(c.source, c.parent, c.id); break;
        case StructChange::Kind::Twin: w.copy_as(c.source, w.parent(c.source), c.id); break;
        case StructChange::Kind::ToFront: order::to_front(w, c.id); break;
        case StructChange::Kind::PlaceAbove: order::place_above(w, c.id, c.source); break;
        case StructChange::Kind::Event: w.send_raw(c.id, c.type, value, c.value.size()); break;
        case StructChange::Kind::Register: FAIL("a component the world doesn't know"); break;
        case StructChange::Kind::Ask: FAIL("a call that an iPad's code doesn't have"); break;
        }
    }
}

// The first thing that differs between two worlds: an entity, its parent or one of its values.
std::string difference(const World& a, const World& b) {
    const Store &x = a.store(), &y = b.store();
    if (x.live_entities() != y.live_entities()) return std::to_string(x.live_entities()) + " entities, and " + std::to_string(y.live_entities());
    for (size_t table = 1; table < x.tables.n; ++table)
        for (uint32_t row = 0; row < x.tables[table].rows; ++row) {
            const Id id = x.tables[table].ids[row];
            const std::string entity = "entity " + std::to_string(id.counter());
            if (!y.alive(id)) return entity + " is only in the first";
            if (x.parent(id) != y.parent(id)) return entity + " has another parent";
            for (TypeId t = 0; t < x.type_count(); ++t) {
                const std::string component = entity + "'s " + std::string(x.type(t).name.view());
                const TypeId u = y.find_type(x.type(t).name.view());
                const void *mine = x.get(id, t), *theirs = u == kNoType ? nullptr : y.get(id, u);
                if (!mine != !theirs) return component + " is only in one";
                if (mine && !same_value(x.type(t), mine, theirs)) return component + " differs";
            }
        }
    return {};
}

// How long it kept the processor, so a test means the same on a machine that is busy with others.
double seconds_of(const std::function<void()>& run) {
    const std::clock_t start = std::clock();
    run();
    return double(std::clock() - start) / CLOCKS_PER_SEC;
}

// The most memory that this program has held at once, in MB.
double most_memory() {
    rusage used{};
    getrusage(RUSAGE_SELF, &used);
#ifdef __APPLE__
    return double(used.ru_maxrss) / (1 << 20);
#else
    return double(used.ru_maxrss) / (1 << 10);
#endif
}

// How a component that compiled code described differs from the same one described natively, beyond the layout.
std::string difference(const TypeInfo& a, const TypeInfo& b) {
    const std::string name(a.name.view());
    if (a.layout_hash != b.layout_hash) return name + "'s layout";
    if (a.storage != b.storage) return name + "'s storage";
    if (a.flags != b.flags) return name + "'s flags";
    for (size_t i = 0; i < a.fields.n; ++i)
        if (a.fields[i].delivery != b.fields[i].delivery) return name + "'s delivery";
    if (a.defaults.n != b.defaults.n || (a.defaults.n && !same_value(a, a.defaults.data, b.defaults.data))) return name + "'s defaults";
    return {};
}

} // namespace

TEST_CASE("this falls and bounces: 300 entities land on the same numbers as natively after 600 steps") {
    auto native = worlds::with_falling(300), ipad = worlds::with_falling(300);
    native->agent_system("fall", fall);
    REQUIRE(add(*ipad, "fall", "fall") == "");
    CHECK(info(*ipad, "fall").author == Author{kNodeDevice, 3});
    for (int step = 1; step <= 600; ++step) {
        native->step();
        ipad->step();
        if (step % 100 == 0) REQUIRE(difference(*native, *ipad) == "");
    }
    int landed = 0;
    ipad->query<const Placement, const falling::Falls>().each([&](Id, const Placement& p, const falling::Falls& f) { landed += p.pos.y <= 0 && f.speed == 0; });
    CHECK(landed > 0);
}

TEST_CASE("bulk operations over whole columns give the same numbers as natively") {
    auto native = worlds::with_bodies(3000), ipad = worlds::with_bodies(3000);
    native->agent_system("bodies", move_bodies);
    REQUIRE(add(*ipad, "bodies", "bodies") == "");
    steps(*native, 120);
    steps(*ipad, 120);
    CHECK(difference(*native, *ipad) == "");
}

// The order in which pairs push decides how the numbers round, so this also holds the order.
TEST_CASE("bodies that push each other apart end on the same numbers on every machine") {
    auto w = worlds::with_bodies(1000);
    REQUIRE(add(*w, "bodies", "bodies") == "");
    steps(*w, 300);
    uint32_t sum = 0;
    w->query<const bodies::Body>().each([&](Id, const bodies::Body& b) { sum = crc32c(&b, sizeof(b), sum); });
    CHECK(sum == 1927577174);
}

TEST_CASE("every call does what it does on the main node") {
    auto native = worlds::with_fighters(60), ipad = worlds::with_fighters(60);
    native->agent_system("calls", [](World& w) { turn_as_on_the_main_node(w, every_call); });
    native->on<fight::Hit>("hurt", [](World& w, Id id, const fight::Hit& hit) {
        if (w.has<fight::Health>(id)) w.write<fight::Health>(id)->points -= hit.force;
    });
    REQUIRE(add(*ipad, "calls", "calls") == "");
    REQUIRE(add(*ipad, "hurt", "calls") == "");
    for (int step = 1; step <= 120; ++step) {
        native->step();
        ipad->step();
        REQUIRE(difference(*native, *ipad) == "");
    }
    const fight::Seen seen = *ipad->get<fight::Seen>(root(*ipad));
    CHECK(seen.step == 119);
    CHECK(seen.shields > 0);
    CHECK(seen.unmarked > 0);
    CHECK(seen.marked > 0);
    CHECK(seen.children > 50);
    CHECK(seen.picked == 20);
    CHECK(seen.in_boxes != 0);
}

TEST_CASE("add starts from the code's own defaults and leaves a value that is there, and a copy goes beside an entity made in the same turn") {
    auto native = worlds::with_root(), ipad = worlds::with_root();
    // What the compiler tells of an agent's own struct has no defaults, so its board has none.
    TypeDesc health = describe<fight::Health>();
    health.defaults.clear();
    native->component(health);
    ipad->component(health);
    native->agent_system("beginnings", [](World& w) { turn_as_on_the_main_node(w, beginnings); });
    REQUIRE(add(*ipad, "beginnings", "calls") == "");
    native->step();
    ipad->step();
    CHECK(difference(*native, *ipad) == "");
    std::vector<double> points;
    for (const Id made : ipad->kids(root(*ipad))) points.push_back(ipad->get<fight::Health>(made)->points);
    std::ranges::sort(points);
    CHECK(points == std::vector<double>{3, 10, 10});
}

TEST_CASE("a component that a turn removes and then sets or adds is there after it with its new value") {
    auto native = worlds::with_root(), ipad = worlds::with_root();
    for (World* w : {native.get(), ipad.get()})
        for (int i = 0; i < 4; ++i) w->set(w->create(root(*w)), fight::Health{3, 1});
    native->agent_system("again", [](World& w) { turn_as_on_the_main_node(w, again); });
    REQUIRE(add(*ipad, "again", "calls") == "");
    native->step();
    ipad->step();
    CHECK(difference(*native, *ipad) == "");
    std::vector<double> points;
    ipad->query<const fight::Health>().each([&](Id, const fight::Health& h) { points.push_back(h.points); });
    std::ranges::sort(points);
    CHECK(points == std::vector<double>{5, 5, 10, 10});
}

TEST_CASE("a system that takes queries and Commands does what it does on the main node") {
    auto native = worlds::with_fighters(60), ipad = worlds::with_fighters(60);
    native->agent_system("by queries", by_queries);
    REQUIRE(add(*ipad, "by queries", "calls") == "");
    for (int step = 0; step < 60; ++step) {
        native->step();
        ipad->step();
        REQUIRE(difference(*native, *ipad) == "");
    }
}

TEST_CASE("step_seconds is what the world measured") {
    auto w = worlds::with_fighters(1);
    REQUIRE(add(*w, "clock", "calls") == "");
    double measured = 0;
    for (int i = 0; i < 20; ++i) {
        w->step();
        measured += w->step_seconds();
    }
    CHECK(measured > 0);
    CHECK(w->get<Placement>(root(*w))->pos.x == measured);
}

TEST_CASE("code goes by the rate at which the iPad shows its steps") {
    auto w = worlds::with_falling(1);
    w->follow_registry(true);
    for (int i = 0; i < 200; ++i) {
        w->shown_at(i / 120.0);
        w->step();
    }
    REQUIRE(add(*w, "fall", "fall") == "");
    w->step();
    w->query<const falling::Falls>().each([&](Id, const falling::Falls& f) { CHECK(f.speed == doctest::Approx(-980 / 120.0)); });
}

TEST_CASE("whoever adds code hears why it ended") {
    auto w = worlds::with_falling(1);
    std::string why;
    REQUIRE(ipad_code::add(*w, "crash", module_bytes("broken"), {}, Author{kNodeDevice, 3}, [&](const std::string& said) { why = said; }) == "");
    CHECK(why == "");
    w->step();
    CHECK(why.find("unreachable") != std::string::npos);
}

TEST_CASE("an agent's code on an iPad is none of DaVinci's own") {
    auto w = worlds::with_fighters(1);
    w->system("one", [](World&) {});
    REQUIRE(add(*w, "seldom", "calls", {.after = "one"}) == "");
    REQUIRE(add(*w, "held up", "calls", {.before = "one"}) == "");
    REQUIRE(add(*w, "clock", "calls") == "");
    REQUIRE(add(*w, "hurt", "calls") == "");
    std::vector<std::string> own;
    for (const World::LibraryInfo& s : w->library()) own.push_back(s.name);
    CHECK(std::ranges::count(own, "one") == 1);
    for (const std::string agents : {"seldom", "held up", "clock", "hurt"}) CHECK_MESSAGE(std::ranges::count(own, agents) == 0, agents);
}

TEST_CASE("tapping this toggles that") {
    Id board;
    auto w = worlds::with_root(board);
    const Id button = w->create(board), lamp = w->create(board), plain = w->create(board);
    REQUIRE(add(*w, "toggle", "toggle") == "");
    CHECK(w->has_observer("toggle"));
    // The code defines these two itself, so the world has them once it is loaded.
    const TypeId t_lamp = w->store().find_type("Lamp"), t_switches = w->store().find_type("Switches");
    REQUIRE(t_lamp != kNoType);
    REQUIRE(t_switches != kNoType);
    const auto on = [&] { return *static_cast<const bool*>(w->store().get(lamp, t_lamp)); };
    w->set_raw(lamp, t_lamp, nullptr);
    w->set_raw(button, t_switches, &lamp);
    const auto tap = [&](Id id, double x = 0) {
        w->send(id, input::Tap{w->step_number(), board, {x, 0}});
        w->step();
    };
    CHECK(!on());
    tap(button);
    CHECK(on());
    tap(plain);
    CHECK(on());
    tap(button);
    CHECK(!on());
    w->destroy(lamp);
    tap(button);

    std::vector<std::string> reports;
    reports_of(*w, reports);
    tap(button, -1);
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].find("toggle was switched off: ") == 0);
    tap(button, -1);
    CHECK(reports.size() == 1);
}

TEST_CASE("only a value that is really different counts as changed") {
    auto w = worlds::with_falling(300);
    w->step();
    REQUIRE(add(*w, "fall", "fall") == "");
    const TypeId placement = w->type<Placement>();
    size_t changed = 0;
    w->system_after("fall", "count", [&](World& world) { changed = size_t(std::ranges::count(world.step_changes(), placement, &Change::type)); });
    w->step();
    CHECK(changed == 300);
    steps(*w, 3000);
    CHECK(changed == 0);
    Id any;
    w->query<const falling::Falls>().each([&](Id id, const falling::Falls&) { any = id; });
    w->write<Placement>(any)->pos.y = 5;
    steps(*w, 3);
    CHECK(changed == 1);
}

TEST_CASE("code that crashes or runs for 0.1 s ends only its own turn") {
    const std::pair<std::string, std::string> broken[] = {
        {"endless", "it ran for longer than 0.1 s"},
        {"endless calls", "it ran for longer than 0.1 s"},
        {"crash", "unreachable"},
        {"far off", "out of bounds memory access"},
        {"nothing there", "write: the entity has no falling::Falls"},
        {"hoards", ""},
        {"wild index", "outside"},
        {"dangling scatter", "outside"},
        {"dangling gather", "outside"},
        {"no stride", "stride"},
        {"late component", "top level"},
        {"crowd", "point_pairs needs more than 2097152 pairs: too many lie in one place"},
        {"crowded cell", "point_pairs needs more than 16777216 tests: too many lie in one place"},
        {"crowded grid", "Grid needs more than 16777216 tests: too many lie in one place"},
        {"boxes everywhere", "Grid needs more than 2097152 cells: its boxes are too large for them"},
    };
    for (const auto& [name, why] : broken) SUBCASE(name.c_str()) {
        const double memory = most_memory();
        auto w = worlds::with_falling(300);
        std::vector<std::string> reports;
        reports_of(*w, reports);
        int others = 0;
        REQUIRE(add(*w, name, "broken") == "");
        w->system("another", [&](World&) { ++others; });
        const size_t entities = w->store().live_entities();
        const double x = w->get<Placement>(root(*w))->pos.x;
        const double took = seconds_of([&] { w->step(); });
        MESSAGE(name << " held its step for " << took * 1000 << " ms");
        CHECK(took < 0.5);
        CHECK(most_memory() - memory < 600);
        REQUIRE(reports.size() == 1);
        CHECK(reports[0].find(name + " was switched off: ") == 0);
        CHECK(reports[0].find(why) != std::string::npos);
        CHECK(info(*w, name).crashed);
        // As on the main node: what it wrote stays, what waited for the turn's end is dropped.
        CHECK(w->get<Placement>(root(*w))->pos.x == x + 1);
        CHECK(w->store().live_entities() == entities);
        steps(*w, 5);
        CHECK(others == 6);
        CHECK(w->get<Placement>(root(*w))->pos.x == x + 1);
        CHECK(reports.size() == 1);
    }
}

TEST_CASE("code isn't switched off for one body that is far from the others") {
    auto w = worlds::with_root();
    std::vector<std::string> reports;
    reports_of(*w, reports);
    REQUIRE(add(*w, "far body", "far_body") == "");
    w->step();
    // Each of 100 by 100 touches the next one along and the one above, and lies only in its own box.
    CHECK(reports == std::vector<std::string>{"far body: 19800 near, 10001 inside"});
}

TEST_CASE("code that is switched off gives its memory back") {
    const double memory = most_memory();
    std::vector<std::unique_ptr<World>> worlds;
    for (int i = 0; i < 8; ++i) {
        auto& w = worlds.emplace_back(worlds::with_falling(3));
        REQUIRE(add(*w, "hoards", "broken") == "");
        w->step();
        REQUIRE(info(*w, "hoards").crashed);
    }
    CHECK(most_memory() - memory < 1000);
}

TEST_CASE("code can't change a board before its first turn, nor when it is refused") {
    Id board;
    auto w = worlds::with_root(board);
    const size_t entities = w->store().live_entities(), components = w->store().type_count();
    CHECK(add(*w, "early", "early").find("top level") != std::string::npos);
    CHECK(add(*w, "none by this name", "toggle").find("none by this name") != std::string::npos);
    CHECK(!w->has_system("early"));
    CHECK(w->get<Placement>(board)->pos.x == 0);
    CHECK(w->store().live_entities() == entities);
    CHECK(w->store().type_count() == components);
}

TEST_CASE("a component that code brings is the one the main node knows") {
    auto native = worlds::with_fighters(1);
    native->type<falling::Falls>();
    native->type<bodies::Body>();
    native->type<fight::Hit>();
    native->type<input::Tap>();
    int compared = 0;
    for (const auto& [name, module] : std::vector<std::pair<std::string, std::string>>{{"calls", "calls"}, {"hurt", "calls"}, {"fall", "fall"}, {"bodies", "bodies"}, {"toggle", "toggle"}}) {
        // Nothing is registered here, so every component is as the code describes it.
        const auto ipad = World::create(1, size_t(1) << 30);
        REQUIRE(add(*ipad, name, module) == "");
        for (TypeId t = 0; t < ipad->store().type_count(); ++t) {
            const TypeId known = native->store().find_type(ipad->store().type(t).name.view());
            if (known == kNoType) continue;
            CHECK(difference(ipad->store().type(t), native->store().type(known)) == "");
            ++compared;
        }
    }
    CHECK(compared >= 15);
}

TEST_CASE("an agent's own local component gets a next version, with the values it had") {
    auto w = worlds::with_root();
    w->follow_registry(true);
    REQUIRE(add(*w, "notes", "notes") == "");
    w->step();
    REQUIRE(add(*w, "more notes", "more_notes") == "");
    w->step();
    const TypeId note = w->store().find_type("Note");
    REQUIRE(note != kNoType);
    CHECK(w->store().type(note).version == 2);
    struct {
        float size;
        int32_t n;
    } value{};
    const void* kept = w->store().get(root(*w), note);
    REQUIRE(kept);
    std::memcpy(&value, kept, sizeof(value));
    CHECK(value.size == 2.5f);
    CHECK(value.n == 8);
}

TEST_CASE("code that is refused leaves the board's components as they were") {
    auto w = worlds::with_falling(1);
    w->follow_registry(true);
    REQUIRE(add(*w, "notes", "notes") == "");
    w->step();
    const TypeId note = w->store().find_type("Note");
    const size_t components = w->store().type_count();
    CHECK(add(*w, "falling notes", "falling_notes").find("component falling::Falls is laid out differently") != std::string::npos);
    CHECK(w->store().type_count() == components);
    REQUIRE(w->store().find_type("Note") == note);
    CHECK(w->store().type(note).version == 1);
    const auto* kept = static_cast<const int32_t*>(w->store().get(root(*w), note));
    REQUIRE(kept);
    CHECK(*kept == 7);
}

TEST_CASE("code isn't switched off for time that the iPad spent on something else") {
    auto w = worlds::with_root();
    REQUIRE(add(*w, "held up", "calls") == "");
    // The code waits here in the middle of its turn, as it does when another app takes the processor.
    w->on_error = [](const std::string&) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); };
    steps(*w, 2);
    CHECK(!info(*w, "held up").crashed);
    CHECK(w->get<Placement>(root(*w))->pos.x == 2);
}

TEST_CASE("code whose components are laid out differently here is refused") {
    auto w = worlds::with_falling(3);
    const std::string refused = add(*w, "other layout", "other_layout");
    CHECK(refused.find("falling::Falls") != std::string::npos);
    CHECK(refused.find("speed") != std::string::npos);
    CHECK(!w->has_system("other layout"));
    CHECK(add(*w, "wide", "wide").find("Wide") != std::string::npos);
    CHECK(!w->has_system("wide"));
    w->step();
}

TEST_CASE("an iPad's world takes no component its board doesn't have") {
    auto w = worlds::with_root();
    w->follow_registry(true);
    CHECK(add(*w, "fall", "fall").find("falling::Falls") != std::string::npos);
    CHECK(!w->has_system("fall"));
}

TEST_CASE("code that calls anything but DaVinci is refused") {
    auto w = worlds::with_root();
    const std::string refused = add(*w, "foreign", "foreign");
    CHECK(refused.find("fd_write") != std::string::npos);
    CHECK(!w->has_system("foreign"));
}

TEST_CASE("a name that is taken or isn't in the code, and bytes that are no code, are refused") {
    auto w = worlds::with_falling(3);
    REQUIRE(add(*w, "fall", "fall") == "");
    CHECK(add(*w, "fall", "fall").find("already") != std::string::npos);
    CHECK(add(*w, "rise", "fall").find("rise") != std::string::npos);
    const std::vector<std::byte> noise(100, std::byte{7});
    CHECK(ipad_code::add(*w, "noise", noise) != "");
    CHECK(ipad_code::add(*w, "nothing", {}) != "");
    CHECK(!w->has_system("noise"));
}

TEST_CASE("a system goes where it belongs, runs as often as its code says and prints") {
    auto w = worlds::with_fighters(10);
    std::vector<std::string> reports;
    reports_of(*w, reports);
    w->system("one", [](World&) {});
    w->system("two", [](World&) {});
    REQUIRE(add(*w, "once", "calls", {.before = "two"}) == "");
    REQUIRE(add(*w, "seldom", "calls", {.after = "one"}) == "");
    REQUIRE(add(*w, "clock", "calls") == "");
    std::string order;
    for (const World::SystemInfo& s : w->systems()) order += s.name + " ";
    CHECK(order.find("one seldom once two clock ") != std::string::npos);
    CHECK(info(*w, "seldom").how_often == every(0.5));
    w->step();
    CHECK(!w->has_system("once"));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0] == "once: ran in step 0");
    steps(*w, 75);
    CHECK(w->get<fight::Seen>(root(*w))->last == 60);
    CHECK(w->get<Placement>(root(*w))->pos.x > 0);
}
