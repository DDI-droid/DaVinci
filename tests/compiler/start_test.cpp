#include <doctest/doctest.h>

#include <stdexcept>

#include "two_processes.hpp"

using namespace test;

namespace {

// Hides an earlier function, brings a macro, a type, a header and an extern "C" name, and then doesn't start.
std::string fails_to_start(const std::string& how) {
    return "#include <regex>\n#include <stdexcept>\n#define CELL 10\nstruct Late { int x; };\n"
           "int twice(int x) { return 1000 * x; }\nextern \"C\" long dv_late() { return 1; }\n" + how + "\n";
}

// Nothing of the snippet that failed is left: not for the compiler, and not in the process that runs code.
void check_nothing_left(TwoProcesses& both) {
    CHECK_THROWS_WITH(both.code->call("dv_late"), "no such function");
    CHECK(both.add("#include <string>\nbool matches = std::regex_match(\"aaa\", std::regex(\"a+\"));\n").find("no member named 'regex") != std::string::npos);
    CHECK(both.add("Late late{};\n").find("'Late'") != std::string::npos);
    REQUIRE(both.add("struct Late { double x, y; };\nextern \"C\" long dv_late() {\n#ifdef CELL\n    return 0;\n#endif\n"
                     "    return twice(1) * 100 + long(sizeof(Late));\n}\n") == "");
    CHECK(both.code->call("dv_late") == 216);
    // Later code gets the new function, not the failed one's.
    REQUIRE(both.add("extern \"C\" long dv_later() { return dv_late() + 1; }\n") == "");
    CHECK(both.code->call("dv_later") == 217);
    REQUIRE(both.add("#include <regex>\nextern \"C\" long dv_matches() { return std::regex_match(\"aaa\", std::regex(\"a+\")); }\n") == "");
    CHECK(both.code->call("dv_matches") == 1);
}

} // namespace

TEST_CASE("start: a snippet that throws as it starts leaves nothing behind") {
    TwoProcesses both;
    REQUIRE(both.add("int twice(int x) { return 2 * x; }\n") == "");
    CHECK(both.add(fails_to_start("throw std::runtime_error(\"thrown at start\");")) == "thrown at start");
    check_nothing_left(both);
}

TEST_CASE("start: a snippet that crashes as it starts leaves nothing behind") {
    TwoProcesses both;
    REQUIRE(both.add("int twice(int x) { return 2 * x; }\n") == "");
    const Compiled bad = both.compiler->compile(fails_to_start("__builtin_trap();"));
    REQUIRE_MESSAGE(bad.ok, bad.diagnostics);
    CHECK_THROWS_AS(both.code->start(bad.code), std::runtime_error);
    CHECK(both.compiler->started(false) == "");
    both.restart_code();
    check_nothing_left(both);
}

TEST_CASE("start: whatever a snippet throws comes back") {
    TwoProcesses both;
    CHECK(both.add("throw 7;\n") == "something that is no std::exception");
}

TEST_CASE("start: a snippet nobody reported as started is not known") {
    TwoProcesses both;
    REQUIRE(both.compiler->compile("int unreported() { return 1; }\n").ok);
    CHECK(both.add("int uses_it = unreported();\n").find("use of undeclared identifier 'unreported'") != std::string::npos);
    REQUIRE(both.add("int unreported() { return 2; }\nextern \"C\" long dv_reported() { return unreported(); }\n") == "");
    CHECK(both.code->call("dv_reported") == 2);
}

TEST_CASE("start: code made for another program is refused, with the name that is missing") {
    TwoProcesses both;
    Compiled c = both.compiler->compile("extern \"C\" long dv_fine() { return 1; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    REQUIRE(both.compiler->started(true) == "");
    // The snippet it uses never reached this process.
    c = both.compiler->compile("extern \"C\" long dv_uses() { return dv_fine(); }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const Loader::Started started = both.code->start(c.code);
    CHECK_FALSE(started.ok);
    CHECK(started.what.find("dv_fine") != std::string::npos);
}
