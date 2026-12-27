#include <doctest/doctest.h>

#include <algorithm>

#include "agent/engine.hpp"
#include "davinci/world.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

// The session lives as long as the process, as in the code process, which is killed rather than torn down.
Engine& engine() {
    static Engine* e = [] {
        std::string error;
        auto made = load_engine(DV_CLANG_ENGINE, default_engine_options(), &error);
        if (!made) FAIL(error);
        return made.release();
    }();
    return *e;
}

// A session of its own, for a test whose failing snippet damages the session it compiles in.
Engine& fresh_engine() {
    std::string error;
    auto made = load_engine(DV_CLANG_ENGINE, default_engine_options(), &error);
    if (!made) FAIL(error);
    return *made.release();
}

template <class F> F* function(const char* name, Engine& e = engine()) { return reinterpret_cast<F*>(e.symbol(name)); }

const TypeDesc* record(const Compiled& c, const std::string& name) {
    for (const Record& r : c.records)
        if (r.desc.name == name) return &r.desc;
    return nullptr;
}

} // namespace

// The same definitions compiled by the host compiler, described through DV_FIELDS, and given to Clang-REPL as text.
#define PROBE_TYPES                                    \
    enum class ProbeKind : uint16_t { Small, Large };  \
    struct ProbeInner {                                \
        int8_t a;                                      \
        double b;                                      \
    };                                                 \
    struct Probe {                                     \
        float f;                                       \
        double d3[3];                                  \
        bool live;                                     \
        uint16_t tag;                                  \
        int64_t big;                                   \
        char name[5];                                  \
        unsigned char raw;                             \
        dv::Id who;                                    \
        dv::Hash128 shape;                             \
        dv::Vec3 at;                                   \
        dv::Vec2d uv;                                  \
        ProbeInner inner;                              \
        ProbeKind kind;                                \
        ProbeInner pair[2];                            \
    };
#define PROBE_TEXT_(...) #__VA_ARGS__
#define PROBE_TEXT(x) PROBE_TEXT_(x)

namespace host_probe {
PROBE_TYPES
} // namespace host_probe
DV_FIELDS(host_probe::ProbeInner, a, b)
DV_FIELDS(host_probe::Probe, f, d3, live, tag, big, name, raw, who, shape, at, uv, inner, kind, pair)

