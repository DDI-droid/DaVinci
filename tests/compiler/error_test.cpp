#include <doctest/doctest.h>

#include <algorithm>

#include "snippets.hpp"
#include "two_processes.hpp"

using namespace test;

namespace {

struct Failing {
    std::string what;
    std::string source;
    // What the answer has to say.
    std::vector<std::string> said;
};

// What the snippet after an error uses: a function, a template, a class, a macro, a header, a static and an extern "C" name.
constexpr const char* kEarlier = "#include <map>\n#include <string>\n#define SIDES 4\n"
                                 "int twice(int x) { return 2 * x; }\ntemplate <class T> T larger(T a, T b) { return a < b ? b : a; }\n"
                                 "struct Shape { virtual ~Shape() = default; virtual int sides() const { return 0; } };\n"
                                 "struct Square : Shape { int sides() const override { return SIDES; } };\n"
                                 "static int count = 100;\nextern \"C\" long dv_earlier() { return 1; }\n";
constexpr long kUsed = 2 + 7 + 4 + 4 + 3 + 101 + 1;

std::string uses_earlier(int n) {
    const std::string name = "dv_uses_" + std::to_string(n);
    return "extern \"C\" long " + name + "() {\n    std::map<int, std::string> names{{1, \"one\"}};\n    const Shape& s = Square{};\n    int seen = 100;\n"
           "    return twice(1) + larger(3, 7) + s.sides() + SIDES + long(names[1].size()) + ++seen + dv_earlier() + 0 * count;\n}\n";
}

std::vector<Failing> ordinary() {
    return {
        {"a name that doesn't exist", "#include <set>\nint broken = no_such_name;\n", {":2:14: error: use of undeclared identifier 'no_such_name'"}},
        {"a field that doesn't exist", "struct Point { float x; };\n\nfloat y = Point{}.y;\n", {":3:", "no member named 'y' in 'Point'"}},
        {"a brace too many", "int shut() { return 1; }\n}\nint outside = 2;\n", {":2:1: error: extraneous closing brace"}},
        {"a header that doesn't exist", "#include <no_such_header.h>\nint fine = 1;\n", {"'no_such_header.h' file not found"}},
        {"std::sort over a list", "#include <algorithm>\n#include <list>\nvoid in_order(std::list<int>& l) { std::sort(l.begin(), l.end()); }\n",
         {"invalid operands to binary expression", ":3:"}},
        {"a function that exists nowhere", "int never_defined(int);\nextern \"C\" long dv_missing() { return never_defined(1); }\n",
         {"error: never_defined(int) is not defined anywhere"}},
        {"a function that exists already", "extern \"C\" long dv_earlier() { return 2; }\n", {":1:17: error: redefinition of 'dv_earlier'"}},
    };
}

// More errors than Clang reports, each on a line of its own.
std::string many_errors(const std::string& line) {
    std::string all;
    for (int i = 0; i < 25; ++i) all += "int g" + std::to_string(i) + "() { return " + line + "; }\n";
    return all;
}

// A long snippet with a brace too few in its first function: the namespace's own closes that, so the namespace is left open.
Failing large_unclosed() {
    std::string source = snippets::large(0);
    source.erase(source.find("\n}\n", source.find("inline Vec limited")) + 1, 2);
    const std::string around = "namespace boids0 {";
    const size_t begin = source.find(around);
    const auto line = 1 + std::count(source.begin(), source.begin() + ptrdiff_t(begin), '\n');
    return {"a brace too few near the top of a long snippet", source,
            {":" + std::to_string(line) + ":" + std::to_string(around.size()) + ": error: this '{' is never closed"}};
}

// Clang 18 asks for the rest of these for ever, or gives up before their end.
std::vector<Failing> unclosed() {
    return {
        {"a brace too few before more errors than Clang reports", "int f() {\n" + many_errors("1"), {":1:9: error: this '{' is never closed", "too many errors"}},
        large_unclosed(),
        {"a brace too few", "int unclosed() {\n    if (true) {\n        return 1;\n}\n", {":1:16: error: this '{' is never closed"}},
        {"a parenthesis too few", "int broken( {\n", {":1:11: error: this '(' is never closed", ":1:13: error: this '{' is never closed"}},
        {"a parenthesis too few inside a call", "int f() {\n    if (twice(larger(1, 2) > 3) {\n        return 1;\n    }\n    return 0;\n}\n", {":2:8:"}},
        {"a struct without its end", "struct Open {\n    int x = 0;\n", {":1:13: error: this '{' is never closed"}},
        {"a loop without its end", "for (int i = 0; i < 3; ++i) {\n", {":1:29: error: this '{' is never closed"}},
        {"a list without its end", "std::map<int, int> open{{1, 2}, {3, 4};\n", {":1:24:"}},
        {"a lambda without its end", "auto open = [] {\n    return twice(2);\n;\n", {":1:16: error: this '{' is never closed"}},
        {"a namespace without its end, after an error of its own", "namespace open {\nint x = no_such_name;\n",
         {":2:9: error: use of undeclared identifier", ":1:16: error: this '{' is never closed"}},
        {"a comment without its end", "int fine = 1;\n/" "* never closed\nint x = 2;\n", {":2:1: error: unterminated /" "* comment"}},
    };
}

// Clang itself fails on these.
std::vector<Failing> crashes() {
    return {
        {"code that crashes Clang", "#pragma clang __debug crash\nint fine = 1;\n", {"the compiler crashed on this code"}},
        {"a fatal error in LLVM", "#pragma clang __debug llvm_fatal_error\nint fine = 1;\n", {"the compiler crashed on this code (Aborted)"}},
    };
}

// Each error says what is wrong, and the next snippet compiles and uses everything from before.
void check_all(const std::vector<Failing>& all) {
    TwoProcesses both;
    REQUIRE(both.add(kEarlier) == "");
    int n = 0;
    for (const Failing& f : all) {
        CAPTURE(f.what);
        const Compiled c = both.compiler->compile(f.source);
        CHECK_FALSE(c.ok);
        for (const std::string& said : f.said) CHECK_MESSAGE(c.diagnostics.find(said) != std::string::npos, said << " is not in:\n" << c.diagnostics);
        CHECK(c.diagnostics.find("__dv") == std::string::npos);
        CHECK(c.diagnostics.find("<<< inputs >>>:1:1") == std::string::npos);
        const std::string next = both.add(uses_earlier(++n));
        CHECK(next == "");
        if (next.empty()) CHECK(both.code->call("dv_uses_" + std::to_string(n)) == kUsed);
    }
}

} // namespace

