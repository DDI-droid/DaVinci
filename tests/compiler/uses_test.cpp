// What a snippet uses of earlier ones is known, so that a component's new fields reach just that, and what nothing uses costs nothing.
#include <doctest/doctest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <utility>

#include "two_processes.hpp"

using namespace test;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kMany = 1000;
// What a compiler that takes in nothing of them may need for so many.
constexpr double kManyMb = 60, kManySeconds = 5;

double resident_mb() {
    long pages = 0, resident = 0;
    std::ifstream("/proc/self/statm") >> pages >> resident;
    return double(resident) * double(sysconf(_SC_PAGESIZE)) / 1e6;
}

std::string returns(const std::string& name, const std::string& value) { return "extern \"C\" long " + name + "() { return " + value + "; }\n"; }

std::vector<uint32_t> ids_of(const std::vector<Code>& codes) {
    std::vector<uint32_t> ids;
    for (const Code& c : codes) ids.push_back(c.id);
    return ids;
}

// The snippets this one uses, each once, in order.
std::vector<uint32_t> used_by(const Code& code) {
    std::vector<uint32_t> ids;
    for (const Use& u : code.uses) ids.push_back(u.id);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

// A function of a snippet, as its library names it.
std::string mangled(uint32_t number, const std::string& function) {
    const auto part = [](const std::string& name) { return std::to_string(name.size()) + name; };
    const std::string snippet = part("s" + std::to_string(number));
    return "_ZN4__dv" + snippet + snippet + part(function) + "Ev";
}

// Code compiled again takes the place of what it was.
void keep(TwoProcesses& both, const std::vector<Code>& codes) {
    for (const Code& c : codes) {
        const auto had = std::find_if(both.kept.begin(), both.kept.end(), [&](const Code& k) { return k.id == c.id; });
        if (had == both.kept.end()) both.kept.push_back(c);
        else *had = c;
    }
}

// The component as the board has it: as the code compiled last defines it.
std::vector<Component> on_board(const TwoProcesses& both, const std::string& name) {
    Component found{name, 0};
    uint32_t number = 0;
    for (const Code& c : both.kept)
        for (const Record& r : c.records)
            if (r.desc.name == name && c.number > std::exchange(number, std::max(number, c.number))) found.layout = dv::layout_hash(r.desc);
    return {found};
}

// Calls a C function, which has the number of its snippet's compile in its name if that was compiled again.
int64_t call(TwoProcesses& both, const std::string& name) {
    for (const Code& c : both.kept)
        for (const std::string& defined : c.names)
            if (defined == name || defined == name + "." + std::to_string(c.number)) return both.code->call(defined);
    throw std::runtime_error("no snippet defines " + name);
}

// Changes a component, then compiles again what of the snippets kept so far uses it. All of it runs in a fresh process.
Compiled change(TwoProcesses& both, const std::string& source, const std::string& component, std::vector<uint32_t>* again) {
    Compiled c = both.compiler->compile(source, on_board(both, component));
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const Again users = both.compiler->again(ids_of(both.kept));
    for (const Unfit& u : users.unfit) FAIL(u.diagnostics);
    *again = ids_of(users.codes);
    REQUIRE(both.compiler->started(true) == "");
    keep(both, c.first);
    keep(both, {c.code});
    keep(both, users.codes);
    both.restart_code();
    return c;
}

} // namespace

