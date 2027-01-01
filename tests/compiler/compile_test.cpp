#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "davinci/world.hpp"
#include "scratch_dir.hpp"
#include "two_processes.hpp"

using namespace test;
using dv::describe;
using dv::kTypeTag;
using dv::layout_hash;
using dv::TypeDesc;

namespace {

const TypeDesc* record(const Code& c, const std::string& name) {
    for (const Record& r : c.records)
        if (r.desc.name == name) return &r.desc;
    return nullptr;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool skip_missing_cross_target() {
    const char* given = std::getenv("DV_TEST_TARGETS");
    const std::string root = given ? given : std::string(DV_CLANG_RESOURCE_DIR) + "/../targets";
#if defined(__aarch64__)
    const std::string target = root + "/x64";
#else
    const std::string target = root + "/arm64";
#endif
    const bool missing = !std::filesystem::exists(target + "/c++/bits/c++config.h") || !std::filesystem::exists(target + "/lib/libstdc++.so.6") ||
                         !std::filesystem::exists(target + "/lib/libgcc_s.so.1") || !std::filesystem::exists(target + "/sysroot/usr/include/features.h") ||
                         !std::filesystem::exists(target + "/sysroot/lib64/libc.so.6");
    if (missing && !std::getenv("DV_REQUIRE_CROSS")) std::fprintf(stderr, "Skipping other-processor test: target files missing at %s\n", target.c_str());
    return missing && !std::getenv("DV_REQUIRE_CROSS");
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

TEST_CASE("compile: an exports manifest supplies code process names") {
    const ScratchDir dir;
    const std::string manifest = dir.path + "/exports";
    std::ofstream(manifest) << "DV_EXPORTS_V2\nbuild " << std::string(40, 'a') << "\nmanifest_function\n";
    Settings s = settings();
    s.exports.push_back(manifest);
    std::string error;
    auto compiler = Compiler::open(s, &error);
    REQUIRE_MESSAGE(compiler, error);
    const Compiled c = compiler->compile("extern \"C\" long manifest_function();\n"
                                         "extern \"C\" long manifest_caller() { return manifest_function(); }\n");
    CHECK_MESSAGE(c.ok, c.diagnostics);
}

TEST_CASE("compile: the requested other processor is in the library" * doctest::skip(skip_missing_cross_target())) {
    Settings s = settings();
    if (const char* targets = std::getenv("DV_TEST_TARGETS")) s.target_root = targets;
#if defined(__aarch64__)
    s.processor = TargetProcessor::X64;
    constexpr unsigned expected = 62;
    constexpr const char* arch = "x64";
#else
    s.processor = TargetProcessor::Arm64;
    constexpr unsigned expected = 183;
    constexpr const char* arch = "arm64";
#endif
    const std::string root = (s.target_root.empty() ? s.resource_dir + "/../targets" : s.target_root) + "/" + arch;
    s.exports = {root + "/lib/libstdc++.so.6", root + "/lib/libgcc_s.so.1", root + "/sysroot/lib64/libc.so.6"};
    const auto begin = std::chrono::steady_clock::now();
    auto compiler = open_compiler(s);
    const Compiled c = compiler->compile("#include <features.h>\n#include <string>\n#include \"davinci/base.hpp\"\n"
                                                "static_assert(__GLIBC__ == 2 && __GLIBC_MINOR__ == 28, \"wrong target C headers\");\n"
                                                "static_assert(char(-1) < 0, \"plain char must be signed\");\n"
                                                "static_assert(sizeof(dv::Id) == 8 && alignof(dv::Id) == 8);\n"
                                                "static_assert(sizeof(dv::Hash128) == 16 && alignof(dv::Hash128) == 8);\n"
                                                "static_assert(sizeof(dv::Vec3) == 12 && alignof(dv::Vec3) == 4);\n"
                                                PROBE_TEXT(PROBE_TYPES) "\n"
                                                "extern \"C\" long dv_value(const char* s) { return std::string(s).size(); }\n");
    const auto first = std::chrono::steady_clock::now();
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    REQUIRE(compiler->started(true).empty());
    const Compiled second = compiler->compile("extern \"C\" long dv_second() { return 42; }\n");
    const auto end = std::chrono::steady_clock::now();
    REQUIRE_MESSAGE(second.ok, second.diagnostics);
    std::printf("RESULT other_first_ms=%.1f other_second_ms=%.1f\n", std::chrono::duration<double, std::milli>(first - begin).count(),
                std::chrono::duration<double, std::milli>(end - first).count());
    REQUIRE(c.code.library.size() > 19);
    CHECK(std::to_integer<unsigned>(c.code.library[18]) == expected);
    CHECK(std::to_integer<unsigned>(c.code.library[19]) == 0);
    const TypeDesc* got = record(c.code, "Probe");
    REQUIRE(got);
    const TypeDesc want = describe<host_probe::Probe>();
    CHECK(got->size == want.size);
    CHECK(got->align == want.align);
    REQUIRE(got->fields.size() == want.fields.size());
    for (size_t i = 0; i < want.fields.size(); ++i) {
        CAPTURE(want.fields[i].name);
        CHECK(got->fields[i].offset == want.fields[i].offset);
        CHECK(got->fields[i].size == want.fields[i].size);
        CHECK(got->fields[i].count == want.fields[i].count);
    }
}

TEST_CASE("compile: another ARM machine gets baseline atomics") {
#if defined(__aarch64__)
    Settings s = settings();
    s.processor = TargetProcessor::Arm64;
    s.exports.clear();
    const Compiled c = open_compiler(s)->compile("#if defined(__ARM_FEATURE_ATOMICS) || defined(__ARM_FEATURE_CRC32) || defined(__ARM_FEATURE_CRYPTO)\n#error non-baseline ARM feature\n#endif\n"
        "extern \"C\" int atomic_add(int* p) { return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST); }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    if (const char* file = std::getenv("DV_REMOTE_ARM_SO")) {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(c.code.library.data()), std::streamsize(c.code.library.size()));
        REQUIRE(out.good());
    }
#endif
}

TEST_CASE("compile: another x64 machine gets baseline instructions") {
#if defined(__x86_64__)
    Settings s = settings();
    s.processor = TargetProcessor::X64;
    s.exports.clear();
    const Compiled c = open_compiler(s)->compile("#if defined(__AVX__) || defined(__SSE4_2__) || defined(__BMI__)\n#error non-baseline x64 feature\n#endif\n"
        "extern \"C\" int atomic_add(int* p) { return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST); }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
#endif
}

TEST_CASE("compile: processor identity is saved and a wrong library is refused") {
    TwoProcesses both;
    const Compiled c = both.compiler->compile("extern \"C\" long processor_probe() { return 42; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
#if defined(__aarch64__)
    constexpr uint8_t own = 2, other = 1;
#else
    constexpr uint8_t own = 1, other = 2;
#endif
    CHECK(c.code.processor == own);
    Code decoded;
    REQUIRE(decode(encode(c.code), decoded));
    CHECK(decoded.processor == own);
    decoded.processor = other;
    const auto started = both.code->start(decoded);
    CHECK_FALSE(started.ok);
    CHECK(started.what.find("processor") != std::string::npos);
    Code wrong_elf = c.code;
    wrong_elf.library[18] = std::byte(other == 1 ? 62 : 183);
    const auto rejected = both.code->start(wrong_elf);
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.what.find("processor") != std::string::npos);
    Code foreign = wrong_elf;
    foreign.processor = other;
    const auto wrong_machine = both.code->start(foreign);
    CHECK_FALSE(wrong_machine.ok);
    CHECK(wrong_machine.what.find("processor") != std::string::npos);
    auto fresh = open_compiler();
    CHECK(fresh->know({&foreign, 1}).find("processor") != std::string::npos);
    CHECK(fresh->know({&wrong_elf, 1}).find("processor") != std::string::npos);
    CHECK(fresh->know({&decoded, 1}).find("processor") != std::string::npos);
    CHECK(fresh->next_number() == 1);
    const Compiled later = fresh->compile("extern \"C\" long later() { return processor_probe(); }\n");
    CHECK_FALSE(later.ok);
}

TEST_CASE("compile: plain char has signed values in agent components") {
    TwoProcesses both;
    const Compiled c = both.compiler->compile("#include \"davinci/base.hpp\"\n"
        "struct SignedCharComponent { char value; };\n"
        "static_assert(char(-1) < 0, \"plain char must be signed\");\n"
        "extern \"C\" long dv_char_value() { SignedCharComponent c{-1}; return c.value; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    REQUIRE_MESSAGE(both.code->start(c.code).ok, "could not load char test");
    CHECK(both.code->call("dv_char_value") == -1);
}

TEST_CASE("compile: a snippet is compiled at -O2 and runs natively in the other process") {
    TwoProcesses both;
    REQUIRE(both.add("#ifndef __OPTIMIZE__\n#error not optimized\n#endif\n"
                     "extern \"C\" long dv_sum() { volatile int n = 100; long s = 0; for (int i = 1; i <= n; ++i) s += i; return s; }\n") == "");
    CHECK(both.code->call("dv_sum") == 5050);
}

// Fused into one rounding, as Clang does by itself on Arm, the product keeps a part that is lost here.
TEST_CASE("compile: a snippet's sums come out the same on every machine, as the core's do") {
    TwoProcesses both;
    REQUIRE(both.add("extern \"C\" long dv_rest() { volatile float a = 1 + 0x1p-12f, b = 1 + 0x1p-11f; float x = a, y = b; return long((x * x - y) * 0x1p24f); }\n") == "");
    CHECK(both.code->call("dv_rest") == 0);
}

TEST_CASE("compile: the side that compiles never runs a snippet, and the side that runs it has no LLVM") {
    TwoProcesses both;
    const ScratchDir dir;
    const std::string initializer = dir.path + "/initializer", statement = dir.path + "/statement";
    const Compiled c = both.compiler->compile("#include <cstdio>\n#include <unistd.h>\n"
                                              "int leave(const char* path) { return std::fclose(std::fopen(path, \"w\")); }\n"
                                              "int first = leave(\"" + initializer + "\");\n"
                                              "leave(\"" + statement + "\");\n"
                                              "long ran_in = getpid();\nextern \"C\" long dv_ran_in() { return ran_in; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK_FALSE(std::filesystem::exists(initializer));
    CHECK_FALSE(std::filesystem::exists(statement));
    REQUIRE(both.code->start(c.code).what == "");
    CHECK(std::filesystem::exists(initializer));
    CHECK(std::filesystem::exists(statement));
    CHECK(both.code->call("dv_ran_in") == both.code->pid());

    const std::vector<std::string> files = both.code->files();
    REQUIRE(files.size() > 1);
    for (const std::string& file : files) CHECK_MESSAGE(read_file(file).find("_ZN4llvm") == std::string::npos, file);
}

TEST_CASE("compile: a snippet's top-level statements run after its initializers, in order") {
    TwoProcesses both;
    REQUIRE(both.add("extern \"C\" int dv_seen = 0;\nextern \"C\" long dv_order() { return dv_seen; }\n") == "");
    REQUIRE(both.add("dv_seen = dv_seen * 10 + 1;\n"
                     "int mid = (dv_seen = dv_seen * 10 + 2, 0);\n"
                     "for (int i = 0; i < 3; ++i) { dv_seen += 0; }\n"
                     "if (dv_seen > 0) dv_seen = dv_seen * 10 + 3;\n") == "");
    CHECK(both.code->call("dv_order") == 213);
    // A statement's error keeps its own line.
    CHECK(both.add("int fine = 1;\n\nno_such_function();\n").find(":3:") != std::string::npos);
}

TEST_CASE("compile: #include lines are compiled at global scope") {
    TwoProcesses both;
    REQUIRE(both.add("#include <vector>\nextern \"C\" long dv_vector_size() { std::vector<int> v{1, 2, 3}; return long(v.size()); }\n") == "");
    CHECK(both.code->call("dv_vector_size") == 3);
}

TEST_CASE("compile: a later definition hides the earlier one; code compiled before keeps its own") {
    TwoProcesses both;
    REQUIRE(both.add("struct Velocity { float x, y; };\nint twice(int x) { return 2 * x; }\n"
                     "extern \"C\" long dv_before() { return long(sizeof(Velocity)) * 100 + twice(1); }\n") == "");
    REQUIRE(both.add("struct Velocity { float x, y, z; int hits; };\nint twice(int x) { return 20 * x; }\n") == "");
    REQUIRE(both.add("extern \"C\" long dv_after() { Velocity v{}; return long(sizeof(v)) * 100 + twice(1); }\n") == "");
    CHECK(both.code->call("dv_before") == 802);
    CHECK(both.code->call("dv_after") == 1620);

    const TypeDesc* v1 = record(both.kept[0], "Velocity");
    const TypeDesc* v2 = record(both.kept[1], "Velocity");
    REQUIRE(v1);
    REQUIRE(v2);
    CHECK(v1->fields.size() == 2);
    CHECK(v2->fields.size() == 4);
    CHECK(layout_hash(*v1) != layout_hash(*v2));
}

TEST_CASE("compile: a component's layout is read from the compiler and matches the host's reflection exactly") {
    const Compiled c = open_compiler()->compile("#include \"davinci/base.hpp\"\n" PROBE_TEXT(PROBE_TYPES) "\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const TypeDesc* got = record(c.code, "Probe");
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
    CHECK(record(c.code, "ProbeInner"));
}

TEST_CASE("compile: a member that keeps its data in a base class is reported as bytes, as a union is") {
    const Compiled c = open_compiler()->compile(
        "#include <optional>\n#include \"davinci/base.hpp\"\nstruct Timer { float left; };\nstruct Cooldown : Timer {};\n"
        "struct Gun { int ammo; Cooldown cooldown; std::optional<dv::Id> target; };\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const TypeDesc* gun = record(c.code, "Gun");
    REQUIRE(gun);
    const auto has_bytes = [&](const std::string& name, uint32_t offset, uint32_t size) {
        return std::any_of(gun->fields.begin(), gun->fields.end(), [&](const dv::FieldDesc& f) {
            return f.name == name && f.offset == offset && f.size == size && f.count == 1 && f.kind == dv::Scalar::Bytes;
        });
    };
    CHECK(has_bytes("cooldown", 4, 4));
    CHECK(has_bytes("target", 8, 16));
}

TEST_CASE("compile: only plain data can be a component; an empty struct is a tag; names keep their own namespaces") {
    const Compiled c = open_compiler()->compile(
        "#include <string>\nstruct Named { std::string s; };\nstruct Selected {};\nnamespace phys { struct Spin { float rate; }; }\n"
        "struct Base { virtual ~Base() = default; };\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK_FALSE(record(c.code, "Named"));
    CHECK_FALSE(record(c.code, "Base"));
    const TypeDesc* tag = record(c.code, "Selected");
    REQUIRE(tag);
    CHECK(tag->size == 0);
    CHECK((tag->flags & kTypeTag));
    const TypeDesc* spin = record(c.code, "phys::Spin");
    REQUIRE(spin);
    CHECK(spin->source == "struct Spin { float rate; }");
    // The C++ name keeps the session's namespaces, as the compiler spells the type in a template's signature.
    for (const Record& r : c.code.records) {
        CHECK(r.cxx_name.starts_with("__dv::s"));
        CHECK(r.cxx_name.ends_with("::" + r.desc.name));
    }
}

TEST_CASE("compile: #include lines go at the top of a snippet, never moved out of code or an #if around them") {
    TwoProcesses both;
    CHECK(both.add("int before_include = 1;\n#include <cmath>\n").find(":2: #include lines go at the top") != std::string::npos);
    CHECK(both.add("#if 1\n#include <cmath>\n#endif\n").find(":2: #include lines go at the top") != std::string::npos);
    REQUIRE(both.add("// a comment first\n\n#include <cmath>\nextern \"C\" long dv_leading() { return long(std::sqrt(16.0)); }\n") == "");
    CHECK(both.code->call("dv_leading") == 4);
}
