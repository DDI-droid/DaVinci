// One call makes an entity with its values: the board, its steps and its save are those of a create and a set for each.
#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/device.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/save.hpp"
#include "index_cases.hpp"
#include "scratch_dir.hpp"
#include "test_components.hpp"

using namespace dv;

namespace create_test {
struct Unknown {
    int32_t n;
};
struct Shape {
    Id y;
};
} // namespace create_test
DV_FIELDS(create_test::Unknown, n)
DV_FIELDS(create_test::Shape, y)

namespace {

using create_test::Unknown;

enum class Way { SetEach, OneCall };

template <class... Ts> Id make(World& w, Way way, Id parent, Ts... values) {
    if (way == Way::OneCall) return w.create(parent, values...);
    const Id e = w.create(parent);
    (w.set(e, values), ...);
    return e;
}

// Entities with components of every kind, some under others, some given more or deleted afterwards.
void fill(World& w, Way way) {
    std::vector<Id> ids;
    for (uint32_t i = 0; i < 9000; ++i) {
        const float x = float(i);
        const Id parent = i % 4 ? ids[i / 4] : Id{};
        switch (i % 6) {
        case 0: ids.push_back(make(w, way, parent, t::Pos{x, 1}, t::Vel{2, x})); break;
        case 1: ids.push_back(make(w, way, parent, t::Vel{x, 3}, t::Pos{4, x}, t::Selected{i})); break;
        case 2: ids.push_back(make(w, way, parent, t::Selected{i}, t::Frozen{}, t::Big{{x, 5}}, t::Mass{x})); break;
        case 3: ids.push_back(make(w, way, parent, t::Hit{x})); break;
        case 4:
            ids.push_back(make(w, way, parent, t::Link{ids[0], {ids[i / 2], {}}}, t::Pos{x, 6}, t::Vel{7, x}, t::Mass{x}, t::Selected{i}, t::Frozen{},
                               t::Hit{x}, t::Big{{x, 8}}));
            break;
        default: ids.push_back(w.create(parent));
        }
        if (i % 7 == 3) w.set(ids.back(), t::Mass{0.5});
        if (i % 50 == 49) w.destroy(ids[i - 30]);
    }
}

// A table's rows or a pool's members in their order: who they are, whom they are under, their values and which of those are marked.
struct Rows {
    std::vector<TypeId> types;
    std::vector<Id> ids, parents;
    std::vector<std::vector<Id>> children;
    std::vector<std::vector<std::byte>> values;
    std::vector<std::vector<uint64_t>> marks;
    bool operator==(const Rows&) const = default;
};

template <class T> std::vector<T> copied(const T* p, size_t n) { return p ? std::vector<T>(p, p + n) : std::vector<T>(); }

std::vector<Rows> rows_of(World& w) {
    const Store& s = w.store();
    std::vector<Rows> out;
    for (size_t ti = 1; ti < s.tables.n; ++ti) {
        const Table& tb = s.tables[ti];
        if (!tb.rows) continue;
        Rows& r = out.emplace_back();
        r.types = copied(tb.types, tb.ntypes);
        r.ids = copied(tb.ids, tb.rows);
        for (Id e : r.ids) {
            r.parents.push_back(w.parent(e));
            std::vector<Id>& children = r.children.emplace_back();
            for (Handle child : w.kids(e)) children.push_back(child);
        }
        for (const Column& c : std::span<const Column>(tb.cols, tb.ntypes)) {
            r.values.push_back(copied(c.data, size_t(tb.rows) * c.elem));
            r.marks.push_back(copied(c.dirty, bit_words(tb.rows)));
        }
    }
    for (size_t i = 0; i < s.pools.n; ++i) {
        const Pool& p = s.pools[i];
        Rows& r = out.emplace_back();
        r.types = {p.type};
        r.ids = copied(p.owner, p.count);
        r.values = {copied(p.data, size_t(p.count) * p.elem)};
        r.marks = {copied(p.dirty, bit_words(p.count))};
    }
    return out;
}

// What a step made: the store, what observers heard, and what whoever saves or sends the step reads, each in its order.
struct Made {
    std::vector<Rows> rows;
    std::vector<std::tuple<std::string, TypeId, Id>> heard;
    std::vector<std::tuple<TypeId, Id, uint16_t>> changes;
    std::vector<std::tuple<Op, TypeId, Id, Id, uint16_t>> ops;
};

template <class... Ts> void listen(World& w, Made& made) {
    (w.on_add<Ts>([&](World& wd, Id e) { made.heard.push_back({"add", wd.type<Ts>(), e}); }), ...);
    (w.on_set<Ts>([&](World& wd, Id e, const Ts&) { made.heard.push_back({"set", wd.type<Ts>(), e}); }), ...);
    (w.on_remove<Ts>([&](World& wd, Id e, auto&&...) { made.heard.push_back({"remove", wd.type<Ts>(), e}); }), ...);
}

constexpr uint16_t kAgent = 7;

// One step whose system runs f.
template <class F> Made step_of(World& w, F&& f) {
    Made made;
    listen<t::Pos, t::Vel, t::Big, t::Mass, t::Link, t::Hit, t::Selected, t::Frozen>(w, made);
    w.system("make", [&](World& wd) {
        f(wd);
        made.rows = rows_of(wd);
    }, Author{0, kAgent});
    w.system(World::Phase::Publish, "look", [&](World& wd) {
        for (const Change& c : wd.step_changes()) made.changes.push_back({c.type, c.id, c.author.agent});
        for (const LoggedOp& l : wd.step_ops()) made.ops.push_back({l.op.op, l.op.type, l.op.id, l.op.other, l.author.agent});
    });
    w.step();
    return made;
}

void check_same(const Made& a, const Made& b) {
    CHECK(a.rows == b.rows);
    CHECK(a.heard == b.heard);
    CHECK(a.changes == b.changes);
    CHECK(a.ops == b.ops);
}

Id make_raw(World& w, Way way, std::span<const ComponentValue> values) {
    if (way == Way::OneCall) return w.create_raw({}, values);
    const Id e = w.create();
    for (const ComponentValue& v : values) w.set_raw(e, v.type, v.value);
    return e;
}

struct Stop {};

// The tables that had a row and have none, by how many types they have: the ones an entity only passed through.
std::vector<uint32_t> passed_through(const World& w) {
    const Store& s = w.store();
    std::vector<uint32_t> types;
    for (size_t ti = 1; ti < s.tables.n; ++ti)
        if (s.tables[ti].cap && !s.tables[ti].rows) types.push_back(s.tables[ti].ntypes);
    return types;
}

std::string file_bytes(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::map<std::string, std::string> files_in(const std::string& dir) {
    std::map<std::string, std::string> out;
    for (const auto& f : std::filesystem::directory_iterator(dir))
        if (f.is_regular_file()) out[f.path().filename().string()] = file_bytes(f.path());
    return out;
}

} // namespace

INDEX_CASE("create: a board made with values in one call is, in the store, to observers and to whoever reads the step, one made with a set for each") {
    auto made = [&](Way way) {
        auto w = make_world(0, size_t(1) << 30, ix);
        return step_of(*w, [&](World& wd) { fill(wd, way); });
    };
    const Made each = made(Way::SetEach), one = made(Way::OneCall);
    REQUIRE(each.rows.size() > 5);
    REQUIRE(each.heard.size() > 9000);
    check_same(one, each);
}

INDEX_CASE("create: so is one made inside a loop over a query, whether the loop ends or throws") {
    for (bool throws : {false, true}) {
        CAPTURE(throws);
        auto made = [&](Way way) {
            auto w = make_world(0, size_t(1) << 30, ix);
            w->set(w->create(), t::Link{});
            w->step();
            return step_of(*w, [&](World& wd) {
                try {
                    wd.query<const t::Link>().each([&](Id, const t::Link&) {
                        fill(wd, way);
                        if (throws) throw Stop{};
                    });
                } catch (const Stop&) {
                }
            });
        };
        const Made each = made(Way::SetEach), one = made(Way::OneCall);
        REQUIRE(each.heard.size() > 9000);
        check_same(one, each);
    }
}

INDEX_CASE("create: when a table that an entity only passed through gets a row, the log is the same, and the changed values are but for their order") {
    auto made = [&](Way way) {
        auto w = make_world(0, size_t(1) << 30, ix);
        return step_of(*w, [&](World& wd) {
            make(wd, way, {}, t::Pos{1, 2}, t::Vel{3, 4});
            make(wd, way, {}, t::Pos{5, 6});
        });
    };
    Made each = made(Way::SetEach), one = made(Way::OneCall);
    CHECK(one.ops == each.ops);
    for (Made* m : {&each, &one}) {
        std::sort(m->changes.begin(), m->changes.end());
        std::sort(m->heard.begin(), m->heard.end());
    }
    REQUIRE(each.changes.size() == 3);
    check_same(one, each);
}

INDEX_CASE("create: an observer hears each component of an entity made in one call once, in the order they were given") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e;
    const Made made = step_of(*w, [&](World& wd) { e = wd.create({}, t::Selected{1}, t::Vel{2, 3}, t::Frozen{}, t::Pos{4, 5}); });
    const TypeId pos = w->type<t::Pos>(), vel = w->type<t::Vel>(), sel = w->type<t::Selected>(), frozen = w->type<t::Frozen>();
    using Heard = std::tuple<std::string, TypeId, Id>;
    std::vector<Heard> set{{"set", pos, e}, {"set", vel, e}, {"set", sel, e}};
    std::sort(set.begin(), set.end());
    std::vector<Heard> heard = made.heard;
    REQUIRE(heard.size() == 7);
    CHECK(std::vector<Heard>(heard.begin(), heard.begin() + 4) == std::vector<Heard>{{"add", sel, e}, {"add", vel, e}, {"add", frozen, e}, {"add", pos, e}});
    std::sort(heard.begin() + 4, heard.end());
    CHECK(std::vector<Heard>(heard.begin() + 4, heard.end()) == set);
}