TEST_CASE("uses: a snippet knows which earlier ones it uses, however it names them, and no others") {
    TwoProcesses both;
    const auto add = [&](const std::string& source) {
        REQUIRE(both.add(source) == "");
        return both.kept.back().id;
    };
    const uint32_t speed = add("struct Speed { float x = 1; };\nint count() { return 1; }\n");
    const uint32_t hidden = add("namespace { struct Hidden { int n = 3; }; }\n");
    add("#include <string>\n#define SIDES 4\nusing namespace std::string_literals;\n");
    const uint32_t shapes = add("namespace shapes { struct Disc { float r = 2; }; }\nusing namespace shapes;\n");
    const uint32_t degrees = add("constexpr long operator\"\"_tens(unsigned long long n) { return long(n) * 10; }\n");
    const uint32_t larger = add("template <class T> T larger(T a, T b) { return a < b ? b : a; }\n");
    const uint32_t team = add("enum Team { kRed = 5, kBlue };\n");
    const uint32_t c_name = add(returns("dv_c_name", "8"));
    struct User {
        std::string value;
        long is;
        std::vector<uint32_t> uses;
    };
    const std::vector<User> users = {
        {"long(sizeof(Speed)) + count()", 5, {speed}},
        {"Hidden{}.n", 3, {hidden}},
        {"SIDES", 4, {}},
        {"long(\"four\"s.size())", 4, {}},
        {"long(Disc{}.r) + long(shapes::Disc{}.r)", 4, {shapes}},
        {"9_tens", 90, {degrees}},
        {"larger(1, 2)", 2, {larger}},
        {"kBlue", 6, {team}},
        {"dv_c_name()", 8, {c_name}},
        {"larger(count(), 7)", 7, {speed, larger}},
        {"[] { struct Speed { double x = 6; }; const int count = 1; return long(Speed{}.x) * count; }()", 6, {}},
    };
    int n = 0;
    for (const User& u : users) {
        CAPTURE(u.value);
        const std::string name = "dv_user_" + std::to_string(n++);
        const std::string problem = both.add(returns(name, u.value));
        CHECK(problem == "");
        if (!problem.empty()) continue;
        CHECK(both.code->call(name) == u.is);
        CHECK(used_by(both.kept.back()) == u.uses);
    }
}

TEST_CASE("uses: a snippet starts where only what it uses was started") {
    TwoProcesses both;
    const std::string sorted = "    std::vector<std::string> all{\"b\", \"a\", \"c\"};\n    std::sort(all.begin(), all.end());\n    return long(all.size());\n}\n";
    const std::string headers = "#include <algorithm>\n#include <string>\n#include <vector>\n";
    REQUIRE(both.add(headers + "extern \"C\" long dv_unused() {\n" + sorted) == "");
    REQUIRE(both.add("long four() { return 4; }\n") == "");
    REQUIRE(both.add(headers + "extern \"C\" long dv_user() { return four() * 10 + [] {\n" + sorted + "(); }\n") == "");
    both.kept.erase(both.kept.begin());
    both.restart_code();
    CHECK(both.code->call("dv_user") == 43);
}

TEST_CASE("uses: 1,000 snippets that nothing uses cost the compiler neither memory nor time, and their names are still there") {
    TwoProcesses both;
    REQUIRE(both.add("#include \"davinci/framework.hpp\"\n#include <string>\n#include <vector>\nstruct Made0 { float x = 0; };\n"
                     "long made0() {\n    std::vector<std::string> all{\"a\"};\n    return long(all.size());\n}\n") == "");
    std::vector<Code> many;
    for (uint32_t i = 1; i <= kMany; ++i) {
        Code c = both.kept[0];
        const std::string made = "Made" + std::to_string(i), function = "made" + std::to_string(i);
        c.id = c.number = i;
        c.source.replace(c.source.find("Made0"), 5, made);
        c.source.replace(c.source.find("made0"), 5, function);
        c.declares = {made, function};
        c.records.clear();
        put_to_rest(c);
        c.names = {mangled(i, function)};
        many.push_back(std::move(c));
    }
    both.kept.clear();
    both.compiler = open_compiler();
    REQUIRE(both.compiler->know({many.data(), 1}) == "");
    const double before = resident_mb();
    const auto from = Clock::now();
    REQUIRE(both.compiler->know(std::span(many).subspan(1)) == "");
    const double took = std::chrono::duration<double>(Clock::now() - from).count(), grew = resident_mb() - before;
    std::printf("RESULT %d snippets nothing uses: taken in in %.2f s and %.1f MB\n", kMany, took, grew);
    CHECK(took < kManySeconds);
    CHECK(grew < kManyMb);
    // Of a struct only its definition is needed, of a function its library too, so that is compiled again.
    const Compiled type = both.compiler->compile(returns("dv_type", "long(sizeof(Made500))"));
    REQUIRE_MESSAGE(type.ok, type.diagnostics);
    CHECK(type.first.empty());
    REQUIRE(both.code->start(type.code).what == "");
    CHECK(both.code->call("dv_type") == 4);
    REQUIRE(both.compiler->started(true) == "");
    const Compiled function = both.compiler->compile(returns("dv_function", "made501() * 5"));
    REQUIRE_MESSAGE(function.ok, function.diagnostics);
    REQUIRE(ids_of(function.first) == std::vector<uint32_t>{501});
    for (const Code* c : {&function.first[0], &function.code}) REQUIRE(both.code->start(*c).what == "");
    CHECK(both.code->call("dv_function") == 5);
}

