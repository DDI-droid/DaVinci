// A machine killed mid-way, in a process of its own, starts again from its saved world and session file.
#if defined(__linux__)
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

extern char** environ;

namespace quic_test {
namespace {

constexpr uint64_t kCrashBoard = 41;
constexpr const char* kChild = "sync crash child: the machine of the crash test";

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

// Written whole under another name first, so a reader never sees half of it.
void write_text(const std::string& path, const std::string& text) {
    {
        std::ofstream out(path + ".part");
        out << text;
    }
    std::filesystem::rename(path + ".part", path);
}

uint64_t read_number(const std::string& path) {
    std::ifstream in(path);
    uint64_t v = 0;
    in >> v;
    return v;
}

Machine crash_machine(const std::string& dir, const std::string& main_endpoint, Identity identity, std::unique_ptr<World> world) {
    NetworkConfig config;
    config.kind = dv::MachineKind::IPad;
    config.commit = "n4-crash-commit";
    config.main_endpoint = main_endpoint;
    Start options;
    options.world = std::move(world);
    options.identity = std::move(identity);
    options.sync.session_file = dir + "/x.session";
    return start("n4-crash", config, std::move(options));
}

// The machine's side: it joins, makes a change the main node applies, spaces its own sends far apart, changes more, saves its world and waits to be killed.
TEST_CASE("sync crash child: the machine of the crash test" * doctest::skip(std::getenv("DV_CRASH_DIR") == nullptr)) {
    const std::string dir = env("DV_CRASH_DIR");
    REQUIRE(!dir.empty());
    Machine x = crash_machine(dir, env("DV_CRASH_MAIN"), {env("DV_CRASH_CERT"), env("DV_CRASH_KEY")}, nullptr);
    World& xw = *x.world;
    dv::save::Saver saver(xw, dir + "/w", kCrashBoard);
    auto step_until = [&](auto&& done, int ms) {
        return wait_until(
            [&] {
                xw.step();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return done();
            },
            ms);
    };
    REQUIRE(step_until([&] { return x.sync->joined() && x.network->machine(); }, 3 * kJoinMs));
    const Id mine = x.network->machine();
    const Id e = make(xw, mine, 1);
    write_text(dir + "/e", std::to_string(e.v));
    REQUIRE(step_until([&] { return std::filesystem::exists(dir + "/go"); }, 3 * kJoinMs));
    xw.set(mine, dv::SyncRate{0.0001f});
    xw.step();
    xw.set(e, Note{2});
    xw.step();
    const Id f = make(xw, mine, 3);
    xw.step();
    xw.step();
    saver.flush();
    write_text(dir + "/f", std::to_string(f.v));
    std::this_thread::sleep_for(std::chrono::minutes(5));
    FAIL("the crash test never killed this machine");
}

TEST_CASE("sync: a machine killed mid-way starts again from its saved world and session file; its last changes reach the main node and the hash check keeps them") {
    ScratchDir dir;
    Machine main = main_with_types();
    World& w = *main.world;
    const Identity identity = make_identity("n4-crash");
    const std::string endpoint = address_of(*main.stack) + "#" + main.stack->key();

    std::vector<std::string> vars;
    for (char** e = environ; *e; ++e) vars.emplace_back(*e);
    vars.push_back("DV_CRASH_DIR=" + dir.path);
    vars.push_back("DV_CRASH_MAIN=" + endpoint);
    vars.push_back("DV_CRASH_CERT=" + identity.certificate);
    vars.push_back("DV_CRASH_KEY=" + identity.key);
    std::vector<char*> envp;
    for (std::string& v : vars) envp.push_back(v.data());
    envp.push_back(nullptr);
    std::string exe = "/proc/self/exe", filter = std::string("-tc=") + kChild;
    char* argv[] = {exe.data(), filter.data(), nullptr};
    pid_t child = 0;
    REQUIRE(::posix_spawn(&child, exe.c_str(), nullptr, nullptr, argv, envp.data()) == 0);
    auto running = [&] { return ::waitpid(child, nullptr, WNOHANG) == 0; };
    auto step_until = [&](auto&& done, int ms) {
        return wait_until(
            [&] {
                w.step();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return done() || !running();
            },
            ms) &&
               done();
    };

    // The main node applies the machine's first value.
    Id e, machine;
    REQUIRE(step_until(
        [&] {
            if (!e && std::filesystem::exists(dir.path + "/e")) e = Id(read_number(dir.path + "/e"));
            return e && note_of(w, e) == 1;
        },
        6 * kJoinMs));
    machine = machines::machine_of(w, e);
    REQUIRE(machine);
    write_text(dir.path + "/go", "");
    REQUIRE(step_until([&] { return std::filesystem::exists(dir.path + "/f"); }, 6 * kJoinMs));
    const Id f(read_number(dir.path + "/f"));
    CHECK(note_of(w, e) == 1);
    CHECK_FALSE(w.alive(f));
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);

    // Its saved world holds what it did; it starts again from that and its session file.
    dv::save::Loaded loaded = dv::save::load(dir.path + "/w", [] { return test_world(900); });
    REQUIRE(loaded.world);
    REQUIRE(note_of(*loaded.world, e) == 2);
    REQUIRE(note_of(*loaded.world, f) == 3);
    Machine x = crash_machine(dir.path, endpoint, identity, std::move(loaded.world));
    dv::save::Saver saver(*x.world, dir.path + "/w", kCrashBoard);
    Forest forest{main, {&x}};
    REQUIRE(join(forest, x) == machine);
    REQUIRE(forest.until([&] { return note_of(w, e) == 2 && note_of(w, f) == 3 && w.get<dv::SyncRate>(machine); }));
    // The main node lets the machine send every step again; several hash checks later both sides still hold the machine's last changes.
    w.remove<dv::SyncRate>(machine);
    forest.run(int(4 * dv::sync::Timing{}.summary_every));
    CHECK(note_of(*x.world, e) == 2);
    CHECK(note_of(*x.world, f) == 3);
    CHECK(note_of(w, e) == 2);
    CHECK(note_of(w, f) == 3);
}

} // namespace
} // namespace quic_test
#endif