TEST_CASE("error: Clang's own message comes back, and the session is as it was") { check_all(ordinary()); }

TEST_CASE("error: a brace or parenthesis that isn't closed is said, with its line") { check_all(unclosed()); }

TEST_CASE("error: more errors than Clang reports, with every bracket closed, say nothing about brackets") {
    const Compiled c = open_compiler()->compile(many_errors("no_such_name"));
    CHECK_FALSE(c.ok);
    CHECK(c.diagnostics.find("too many errors") != std::string::npos);
    CHECK(c.diagnostics.find("never closed") == std::string::npos);
}

TEST_CASE("error: a crash of Clang stays in the child") { check_all(crashes()); }

TEST_CASE("error: a compile past its deadline is given up") {
    Settings s = settings();
    s.deadline = std::chrono::seconds(3);
    TwoProcesses both;
    both.compiler = open_compiler(s);
    REQUIRE(both.add("int twice(int x) { return 2 * x; }\n") == "");
    const auto from = std::chrono::steady_clock::now();
    const Compiled c = both.compiler->compile(snippets::endless());
    const auto took = std::chrono::steady_clock::now() - from;
    CHECK_FALSE(c.ok);
    CHECK(c.diagnostics == "the compiler ran past the compile deadline of 3000 ms and was ended\n");
    CHECK(took >= s.deadline);
    CHECK(took < s.deadline + std::chrono::seconds(1));
    REQUIRE(both.add("extern \"C\" long dv_after() { return twice(21); }\n") == "");
    CHECK(both.code->call("dv_after") == 42);
}

TEST_CASE("error: a warning comes back with code that compiled") {
    const Compiled c = open_compiler()->compile("int shifted() { return 1 << 40; }\n");
    CHECK(c.ok);
    CHECK(c.diagnostics.find("warning: shift count >= width of type") != std::string::npos);
}