TEST_CASE("change: a component's new fields reach all code that uses it, also through other code, and nothing else is compiled again") {
    TwoProcesses both;
    REQUIRE(both.add("struct Speed { float x = 1; };\nlong bytes(const Speed&) { return long(sizeof(Speed)); }\n") == "");
    REQUIRE(both.add(returns("dv_direct", "long(sizeof(Speed))")) == "");
    REQUIRE(both.add(returns("dv_through", "bytes({})")) == "");
    REQUIRE(both.add(returns("dv_other", "7")) == "");
    const std::vector<uint32_t> had = ids_of(both.kept);
    std::vector<uint32_t> again;
    const Compiled c = change(both, "struct Speed { float x = 1; float more[3] = {}; };\n" + returns("dv_new", "long(sizeof(Speed))"), "Speed", &again);
    REQUIRE(c.changed.size() == 1);
    CHECK(c.changed[0].name == "Speed");
    CHECK(c.first.empty());
    std::sort(again.begin(), again.end());
    CHECK(again == std::vector<uint32_t>{had[0], had[1], had[2]});
    for (const char* name : {"dv_direct", "dv_through", "dv_new"}) CHECK_MESSAGE(call(both, name) == 16, name);
    CHECK(call(both, "dv_other") == 7);
    // What comes next has the new fields, and a compiler that starts from what is kept has them too.
    REQUIRE(both.add(returns("dv_next", "long(sizeof(Speed)) + bytes({})")) == "");
    CHECK(call(both, "dv_next") == 32);
    both.compiler = open_compiler();
    std::sort(both.kept.begin(), both.kept.end(), [](const Code& a, const Code& b) { return a.id < b.id; });
    REQUIRE(both.compiler->know(both.kept) == "");
    REQUIRE(both.add(returns("dv_after_restart", "long(sizeof(Speed)) + bytes({})")) == "");
    CHECK(call(both, "dv_after_restart") == 32);
}

TEST_CASE("change: new fields that come with code using the old definition's neighbours go where that stands") {
    TwoProcesses both;
    REQUIRE(both.add("struct Place { int x = 3; };\nstruct Speed {\n    Place at;\n    float x = 1;\n};\n"
                     "long sum(const Speed& s) { return s.at.x + long(s.x); }\n" + returns("dv_old", "long(sizeof(Speed))")) == "");
    REQUIRE(both.add(returns("dv_user", "long(sizeof(Speed)) + sum({})")) == "");
    std::vector<uint32_t> again;
    const Compiled c = change(both, "struct Speed { Place at; float x = 1; int more = 5; };\n" + returns("dv_new", "sum(Speed{}) * 100 + long(sizeof(Speed))"),
                              "Speed", &again);
    CHECK(ids_of(c.first) == std::vector<uint32_t>{both.kept[0].id});
    CHECK(call(both, "dv_old") == 12);
    CHECK(call(both, "dv_user") == 16);
    CHECK(call(both, "dv_new") == 412);
    // The same again, now that the definition stands in another snippet than its text.
    change(both, "struct Speed { Place at; float x = 1; int more = 5; double most = 6; };\n" + returns("dv_newer", "sum(Speed{}) * 100 + long(sizeof(Speed))"),
           "Speed", &again);
    for (const char* name : {"dv_old", "dv_newer"}) CHECK_MESSAGE(call(both, name) % 100 == 24, name);
    CHECK(call(both, "dv_new") == 424);
}

