// A snippet's variable is made exactly once, with its own body and before its statements; everything else only refers to it.
#include <doctest/doctest.h>

#include <stdexcept>

#include "two_processes.hpp"

using namespace test;

namespace {

// What every snippet of a kind of type starts with: `counted` counts what is made, and `change` is called after the first use.
constexpr const char* kNumbers = "int made = 0;\nint seven() { return 7; }\nint number = seven(), target = 7;\nint* pointer = &target;\n"
                                 "int counted(int n) { ++made; return n; }\nint& counted(int* n) { ++made; return *n; }\n"
                                 "long seen(int n) { return n; }\nvoid change() { number = 100; pointer = &made; }\n";
constexpr const char* kTexts = "#include <string>\nint made = 0;\nstd::string seven() { return \"seven\"; }\nstd::string text = seven();\n"
                               "std::string counted(const char* s) { ++made; return s; }\n"
                               "long seen(const std::string& s) { return s == \"seven\" ? 7 : 0; }\nvoid change() { text = \"changed\"; }\n";

// Its value known as it compiles, made by a call, and read from a variable before it.
struct Type {
    std::string name, before, known, called, read;
};
const std::vector<Type> kTypes = {
    {"int", kNumbers, "7", "counted(7)", "number"},
    {"std::string", kTexts, "\"seven\"", "counted(\"seven\")", "text"},
    {"int&", kNumbers, "target", "counted(&target)", "*pointer"},
    // A reference to a temporary that lives as long as it.
    {"int&&", kNumbers, "7", "counted(7)", "number + 0"},
};
const std::vector<std::pair<std::string, std::string>> kKinds = {{"", ""}, {"static ", ""}, {"const ", ""}, {"inline ", ""}, {"namespace { ", " }"}};

// One variable for each place that can be the first to use it.
const std::string kOwnFunction = "own_function", kOwnStatement = "own_statement", kLaterFunction = "later_function", kLaterStatement = "later_statement",
                  kNewCompiler = "new_compiler";
const std::vector<std::string> kPlaces = {kOwnFunction, kOwnStatement, kLaterFunction, kLaterStatement, kNewCompiler};

// The value and the address of a variable, as a function of its own finds them.
std::string in_function(const std::string& v) {
    return "extern \"C\" long dv_" + v + "() { return seen(" + v + "); }\nextern \"C\" long dv_at_" + v + "() { return long(&" + v + "); }\n";
}

// The same as a statement found them.
std::string in_statement(const std::string& v) {
    return "long seen_" + v + " = 0, at_" + v + " = 0;\nextern \"C\" long dv_" + v + "() { return seen_" + v + "; }\n" +
           "extern \"C\" long dv_at_" + v + "() { return at_" + v + "; }\nseen_" + v + " = seen(" + v + ");\nat_" + v + " = long(&" + v + ");\n";
}

void must(const std::string& problem) {
    if (!problem.empty()) throw std::runtime_error(problem);
}

void check_made_once(const Type& type, const std::pair<std::string, std::string>& kind, const std::string& value) {
    std::string own = type.before, again;
    for (const std::string& v : kPlaces) {
        own += kind.first + type.name + " " + v + " = " + value + ";" + kind.second + "\n";
        again += "extern \"C\" long dv_again_" + v + "() { return long(&" + v + "); }\n";
    }
    TwoProcesses both;
    must(both.add(own + "extern \"C\" long dv_made() { return made; }\n" + in_function(kOwnFunction) + in_statement(kOwnStatement) + "change();\n"));
    must(both.add(in_function(kLaterFunction) + in_statement(kLaterStatement)));
    both.compiler = open_compiler();
    must(both.compiler->know(both.kept));
    must(both.add(in_function(kNewCompiler) + again));
    for (const std::string& v : kPlaces) {
        INFO("first used by: " << v);
        CHECK(both.code->call("dv_" + v) == 7);
        CHECK(both.code->call("dv_at_" + v) == both.code->call("dv_again_" + v));
    }
    CHECK(both.code->call("dv_made") == (value == type.called ? long(kPlaces.size()) : 0));
}

} // namespace

TEST_CASE("variable: each is made once, with its own body, whoever is the first to use it") {
    for (const Type& type : kTypes)
        for (const auto& kind : kKinds)
            for (const std::string& value : {type.known, type.called, type.read}) {
                INFO(kind.first << type.name << " v = " << value << ";" << kind.second);
                CHECK_NOTHROW(check_made_once(type, kind, value));
            }
}

TEST_CASE("variable: those of one snippet are made in their order") {
    TwoProcesses both;
    REQUIRE(both.add("int seven() { return 7; }\nint first = seven();\nconst int second = first + 1;\nstatic int third = second + 1;\n"
                     "inline int fourth = third + 1;\nextern \"C\" long dv_fourth() { return fourth; }\n") == "");
    CHECK(both.code->call("dv_fourth") == 10);
}
