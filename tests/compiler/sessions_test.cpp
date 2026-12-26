#include <doctest/doctest.h>

#include <stdexcept>

#include "snippets.hpp"
#include "two_processes.hpp"

using namespace test;

TEST_CASE("session: exceptions pass through 40 snippets, and into the program") {
    constexpr int kDeep = 40;
    TwoProcesses both;
    for (int i = 0; i < kDeep; ++i) REQUIRE(both.add(snippets::deep(i)) == "");
    for (int i = 0; i < kDeep; ++i) CHECK(both.code->call("dv_deep" + std::to_string(i)) == i + 1);
    REQUIRE(both.add("extern \"C\" long dv_throws() { deep39(0); return 0; }\n") == "");
    CHECK_THROWS_WITH(both.code->call("dv_throws"), std::string(kDeep, '.').c_str());
}

TEST_CASE("session: static and inline names are one for every snippet, and are made once") {
    TwoProcesses both;
    REQUIRE(both.add("#include <map>\n#include <string>\n"
                     "inline int inline_total = 5;\ninline std::map<std::string, int> inline_map{{\"made\", 1}};\n"
                     "static int file_count = 100;\nstatic std::string file_text = \"first\";\n"
                     "int count_up() { static int n = 0; return ++n; }\ninline int inline_count_up() { static int n = 1000; return ++n; }\n"
                     "static int static_count_up() { static int n = 2000; return ++n; }\nnamespace { int hidden = 50; }\n"
                     "extern \"C\" long dv_touch() {\n    ++file_count;\n    ++inline_total;\n    ++inline_map[\"made\"];\n    file_text += \"!\";\n"
                     "    ++hidden;\n    inline_count_up();\n    static_count_up();\n    return count_up();\n}\n") == "");
    CHECK(both.code->call("dv_touch") == 1);
    REQUIRE(both.add("extern \"C\" long dv_static() { return ++file_count; }\nextern \"C\" long dv_static_text() { return long(file_text.size()); }\n"
                     "extern \"C\" long dv_hidden() { return ++hidden; }\n"
                     "extern \"C\" long dv_inline() { return ++inline_total; }\nextern \"C\" long dv_inline_map() { return ++inline_map[\"made\"]; }\n"
                     "extern \"C\" long dv_function() { return count_up(); }\nextern \"C\" long dv_inline_function() { return inline_count_up(); }\n"
                     "extern \"C\" long dv_static_function() { return static_count_up(); }\n") == "");
    CHECK(both.code->call("dv_static") == 102);
    CHECK(both.code->call("dv_static_text") == 6);
    CHECK(both.code->call("dv_hidden") == 52);
    CHECK(both.code->call("dv_inline") == 7);
    CHECK(both.code->call("dv_inline_map") == 3);
    CHECK(both.code->call("dv_function") == 2);
    CHECK(both.code->call("dv_inline_function") == 1002);
    CHECK(both.code->call("dv_static_function") == 2002);
}

TEST_CASE("session: std::async and thread_local work") {
    TwoProcesses both;
    REQUIRE(both.add("#include <future>\nthread_local int per_thread = 3;\n"
                     "extern \"C\" long dv_async() { return std::async(std::launch::async, [] { return ++per_thread; }).get() * 10 + ++per_thread; }\n") == "");
    CHECK(both.code->call("dv_async") == 44);
    CHECK(both.code->call("dv_async") == 45);
}

TEST_CASE("session: a template a snippet that failed was the first to use still works") {
    TwoProcesses both;
    REQUIRE(both.add("template <class T> T larger(T a, T b) { return a < b ? b : a; }\n") == "");
    const std::string first = "extern \"C\" long dv_first() { return larger<short>(1, 2); }\n";
    CHECK(both.add(first + "int broken = no_such_name;\n").find("no_such_name") != std::string::npos);
    CHECK(both.add("#include <stdexcept>\n" + first + "throw std::runtime_error(\"thrown at start\");\n") == "thrown at start");
    REQUIRE(both.add("extern \"C\" long dv_first() { return larger<short>(3, 4); }\n") == "");
    CHECK(both.code->call("dv_first") == 4);
}

TEST_CASE("session: a system over its own component and a template of the program runs on the world") {
    TwoProcesses both;
    REQUIRE(both.add("#include \"compiler/api.hpp\"\n#include \"davinci/framework.hpp\"\nstruct Steps { int32_t taken = 0; };\n"
                     "long g_moved = 0, g_steps = 0;\n"
                     "test::system(\"walk\", [](dv::World& w) {\n    std::vector<dv::Id> still;\n"
                     "    w.query<const dv::Placement>().without<Steps>().each([&](dv::Id id, const dv::Placement&) { still.push_back(id); });\n"
                     "    for (dv::Id id : still) w.set(id, Steps{});\n"
                     "    g_moved = g_steps = 0;\n"
                     "    w.query<dv::Placement, Steps>().each([](dv::Id, dv::Placement& p, Steps& s) {\n        p.pos.x += 2;\n"
                     "        g_moved += long(p.pos.x);\n        g_steps += ++s.taken;\n    });\n});\n"
                     "extern \"C\" long dv_walked() { return g_moved * 100 + g_steps; }\n") == "");
    both.code->run("walk");
    CHECK(both.code->call("dv_walked") == 603);
    both.code->run("walk");
    CHECK(both.code->call("dv_walked") == 1206);
}