TEST_CASE("change: what doesn't fit the new fields is said, with its line, and everything stays as it was") {
    TwoProcesses both;
    REQUIRE(both.add("struct Speed { float x = 1; };\n") == "");
    REQUIRE(both.add("\n" + returns("dv_user", "long(Speed{}.x)")) == "");
    const std::vector<uint32_t> had = ids_of(both.kept);
    const Compiled c = both.compiler->compile("#include <regex>\nstruct Speed { float speed = 1; };\n", on_board(both, "Speed"));
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const Again users = both.compiler->again(had);
    REQUIRE(users.unfit.size() == 1);
    CHECK(users.unfit[0].id == had[1]);
    CHECK_MESSAGE(users.unfit[0].diagnostics.find(":2:") != std::string::npos, users.unfit[0].diagnostics);
    CHECK_MESSAGE(users.unfit[0].diagnostics.find("no member named 'x' in 'Speed'") != std::string::npos, users.unfit[0].diagnostics);
    REQUIRE(both.compiler->started(false) == "");
    REQUIRE(both.add(returns("dv_next", "long(Speed{}.x) + dv_user()")) == "");
    CHECK(call(both, "dv_next") == 2);
    CHECK(both.add("std::regex left_over;\n").find("regex") != std::string::npos);
}

TEST_CASE("change: a component that contains another one changes with it, once, also where the code that brings the new fields uses it") {
    TwoProcesses both;
    REQUIRE(both.add("struct Vec { float x = 0; float y = 0; };\n") == "");
    REQUIRE(both.add("struct Ball { Vec at; };\n") == "");
    REQUIRE(both.add("struct Pair { Ball one; Ball other; };\n") == "");
    std::vector<Component> board;
    for (const char* name : {"Vec", "Ball", "Pair"}) board.push_back(on_board(both, name).front());
    const Compiled c = both.compiler->compile("struct Vec { float x = 0; float y = 0; float z = 0; };\nstruct Pair { Ball one; Ball other; Vec last; };\n", board);
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    std::vector<std::pair<std::string, uint32_t>> changed;
    for (const dv::TypeDesc& d : c.changed) changed.emplace_back(d.name, d.size);
    std::sort(changed.begin(), changed.end());
    CHECK(changed == std::vector<std::pair<std::string, uint32_t>>{{"Ball", 12}, {"Pair", 36}, {"Vec", 12}});
}

TEST_CASE("change: a struct that is no component of the board only hides the earlier one") {
    TwoProcesses both;
    REQUIRE(both.add("struct Speed { float x = 1; };\n" + returns("dv_user", "long(sizeof(Speed))")) == "");
    std::vector<uint32_t> again;
    const Compiled c = change(both, "struct Speed { double y = 1; };\n" + returns("dv_new", "long(sizeof(Speed))"), "Other", &again);
    CHECK(c.changed.empty());
    CHECK(again.empty());
    CHECK(call(both, "dv_user") == 4);
    CHECK(call(both, "dv_new") == 8);
}

TEST_CASE("change: a field starts with the value its definition gives it") {
    const Compiled c = open_compiler()->compile("enum class Team : short { Red, Blue };\nstruct Spin { float by = 1.5f; double at = -2; };\n"
                                                "struct Speed { float x = 3; int steps{7}; bool on = true; Team team = Team::Blue; Spin spin; int none; };\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const auto speed = std::find_if(c.code.records.begin(), c.code.records.end(), [](const Record& r) { return r.desc.name == "Speed"; });
    REQUIRE(speed != c.code.records.end());
    struct Speed {
        float x = 3;
        int steps = 7;
        bool on = true;
        short team = 1;
        struct { float by = 1.5f; double at = -2; } spin;
        int none = 0;
    } expected;
    REQUIRE(speed->desc.defaults.size() == sizeof(expected));
    for (const dv::FieldDesc& f : speed->desc.fields) {
        CAPTURE(f.name);
        CHECK(std::equal(speed->desc.defaults.begin() + f.offset, speed->desc.defaults.begin() + f.offset + f.size, reinterpret_cast<const std::byte*>(&expected) + f.offset));
    }
}