INDEX_CASE("create: an observer of removals is told what a component held, also when entities were made in one call in that step") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const Id e = w->create({}, t::Pos{1, 2}, t::Vel{3, 4});
    w->step();
    std::vector<std::pair<Id, float>> gone;
    w->on_remove<t::Pos>([&](World&, Id id, const t::Pos& p) { gone.push_back({id, p.y}); });
    w->create({}, t::Vel{5, 6}, t::Mass{7});
    w->remove<t::Pos>(e);
    const Id brief = w->create({}, t::Pos{8, 9}, t::Selected{10});
    w->destroy(brief);
    w->step();
    CHECK(gone == std::vector<std::pair<Id, float>>{{e, 2.f}, {brief, 9.f}});
}

TEST_CASE("create: with its values in one call an entity's row is written once, in the table it stays in") {
    auto written = [](World& w) {
        const Store& s = w.store();
        std::vector<uint32_t> types;
        for (size_t ti = 1; ti < s.tables.n; ++ti)
            if (s.tables[ti].cap) types.push_back(s.tables[ti].ntypes);
        return types;
    };
    auto w = World::create(0, size_t(1) << 30);
    const Id first = w->create({}, t::Pos{1, 2}, t::Vel{3, 4}, t::Mass{5}, t::Selected{6});
    CHECK(written(*w) == std::vector<uint32_t>{3});
    Id second;
    w->query<const t::Pos>().each([&](Id, const t::Pos&) { second = w->create(first, t::Mass{7}, t::Big{{8}}, t::Pos{9, 10}, t::Vel{11, 12}); });
    CHECK(written(*w) == std::vector<uint32_t>{3, 4});
    REQUIRE(w->has<t::Big>(second));
    CHECK(w->get<t::Big>(second)->m[0] == 8);
    CHECK(w->get<t::Mass>(second)->kg == 7);
    CHECK(w->parent(second) == first);
}