TEST_CASE("engine: a snippet compiles at -O2 and its functions run natively") {
    Compiled c = engine().compile("#ifndef __OPTIMIZE__\n#error not optimized\n#endif\nextern \"C\" int dv_sum(int n) { int s = 0; for (int i = 1; i <= n; ++i) s += i; return s; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    auto* sum = function<int(int)>("dv_sum");
    REQUIRE(sum);
    CHECK(sum(100) == 5050);
}

TEST_CASE("engine: a snippet's top-level statements run, after its initializers, in order") {
    REQUIRE(engine().compile("extern \"C\" int dv_order_seen = 0;\n").ok);
    Compiled c = engine().compile(
        "dv_order_seen = dv_order_seen * 10 + 1;\n"
        "int dv_order_mid = (dv_order_seen = dv_order_seen * 10 + 2, 0);\n"
        "for (int i = 0; i < 3; ++i) { dv_order_seen += 0; }\n"
        "if (dv_order_seen > 0) dv_order_seen = dv_order_seen * 10 + 3;\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK(*static_cast<int*>(engine().symbol("dv_order_seen")) == 213);
    // A statement's error keeps its own line.
    Compiled bad = fresh_engine().compile("int fine = 1;\n\nno_such_function();\n");
    CHECK_FALSE(bad.ok);
    CHECK(bad.diagnostics.find(":3:") != std::string::npos);
}

TEST_CASE("engine: #include lines are compiled at global scope") {
    Compiled c = engine().compile("#include <vector>\nextern \"C\" int dv_vector_size() { std::vector<int> v{1, 2, 3}; return int(v.size()); }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK(function<int()>("dv_vector_size")() == 3);
}

TEST_CASE("engine: a later definition hides the earlier one; code compiled before keeps its own") {
    Compiled one = engine().compile("struct Velocity { float x, y; };\nextern \"C\" int dv_size_before() { return sizeof(Velocity); }\n");
    REQUIRE_MESSAGE(one.ok, one.diagnostics);
    Compiled two = engine().compile("struct Velocity { float x, y, z; int hits; };\n");
    REQUIRE_MESSAGE(two.ok, two.diagnostics);
    Compiled three = engine().compile("extern \"C\" int dv_size_after() { Velocity v{}; return sizeof(v); }\n");
    REQUIRE_MESSAGE(three.ok, three.diagnostics);
    CHECK(function<int()>("dv_size_before")() == 8);
    CHECK(function<int()>("dv_size_after")() == 16);

    const TypeDesc* v1 = record(one, "Velocity");
    const TypeDesc* v2 = record(two, "Velocity");
    REQUIRE(v1);
    REQUIRE(v2);
    CHECK(v1->fields.size() == 2);
    CHECK(v2->fields.size() == 4);
    CHECK(layout_hash(*v1) != layout_hash(*v2));
}

TEST_CASE("engine: a component's layout is read from the compiler and matches the host's reflection exactly") {
    Compiled c = engine().compile("#include \"davinci/base.hpp\"\n" PROBE_TEXT(PROBE_TYPES) "\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const TypeDesc* got = record(c, "Probe");
    REQUIRE(got);
    TypeDesc want = describe<host_probe::Probe>();
    CHECK(got->size == want.size);
    CHECK(got->align == want.align);
    REQUIRE(got->fields.size() == want.fields.size());
    for (size_t i = 0; i < want.fields.size(); ++i) {
        CAPTURE(want.fields[i].name);
        CHECK(got->fields[i].name == want.fields[i].name);
        CHECK(got->fields[i].offset == want.fields[i].offset);
        CHECK(got->fields[i].size == want.fields[i].size);
        CHECK(got->fields[i].count == want.fields[i].count);
        CHECK(got->fields[i].kind == want.fields[i].kind);
    }
    want.name = got->name;
    CHECK(layout_hash(*got) == layout_hash(want));
    CHECK(record(c, "ProbeInner"));
}

TEST_CASE("engine: a member that keeps its data in a base class is reported as bytes, as a union is") {
    Compiled c = engine().compile(
        "#include <optional>\n#include \"davinci/base.hpp\"\nstruct Timer { float left; };\nstruct Cooldown : Timer {};\n"
        "struct Gun { int ammo; Cooldown cooldown; std::optional<dv::Id> target; };\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const TypeDesc* gun = record(c, "Gun");
    REQUIRE(gun);
    const auto has_bytes = [&](const std::string& name, uint32_t offset, uint32_t size) {
        return std::any_of(gun->fields.begin(), gun->fields.end(), [&](const dv::FieldDesc& f) {
            return f.name == name && f.offset == offset && f.size == size && f.count == 1 && f.kind == dv::Scalar::Bytes;
        });
    };
    CHECK(has_bytes("cooldown", 4, 4));
    CHECK(has_bytes("target", 8, 16));
}

TEST_CASE("engine: only plain data can be a component; an empty struct is a tag; names keep their own namespaces") {
    Compiled c = engine().compile(
        "#include <string>\nstruct Named { std::string s; };\nstruct Selected {};\nnamespace phys { struct Spin { float rate; }; }\n"
        "struct Base { virtual ~Base() = default; };\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK_FALSE(record(c, "Named"));
    CHECK_FALSE(record(c, "Base"));
    const TypeDesc* tag = record(c, "Selected");
    REQUIRE(tag);
    CHECK(tag->size == 0);
    CHECK((tag->flags & kTypeTag));
    const TypeDesc* spin = record(c, "phys::Spin");
    REQUIRE(spin);
    CHECK(spin->source == "struct Spin { float rate; }");
    // The C++ name keeps the session's namespaces, as the compiler spells the type in a template's signature.
    for (const Record& r : c.records) {
        CHECK(r.cxx_name.starts_with("__dv::s"));
        CHECK(r.cxx_name.ends_with("::" + r.desc.name));
    }
}

TEST_CASE("engine: Clang's errors carry the snippet's own lines and names, and say the session is damaged") {
    Engine& e = fresh_engine();
    Compiled bad = e.compile("struct Shape { float r; };\n\nint area = Shape{}.radius;\n");
    CHECK_FALSE(bad.ok);
    CHECK(bad.damaged);
    CHECK(bad.diagnostics.find(":3:") != std::string::npos);
    CHECK(bad.diagnostics.find("radius") != std::string::npos);
    CHECK(bad.diagnostics.find("__dv") == std::string::npos);
}

TEST_CASE("engine: Clang 18 loses earlier snippets' names after any failure, which is why a failure damages the session") {
    Engine& e = fresh_engine();
    REQUIRE(e.compile("int seen_before = 5;\n").ok);
    CHECK(e.compile("int broken = no_such_name;\n").damaged);
    // The failed input reopened the namespaces seen_before lives in; Clang 18 no longer finds it there.
    CHECK_FALSE(e.compile("int uses_it = seen_before;\n").ok);
}

TEST_CASE("engine: a failed link is reported and damages the session") {
    Engine& e = fresh_engine();
    uint32_t before = e.snippets();
    Compiled bad = e.compile("int never_defined();\nextern \"C\" int dv_uses_missing() { return never_defined(); }\n");
    CHECK_FALSE(bad.ok);
    CHECK(bad.damaged);
    CHECK(bad.diagnostics.find("never_defined") != std::string::npos);
    CHECK(e.snippets() == before);
}

TEST_CASE("engine: Clang 18 keeps a failed snippet's headers, which is why a failure damages the session") {
    Engine& e = fresh_engine();
    Compiled failed = e.compile("#include <regex>\nint broken = ;\n");
    CHECK_FALSE(failed.ok);
    CHECK(failed.damaged);
    // What <regex> declared is still here; no reload of the session would have it.
    Compiled leaning = e.compile("extern \"C\" int dv_regex_kept() { std::regex r(\"a+\"); return std::regex_match(\"aaa\", r) ? 1 : 0; }\n");
    REQUIRE_MESSAGE(leaning.ok, leaning.diagnostics);
}

TEST_CASE("engine: #include lines go at the top of a snippet, never moved out of code or an #if around them") {
    Compiled late = engine().compile("int before_include = 1;\n#include <cmath>\n");
    CHECK_FALSE(late.ok);
    CHECK_FALSE(late.damaged);
    CHECK(late.diagnostics.find(":2: #include lines go at the top") != std::string::npos);
    Compiled guarded = engine().compile("#if 1\n#include <cmath>\n#endif\n");
    CHECK_FALSE(guarded.ok);
    CHECK_FALSE(guarded.damaged);
    CHECK(guarded.diagnostics.find(":2: #include lines go at the top") != std::string::npos);
    Compiled leading = engine().compile("// a comment first\n\n#include <cmath>\nextern \"C\" int dv_after_leading() { return int(std::sqrt(16.0)); }\n");
    REQUIRE_MESSAGE(leading.ok, leading.diagnostics);
    CHECK(function<int()>("dv_after_leading")() == 4);
}
