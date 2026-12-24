// Sync's parts that need no network: value packing, value steps, id sets, the bucket index and element hashes.
#include <doctest/doctest.h>

#include <cstring>
#include <random>
#include <set>

#include "davinci/session.hpp"
#include "davinci/sync.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::sync;

namespace units {
// A fixed array whose used part is counted.
struct Path {
    uint32_t count = 0;
    float pts[256] = {};
};
} // namespace units

DV_FIELDS(units::Path, count, pts)

TEST_CASE("values: runs of zeros are left out and come back exactly") {
    std::mt19937 rng(7);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<std::byte> v(rng() % 300);
        for (size_t i = 0; i < v.size(); ++i) v[i] = (rng() % 4 == 0) ? std::byte(rng() % 256) : std::byte{0};
        Writer w;
        pack_value(w, v.data(), v.size(), 8);
        Reader r(w.buf());
        std::vector<std::byte> out;
        REQUIRE(unpack_value(r, v.size(), out));
        CHECK(out == v);
    }
    std::vector<std::byte> sparse(4096, std::byte{0});
    sparse[3] = std::byte{9};
    Writer w;
    pack_value(w, sparse.data(), sparse.size(), 8);
    CHECK(w.size() < 16);
    Reader r(w.buf());
    std::vector<std::byte> out;
    CHECK(!unpack_value(r, 4000, out));
}

TEST_CASE("values: a fixed array goes by its used part") {
    auto w = test_world(0, size_t(1) << 30);
    const TypeId t = w->type<units::Path>();
    units::Path path;
    path.count = 3;
    for (int i = 0; i < 6; ++i) path.pts[i] = float(i + 1);
    FrameWriter f;
    const size_t n = write_set_frame(f, Id(0, 7), w->store().to_wire(t), &path, sizeof(path), 8);
    CHECK(n < 64);
    REQUIRE(f.w.size() > kHeaderBytes);
    Reader r(f.w.buf().data() + kHeaderBytes, f.w.size() - kHeaderBytes);
    CHECK(r.id() == Id(0, 7));
    r.u32();
    std::vector<std::byte> back;
    REQUIRE(unpack_value(r, sizeof(path), back));
    units::Path got;
    std::memcpy(&got, back.data(), sizeof(got));
    CHECK(got.count == 3);
    CHECK(got.pts[5] == 6);
    CHECK(got.pts[6] == 0);
}

TEST_CASE("values: a live value applies unless older than the one held; a step's value never overwrites a newer live one") {
    ValueSteps steps;
    const Id e(1, 1);
    CHECK(steps.state(e, 3, 1));
    CHECK(steps.live(e, 3, 5));
    CHECK(!steps.state(e, 3, 3));
    CHECK(!steps.live(e, 3, 4));
    CHECK(steps.state(e, 3, 6));
    CHECK(steps.state(e, 4, 1));
    steps.forget(e);
    CHECK(steps.state(e, 3, 1));
}

TEST_CASE("id sets: an id far ahead inside the id window costs one page, and under churn a set agrees with a plain one and gives its pages back") {
    IdSet s;
    Id far(3, uint64_t(1) << 35);
    s.set(far, true);
    CHECK(s.pages() == 1);
    CHECK(s.has(far));
    CHECK(!s.has(Id(3, 1)));
    std::set<uint64_t> plain;
    std::mt19937_64 rng(7);
    auto any_id = [&] { return Id(uint16_t(rng() % 4), rng() % 6000 + (rng() % 3 ? 0 : uint64_t(1) << 30)); };
    for (int i = 0; i < 200000; ++i) {
        Id id = any_id();
        bool on = rng() % 3 != 0;
        s.set(id, on);
        if (on) plain.insert(id.v);
        else plain.erase(id.v);
        Id probe = any_id();
        REQUIRE(s.has(probe) == (plain.count(probe.v) == 1));
    }
    for (uint64_t v : plain) CHECK(s.has(Id(v)));
    for (uint64_t v : plain) s.set(Id(v), false);
    s.set(far, false);
    CHECK(s.pages() == 0);
}

TEST_CASE("bucket index: a bucket read lists each live id once, however often it was added") {
    auto w = test_world(0, size_t(1) << 30);
    BucketIndex index;
    Id a = w->create(), b = w->create();
    for (int i = 0; i < 1000; ++i) index.add(a);
    index.add(b);
    w->destroy(b);
    std::vector<Id> seen;
    for (uint32_t bucket : std::set<uint32_t>{bucket_of(a), bucket_of(b)}) index.each(bucket, *w, [&](Id id) { seen.push_back(id); });
    CHECK(seen == std::vector<Id>{a});
}

TEST_CASE("hashes: an element holding an older layout hashes as its newest, so copies agree across a reshape") {
    TypeDesc v1;
    v1.name = "units::Shape";
    v1.size = 4;
    v1.align = 4;
    v1.fields = {{"a", 0, 4, 1, Scalar::F32}};
    TypeDesc v2 = v1;
    v2.size = 8;
    v2.fields.push_back({"b", 4, 4, 1, Scalar::F32});
    auto older = test_world(0, size_t(1) << 30), newer = test_world(0, size_t(1) << 30);
    TypeId t1 = kNoType, t2 = kNoType;
    for (World* w : {older.get(), newer.get()}) {
        t1 = w->component(v1);
        t2 = w->component(v2);
    }
    REQUIRE(t1 != kNoType);
    REQUIRE(t2 != kNoType);
    Id e(5, 1);
    older->store().create_with_id(e);
    newer->store().create_with_id(e);
    float a = 3, ab[2] = {3, 0};
    older->store().add(e, t1, &a);
    newer->store().add(e, t2, ab);
    Writer s1, s2;
    CHECK(hash_element(*older, e, s1) == hash_element(*newer, e, s2));
}