INDEX_CASE("create: values read from the store keep what they were, also when their own arrays grow") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const Id first = w->create({}, t::Pos{1, 2}, t::Big{{3, 4}}, t::Selected{5});
    std::vector<Id> ids;
    for (int i = 0; i < 5000; ++i) {
        REQUIRE(w->has<t::Selected>(first));
        ids.push_back(w->create({}, *w->get<t::Pos>(first), *w->get<t::Big>(first), *w->get<t::Selected>(first)));
    }
    size_t same = 0;
    for (Id e : ids) same += w->get<t::Pos>(e)->y == 2 && w->get<t::Big>(e)->m[1] == 4 && w->get<t::Selected>(e)->by == 5;
    CHECK(same == ids.size());
}

INDEX_CASE("create: a component given without a value is zero, also in the row a deleted entity left") {
    auto w = make_world(0, size_t(1) << 30, ix);
    w->create({}, t::Hit{1});
    const t::Vel speed{5, 6};
    const ComponentValue values[] = {{w->type<t::Pos>(), nullptr}, {w->type<t::Vel>(), &speed}, {w->type<t::Selected>(), nullptr}};
    const std::function<Id()> ways[] = {
        [&] { return w->create_raw({}, values); },
        [&] { return w->store().create({}, values); },
        [&] {
            Id e;
            w->query<const t::Hit>().each([&](Id, const t::Hit&) { e = w->create_raw({}, values); });
            return e;
        },
    };
    for (const auto& create : ways) {
        w->create({}, t::Pos{1, 2}, t::Vel{3, 4});
        w->destroy(w->create({}, t::Pos{1, 2}, t::Vel{3, 4}));
        const Id e = create();
        REQUIRE(w->has<t::Pos>(e));
        CHECK(w->get<t::Pos>(e)->x == 0);
        CHECK(w->get<t::Pos>(e)->y == 0);
        REQUIRE(w->has<t::Vel>(e));
        CHECK(w->get<t::Vel>(e)->y == 6);
        REQUIRE(w->has<t::Selected>(e));
        CHECK(w->get<t::Selected>(e)->by == 0);
    }
}

