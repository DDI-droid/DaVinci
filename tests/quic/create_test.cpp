// An entity made in one call with its values goes to the other machines as one made with a set for each does.
#include <doctest/doctest.h>

#include <map>
#include <vector>

#include "davinci/sync.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

// The bytes that follow the id in each entity the records make.
std::map<Id, std::vector<std::byte>> made_in(const std::vector<std::vector<std::byte>>& records) {
    std::map<Id, std::vector<std::byte>> out;
    for (const std::vector<std::byte>& record : records)
        dv::sync::each_frame(record, [&](dv::sync::Msg kind, dv::Reader& r) {
            if (kind != dv::sync::Msg::Create) return;
            const Id id = r.id();
            const size_t n = r.left();
            const std::byte* rest = r.raw(n);
            CHECK(out.emplace(id, std::vector<std::byte>(rest, rest + n)).second);
        });
    return out;
}

} // namespace

TEST_CASE("create: an entity a machine makes with its values in one call is sent once, in the bytes of one made with a set for each") {
    Two t;
    World& w = t.xw();
    std::vector<std::vector<std::byte>> records;
    t.main.network->handle(TrafficKind::State, [&](Arrival&& a) { records.push_back(std::move(a.bytes)); });
    const Id each = w.create(t.xe);
    w.set(each, Note{5});
    w.set(each, dv::StepRate{60});
    w.set(each, dv::Placement{});
    const Id one = w.create(t.xe, Note{5}, dv::StepRate{60}, dv::Placement{});
    REQUIRE(t.forest.until([&] {
        const auto made = made_in(records);
        return made.count(each) && made.count(one);
    }));
    const auto made = made_in(records);
    CHECK(made.at(each).size() > sizeof(Note) + sizeof(dv::StepRate));
    CHECK(made.at(one) == made.at(each));
}

TEST_CASE("create: an entity made with its values in one call arrives whole, from a machine and from the main node") {
    Two t;
    const Id from_x = t.xw().create(t.xe, Note{5}, dv::StepRate{60});
    const Id from_main = t.w().create(t.xe, Note{6}, dv::StepRate{30});
    REQUIRE(t.forest.until([&] { return t.w().alive(from_x) && t.xw().alive(from_main); }));
    CHECK(note_of(t.w(), from_x) == 5);
    REQUIRE(t.w().has<dv::StepRate>(from_x));
    CHECK(t.w().get<dv::StepRate>(from_x)->hz == 60);
    CHECK(t.w().parent(from_x) == t.xe);
    CHECK(note_of(t.xw(), from_main) == 6);
    REQUIRE(t.xw().has<dv::StepRate>(from_main));
    CHECK(t.xw().get<dv::StepRate>(from_main)->hz == 30);
}

} // namespace quic_test
