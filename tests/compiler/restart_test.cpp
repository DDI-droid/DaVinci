#include <doctest/doctest.h>

#include "two_processes.hpp"

using namespace test;

namespace {

// Each uses the one before, a type of its own and a static.
std::string link_of_chain(int n) {
    const std::string i = std::to_string(n), before = n == 0 ? "0" : "chain" + std::to_string(n - 1) + "()";
    return "struct Link" + i + " { int v = 1; };\nstatic int extra" + i + " = 0;\nint chain" + i + "() { return " + before + " + Link" + i + "{}.v + extra" + i +
           "; }\nextern \"C\" long dv_chain" + i + "() { return chain" + i + "(); }\n";
}

} // namespace

TEST_CASE("restart: 100 kept snippets start in a fresh process, and a fresh compiler goes on after them") {
    constexpr int kKept = 100;
    // What is kept is bytes.
    std::vector<std::vector<std::byte>> saved;
    TwoProcesses first;
    for (int i = 0; i < kKept; ++i) {
        REQUIRE(first.add(link_of_chain(i)) == "");
        saved.push_back(encode(first.kept.back()));
    }

    TwoProcesses second;
    for (const std::vector<std::byte>& bytes : saved) REQUIRE(decode(bytes, second.kept.emplace_back()));
    second.restart_code();
    CHECK(second.code->call("dv_chain99") == kKept);

    REQUIRE(second.compiler->know(second.kept) == "");
    const std::string next = "extern \"C\" long dv_next() { return chain0() * 1000 + chain99() + Link0{}.v + ++extra0; }\n";
    REQUIRE(second.add(next) == "");
    CHECK(second.kept.back().number == kKept + 1);
    CHECK(second.code->call("dv_next") == 1000 + kKept + 1 + 1);
    // The process that never stopped takes the fresh compiler's code too.
    REQUIRE(first.code->start(second.kept.back()).what == "");
    CHECK(first.code->call("dv_next") == 1000 + kKept + 1 + 1);
}

TEST_CASE("restart: code that no longer compiles is said") {
    Code gone;
    gone.id = gone.number = 1;
    gone.source = "#include <no_such_header.h>\n";
    const std::vector<Code> earlier = {gone};
    CHECK(open_compiler()->know(earlier).find("'no_such_header.h' file not found") != std::string::npos);
}

TEST_CASE("restart: compiled code survives being bytes, and half of it is refused") {
    const Compiled c = open_compiler()->compile("#include \"davinci/base.hpp\"\nstruct Wheel { dv::Vec3 at; int8_t turns[4]; };\nint f() { return 1; }\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    const std::vector<std::byte> bytes = encode(c.code);
    Code back;
    REQUIRE(decode(bytes, back));
    CHECK(back.number == c.code.number);
    CHECK(back.source == c.code.source);
    CHECK(back.start == c.code.start);
    CHECK(back.library == c.code.library);
    CHECK(back.names == c.code.names);
    REQUIRE(back.records.size() == 1);
    CHECK(back.records[0].cxx_name == c.code.records[0].cxx_name);
    CHECK(back.records[0].desc.source == c.code.records[0].desc.source);
    CHECK(dv::layout_hash(back.records[0].desc) == dv::layout_hash(c.code.records[0].desc));
    CHECK(encode(back) == bytes);
    CHECK_FALSE(decode(std::span(bytes).first(bytes.size() / 2), back));
}