INDEX_CASE("create: a component given twice is added once and has its last value, as after two sets") {
    auto made = [&](Way way, bool in_loop) {
        auto w = make_world(0, size_t(1) << 30, ix);
        w->set(w->create(), t::Link{});
        w->step();
        return step_of(*w, [&](World& wd) {
            const t::Pos first{1, 2}, last{3, 4};
            const t::Selected by{5}, by_last{6};
            const t::Frozen frozen{};
            const TypeId pos = wd.type<t::Pos>(), selected = wd.type<t::Selected>(), tag = wd.type<t::Frozen>();
            const ComponentValue values[] = {{pos, &first}, {tag, &frozen}, {selected, &by}, {pos, &last}, {tag, &frozen}, {selected, &by_last}};
            if (in_loop) wd.query<const t::Link>().each([&](Id, const t::Link&) { make_raw(wd, way, values); });
            else make_raw(wd, way, values);
        });
    };
    for (bool in_loop : {false, true}) {
        CAPTURE(in_loop);
        const Made each = made(Way::SetEach, in_loop), one = made(Way::OneCall, in_loop);
        CHECK(std::count_if(one.ops.begin(), one.ops.end(), [](const auto& op) { return std::get<0>(op) == Op::Add; }) == 3);
        check_same(one, each);
    }
}

INDEX_CASE("create: a value of a type this world doesn't know is reported as a set of it is, and the entity has the others") {
    auto made = [&](Way way, bool in_loop) {
        auto w = make_world(0, size_t(1) << 30, ix);
        w->set(w->create(), t::Pos{1, 2});
        w->type<t::Selected>();
        w->follow_registry(true);
        w->store().wire_mapped = true;
        std::vector<std::string> errors;
        w->on_error = [&](const std::string& m) { errors.push_back(m); };
        Id e;
        auto run = [&] { e = make(*w, way, {}, t::Selected{3}, Unknown{4}, t::Pos{5, 6}); };
        if (in_loop) w->query<const t::Pos>().each([&](Id, const t::Pos&) { run(); });
        else run();
        CHECK(unbound(w->type<Unknown>()));
        return std::tuple(errors, rows_of(*w), e);
    };
    for (bool in_loop : {false, true}) {
        CAPTURE(in_loop);
        const auto [errors, rows, e] = made(Way::OneCall, in_loop);
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].find("unbound type") != std::string::npos);
        CHECK(std::tuple(errors, rows, e) == made(Way::SetEach, in_loop));
    }
}

