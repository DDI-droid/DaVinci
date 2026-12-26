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

TEST_CASE("session: a snippet's own statements use the same static names as its functions") {
    TwoProcesses both;
    // What the function returns once the snippet has started.
    const auto returns = [&](const std::string& source, const std::string& function) {
        const std::string problem = both.add(source);
        CHECK(problem == "");
        return problem.empty() ? both.code->call(function) : -1;
    };
    CHECK(returns("static int number = 1;\nextern \"C\" long dv_number() { return number; }\nnumber = 4;\n", "dv_number") == 4);
    CHECK(returns("#include <string>\nstatic int total = 1;\nstatic std::string text = \"a\";\n"
                  "extern \"C\" long dv_total() { return total * 10 + long(text.size()); }\ntotal = 4;\ntext += \"bc\";\n", "dv_total") == 43);
    CHECK(returns("#include <string>\nnamespace { int hidden = 1; std::string hidden_text = \"a\"; }\n"
                  "extern \"C\" long dv_hidden_total() { return hidden * 10 + long(hidden_text.size()); }\nhidden = 4;\nhidden_text += \"bc\";\n",
                  "dv_hidden_total") == 43);
    CHECK(returns("static int count_up() { static int n = 0; return ++n; }\nextern \"C\" long dv_counted() { return count_up(); }\n"
                  "count_up();\ncount_up();\n", "dv_counted") == 3);
    // Made once, although two pieces of the snippet use it.
    CHECK(returns("int made = 0;\nstruct Made { int n = 0; Made() { ++made; } };\nstatic Made one;\n"
                  "extern \"C\" long dv_made() { return made * 10 + one.n; }\none.n = 5;\n", "dv_made") == 15);
}

TEST_CASE("session: later code finds a static variable as it was left, and never makes it again") {
    TwoProcesses both;
    REQUIRE(both.add("#include <map>\n#include <string>\nint made = 0, asked = 0;\nstruct Made { int n = 0; Made() { ++made; } };\nstatic Made one;\n"
                     "static std::map<std::string, int> counts;\nnamespace { std::map<std::string, int> hidden; }\n"
                     "int ask() { ++asked; return 7; }\nstatic const int answer = ask();\nstatic int unused_yet = 3;\nint copied = 0;\n"
                     "extern \"C\" long dv_first() { return made * 1000 + one.n * 100 + long(counts.size() + hidden.size()) * 10 + copied; }\n"
                     "one.n = 5;\ncounts[\"first\"] = 1;\nhidden[\"first\"] = 1;\ncopied = answer;\n") == "");
    CHECK(both.code->call("dv_first") == 1527);
    REQUIRE(both.add("extern \"C\" long dv_later() { return made * 1000 + one.n * 100 + long(counts.size() + hidden.size()) * 10 + answer; }\n"
                     "extern \"C\" long dv_asked() { return asked; }\n"
                     "counts[\"second\"] = 2;\nhidden[\"second\"] = 2;\n++unused_yet;\n") == "");
    CHECK(both.code->call("dv_later") == 1547);
    CHECK(both.code->call("dv_asked") == 1);
    REQUIRE(both.add("extern \"C\" long dv_unused_yet() { return unused_yet + long(counts.size()); }\n") == "");
    CHECK(both.code->call("dv_unused_yet") == 6);
}

TEST_CASE("session: a system uses its snippet's static names") {
    TwoProcesses both;
    REQUIRE(both.add("#include \"compiler/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include <vector>\n"
                   "static long ran = 0;\nstatic std::vector<dv::Id> seen;\nnamespace { long hidden_ran = 0; }\n"
                   "extern \"C\" long dv_ran() { return ran * 100 + hidden_ran * 10 + long(seen.size()); }\n"
                   "test::system(\"look\", [](dv::World& w) {\n    ++ran;\n    ++hidden_ran;\n"
                   "    w.query<const dv::Placement>().each([](dv::Id id, const dv::Placement&) { seen.push_back(id); });\n});\n") == "");
    both.code->run("look");
    CHECK(both.code->call("dv_ran") == 113);
}

TEST_CASE("session: who notifies ends a timed wait at once") {
    TwoProcesses both;
    REQUIRE(both.add("#include <chrono>\n#include <condition_variable>\n#include <mutex>\n#include <thread>\nusing namespace std::chrono_literals;\n"
                     "template <class Wait> long waited_ms(Wait wait) {\n    std::mutex mutex;\n    std::condition_variable told;\n    bool done = false;\n"
                     "    std::thread other([&] {\n        std::this_thread::sleep_for(50ms);\n        std::lock_guard hold(mutex);\n        done = true;\n"
                     "        told.notify_one();\n    });\n    const auto from = std::chrono::steady_clock::now();\n    std::unique_lock lock(mutex);\n"
                     "    wait(told, lock, [&] { return done; });\n    lock.unlock();\n    other.join();\n"
                     "    return long((std::chrono::steady_clock::now() - from) / 1ms);\n}\n"
                     "extern \"C\" long dv_wait_for() {\n    return waited_ms([](auto& told, auto& lock, auto done) { told.wait_for(lock, 10s, done); });\n}\n"
                     "extern \"C\" long dv_wait_until() {\n"
                     "    return waited_ms([](auto& told, auto& lock, auto done) { told.wait_until(lock, std::chrono::system_clock::now() + 10s, done); });\n}\n") == "");
    CHECK(both.code->call("dv_wait_for") < 1000);
    CHECK(both.code->call("dv_wait_until") < 1000);
}

TEST_CASE("session: a timed wait ends at once also in a snippet that starts no thread") {
    TwoProcesses both;
    REQUIRE(both.add("#include <chrono>\n#include <condition_variable>\n#include <mutex>\n#include <thread>\n"
                     "std::mutex mutex;\nstd::condition_variable told;\nbool done = false;\n"
                     "void notify_soon() {\n    std::thread([] {\n        std::this_thread::sleep_for(std::chrono::milliseconds(50));\n"
                     "        std::lock_guard hold(mutex);\n        done = true;\n        told.notify_one();\n    }).detach();\n}\n") == "");
    REQUIRE(both.add("extern \"C\" long dv_waited() {\n    notify_soon();\n    const auto from = std::chrono::steady_clock::now();\n"
                     "    std::unique_lock lock(mutex);\n    told.wait_for(lock, std::chrono::seconds(10), [] { return done; });\n"
                     "    return long((std::chrono::steady_clock::now() - from) / std::chrono::milliseconds(1));\n}\n") == "");
    CHECK(both.code->call("dv_waited") < 1000);
}

TEST_CASE("session: a C function that came in a newer version is the one its header describes") {
    TwoProcesses both;
    REQUIRE(both.add("#include <cstdlib>\nextern \"C\" long dv_real_path() {\n    char* path = realpath(\"/\", nullptr);\n"
                     "    const bool found = path && path[0] == '/';\n    std::free(path);\n    return found;\n}\n") == "");
    CHECK(both.code->call("dv_real_path") == 1);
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