INDEX_CASE("create: a component whose layout can't be installed when the loop ends is reported and left out, and the next entity has its own value") {
    TypeDesc number, id;
    number.name = id.name = "create_test::Shape";
    number.size = id.size = 8;
    number.align = id.align = 8;
    number.fields = {{"y", 0, 8, 1, Scalar::F64}};
    id.fields = {{"y", 0, 8, 1, Scalar::Id}};
    auto made = [&](Way way) {
        auto w = make_world(0, size_t(1) << 30, ix);
        w->create({}, t::Hit{1});
        const TypeId pos = w->type<t::Pos>(), vel = w->type<t::Vel>();
        const double y = 3;
        w->set_raw(w->create(), w->component(number), &y);
        std::vector<std::string> errors;
        w->on_error = [&](const std::string& m) { errors.push_back(m); };
        TypeId dead = kNoType;
        Id first, second;
        w->query<const t::Hit>().each([&](Id, const t::Hit&) {
            const t::Pos at{1, 2}, next{5, 6};
            const t::Vel speed{3, 4};
            dead = w->component(id);
            const ComponentValue three[] = {{pos, &at}, {dead, &y}, {vel, &speed}}, one[] = {{pos, &next}};
            first = make_raw(*w, way, three);
            second = make_raw(*w, way, one);
        });
        REQUIRE(dead != kNoType);
        CHECK_FALSE(w->store().has(first, dead));
        REQUIRE(w->has<t::Pos>(first));
        CHECK(w->get<t::Pos>(first)->y == 2);
        REQUIRE(w->has<t::Vel>(first));
        CHECK(w->get<t::Vel>(first)->y == 4);
        REQUIRE(w->has<t::Pos>(second));
        CHECK(w->get<t::Pos>(second)->y == 6);
        CHECK_FALSE(w->has<t::Vel>(second));
        return std::tuple(errors, rows_of(*w));
    };
    const auto [errors, rows] = made(Way::OneCall);
    REQUIRE(errors.size() == 2);
    CHECK(errors[0].find("cannot be converted") != std::string::npos);
    CHECK(errors[1].find("could not be installed") != std::string::npos);
    CHECK(std::tuple(errors, rows) == made(Way::SetEach));
}

TEST_CASE("create: a board made with values in one call is saved in the same bytes, and opens as it was") {
    ScratchDir each_dir, one_dir;
    std::vector<Rows> rows;
    auto save_board = [&](Way way, const std::string& dir) {
        auto w = test_world(0, size_t(1) << 30);
        register_framework(*w);
        save::Saver saver(*w, dir, 1);
        w->system("make", [&](World& wd) { fill(wd, way); }, Author{0, kAgent});
        for (int i = 0; i < 3; ++i) w->step();
        saver.flush();
        rows = rows_of(*w);
    };
    save_board(Way::SetEach, each_dir.path);
    save_board(Way::OneCall, one_dir.path);
    const auto each = files_in(each_dir.path), one = files_in(one_dir.path);
    REQUIRE(!each.empty());
    CHECK(one == each);
    for (const auto& [name, bytes] : each) {
        const std::string other = one.count(name) ? one.at(name) : std::string();
        const auto from = std::mismatch(bytes.begin(), bytes.end(), other.begin(), other.end()).first - bytes.begin();
        CHECK_MESSAGE((other == bytes), (name + " differs from byte " + std::to_string(from)));
    }

    save::Loaded opened = save::load(one_dir.path);
    REQUIRE(opened.world);
    std::map<Id, size_t> components, saved;
    for (const Rows& r : rows)
        for (Id e : r.ids) components[e] += r.types.size();
    for (const Rows& r : rows_of(*opened.world))
        for (Id e : r.ids) saved[e] += r.types.size();
    CHECK(saved == components);
}

TEST_CASE("create: an entity made with its values takes one entry of the log, however many components it has") {
    auto w = World::create(0, size_t(1) << 30);
    w->create();
    CHECK(w->store().log.n == 1);
    w->create({}, t::Pos{1, 2});
    CHECK(w->store().log.n == 2);
    for (int i = 0; i < 3; ++i) w->create({}, t::Selected{1}, t::Vel{2, 3}, t::Frozen{}, t::Pos{4, 5}, t::Mass{6}, t::Hit{7});
    CHECK(w->store().log.n == 5);
}

INDEX_CASE("create: a C++ type that a newer layout unbinds is reported and left out, also of a list met before") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    const TypeId was = w->component<create_test::Shape>(Storage::Table);
    const auto create = [&] { return w->create({}, t::Pos{1, 2}, create_test::Shape{Id(3)}); };
    for (int i = 0; i < 2; ++i) CHECK(w->store().has(create(), was));
    TypeDesc newer;
    newer.name = "create_test::Shape";
    newer.size = 16;
    newer.align = 8;
    newer.fields = {{"y", 0, 8, 1, Scalar::Id}, {"z", 8, 8, 1, Scalar::F64}};
    REQUIRE(w->component(newer) != was);
    w->component<create_test::Shape>(Storage::Table);
    errors.clear();
    const Id after = create();
    CHECK_FALSE(w->store().has(after, was));
    CHECK(w->has<t::Pos>(after));
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].find("unbound type") != std::string::npos);
}

INDEX_CASE("create: a layout that dies after entities were made with it is reported and left out of the next") {
    TypeDesc number;
    number.name = "create_test::Shape";
    number.size = 8;
    number.align = 8;
    number.fields = {{"y", 0, 8, 1, Scalar::F64}};
    auto w = make_world(0, size_t(1) << 30, ix);
    const TypeId pos = w->type<t::Pos>(), was = w->component(number), now = w->type<create_test::Shape>();
    const t::Pos at{1, 2};
    const create_test::Shape shape{Id(3)};
    const ComponentValue values[] = {{pos, &at}, {now, &shape}};
    const std::function<Id()> ways[] = {[&] { return w->create_raw({}, values); }, [&] { return w->create({}, at, shape); }};
    for (int i = 0; i < 2; ++i)
        for (const auto& create : ways) CHECK(w->store().has(create(), now));
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    const double y = 3;
    w->set_raw(w->create(), was, &y);
    REQUIRE(!w->convert_values(was, now));
    for (const auto& create : ways) {
        errors.clear();
        const Id after = create();
        CHECK_FALSE(w->store().has(after, now));
        REQUIRE(w->has<t::Pos>(after));
        CHECK(w->get<t::Pos>(after)->y == 2);
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].find("unbound type") != std::string::npos);
    }
}

TEST_CASE("create: DaVinci's own strokes, texts, pictures, devices and machines are each made in one call") {
    const std::vector<ink::Sample> line{{0, 0}, {20, 0}, {40, 0}, {60, 0}};
    const std::string pixel = "P6 1 1 255\nrgb", shape = R"({"asset":{"version":"2.0"}})";
    MachineArrived ipad;
    ipad.kind = MachineKind::IPad;
    ipad.key[0] = 1;
    const std::pair<std::string, std::function<bool(World&, Id)>> makers[] = {
        {"a stroke", [&](World& w, Id board) { return bool(ink::create(w, line, {}, {}, {}, board)); }},
        {"a stroke being drawn", [](World& w, Id board) { return bool(ink::begin(w, {}, {}, {}, board)); }},
        {"a stroke cut in two", [&](World& w, Id board) { return ink::cut(w, ink::create(w, line, {}, {}, {}, board), {30, -50}, {30, 50}, 1) && w.kids(board).size() == 2; }},
        {"a text", [](World& w, Id board) { return bool(text::create(w, "Hi", {}, {}, {}, board)); }},
        {"a picture", [&](World& w, Id board) { return bool(image::create(w, pixel.data(), pixel.size(), {}, board)); }},
        {"a model", [&](World& w, Id board) { return bool(model::create(w, shape.data(), shape.size(), {}, board)); }},
        {"a video", [&](World& w, Id board) { return bool(video::create(w, pixel.data(), pixel.size(), {}, board)); }},
        {"a gamepad", [](World& w, Id board) { return bool(input::create_device(w, board, "pad", 1, 1, hid::gamepad({.buttons = 4}))); }},
        {"a screen with a gamepad",
         [](World& w, Id board) {
             const std::vector<uint8_t> descriptor = hid::gamepad({.buttons = 4});
             device::Part screen, pad;
             screen.screen = Screen{};
             screen.view = w.create(board, ViewState{});
             pad.hid = device::HidDescriptor{"pad", 1, 1, descriptor, 0};
             const device::Part parts[] = {screen, pad};
             return device::register_device(w, parts).parts.size() == 2;
         }},
        {"a machine", [&](World& w, Id) { return bool(machines::pair(w, ipad)); }},
    };
    for (const auto& maker : makers) {
        CAPTURE(maker.first);
        auto w = World::create(kNodeDevice, size_t(1) << 30);
        REQUIRE(w->create_with_id(kMainMachine));
        board::Library library(*w);
        const Id board = library.open();
        const Store& s = w->store();
        const size_t entries = s.log.n, entities = s.live_entities();
        REQUIRE(maker.second(*w, board));
        CHECK(s.live_entities() > entities);
        CHECK(s.log.n - entries == s.live_entities() - entities);
    }
}

TEST_CASE("create: a board's root is made in one call, in the table of its components; only its place in the world moves it on") {
    auto w = World::create(kNodeDevice, size_t(1) << 30);
    board::Library library(*w);
    const Id board = library.open();
    CHECK(w->has<Root>(board));
    CHECK(w->has<input::Inkable>(board));
    CHECK(w->has<Placement>(board));
    REQUIRE(w->has<StepRate>(board));
    CHECK(w->get<StepRate>(board)->hz == StepRate{}.hz);
    CHECK(passed_through(*w) == std::vector<uint32_t>{1});
}

TEST_CASE("create: opening a board writes each entity's row once, in the table it stays in, from a snapshot and from the steps after it") {
    ScratchDir dir;
    auto w = World::create(0, size_t(1) << 30);
    register_framework(*w);
    std::vector<Id> made;
    const auto add = [&] {
        const float x = float(made.size());
        made.push_back(w->create({}, t::Pos{x, 2}, t::Vel{3, x}, t::Mass{x}, t::Selected{6}));
        made.push_back(w->create(made.back(), t::Big{{x}}, t::Pos{x, 9}, t::Frozen{}, t::Vel{x, 1}));
        w->step();
    };
    add();
    {
        save::Saver saver(*w, dir.path, 1);
        add();
    }
    save::Loaded opened = save::load(dir.path);
    REQUIRE(opened.world);
    CHECK(passed_through(*opened.world) == std::vector<uint32_t>{});
    CHECK(opened.world->store().live_entities() == made.size());
    for (Id e : made) {
        CAPTURE(e.v);
        REQUIRE(opened.world->has<t::Pos>(e));
        CHECK(opened.world->get<t::Pos>(e)->y == w->get<t::Pos>(e)->y);
        REQUIRE(opened.world->has<t::Vel>(e));
        CHECK(opened.world->get<t::Vel>(e)->x == w->get<t::Vel>(e)->x);
        CHECK(opened.world->has<t::Selected>(e) == w->has<t::Selected>(e));
        CHECK(opened.world->has<t::Frozen>(e) == w->has<t::Frozen>(e));
        CHECK(opened.world->parent(e) == w->parent(e));
    }
}
