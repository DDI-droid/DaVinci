// Which board an iPad's saved world belongs to, on real stacks: a main node has one key for all its boards, so the join tells them apart.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::save::Saver;

constexpr uint64_t kBoard = 0xA11CE, kOther = 0xB0B;

// The main node with this board open; the key is the same whichever board it is.
Machine main_with(uint64_t board, const std::string& address = {}, std::unique_ptr<World> world = {}) {
    Start options;
    options.sync.board = board;
    if (!address.empty()) options.listen = address;
    options.world = std::move(world);
    return main_with_types(std::move(options));
}

dv::save::Loaded saved_world(const std::string& dir) {
    return dv::save::load(dir + "/world", [] { return test_world(900); });
}

// The iPad as its app starts it: on the world and session file it saved, naming the board they belong to.
Machine ipad(const std::string& dir, const Machine& main) {
    dv::save::Loaded saved = saved_world(dir);
    Start options;
    options.tune = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    options.sync.board = saved.board_id;
    options.sync.session_file = dir + "/session";
    options.world = std::move(saved.world);
    return joining("n7-pad", dv::MachineKind::IPad, main, std::move(options));
}

std::unique_ptr<Saver> saver_of(const Machine& pad, const std::string& dir) {
    return std::make_unique<Saver>(*pad.world, dir + "/world", pad.sync->board());
}

// The app closes: its network and sync first, then its save.
void quit(Machine& pad, std::unique_ptr<Saver>& saver) {
    const std::unique_ptr<World> world = pad.leave();
    saver.reset();
}

// Every note in the world, such as "1 2 3".
std::string notes(World& w) {
    std::vector<int32_t> values;
    w.query<const Note>().each([&](Id, const Note& n) { values.push_back(n.value); });
    std::sort(values.begin(), values.end());
    std::string out;
    for (const int32_t v : values) out += (out.empty() ? "" : " ") + std::to_string(v);
    return out;
}

bool heard(const std::vector<std::string>& reports, const char* text) {
    return std::any_of(reports.begin(), reports.end(), [&](const std::string& m) { return m.find(text) != std::string::npos; });
}

TEST_CASE("sync: an iPad whose world belongs to one board is turned away by the same main node with another board open, while it runs and after it starts again; nothing crosses either way, and its changes arrive once its own board is back") {
    ScratchDir board_dir, pad_dir;
    std::string address;
    Machine pad;
    std::unique_ptr<Saver> pad_saver;
    Id machine;
    {
        Machine main = main_with(kBoard);
        address = address_of(*main.stack);
        Saver saver(*main.world, board_dir.path, kBoard);
        pad = ipad(pad_dir.path, main);
        Forest forest{main, {&pad}};
        machine = join(forest, pad);
        pad_saver = saver_of(pad, pad_dir.path);
        make(*pad.world, machine, 1);
        REQUIRE(forest.until([&] { return notes(*main.world) == "1" && pad.sync->outbox() == 0; }));
        saver.flush();
    }
    // The main node is gone; the iPad works on.
    make(*pad.world, machine, 2);
    for (int i = 0; i < 10; ++i) {
        pad.world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(pad.sync->outbox() > 0);
    {
        Machine main = main_with(kOther, address);
        Id theirs;
        for (const bool again : {false, true}) {
            CAPTURE(again);
            if (again) {
                quit(pad, pad_saver);
                pad = ipad(pad_dir.path, main);
                pad_saver = saver_of(pad, pad_dir.path);
            }
            std::vector<std::string> reports;
            pad.world->on_error = [&](const std::string& m) { reports.push_back(m); };
            Forest forest{main, {&pad}};
            REQUIRE(forest.until([&] { return pad.sync->other_board() || main.sync->joined(forest.element(pad)); }, 4 * kJoinMs));
            CHECK(pad.sync->other_board() == kOther);
            CHECK(pad.sync->board() == kBoard);
            CHECK(heard(reports, "belongs to board a11ce, but the main node has board b0b open"));
            CHECK_FALSE(pad.sync->joined());
            CHECK_FALSE(main.sync->joined(forest.element(pad)));
            // Both sides change what they hold for this iPad.
            if (!theirs) theirs = make(*main.world, forest.element(pad), 9);
            make(*pad.world, machine, again ? 4 : 3);
            forest.run(50);
            CHECK(notes(*main.world) == "9");
            CHECK(notes(*pad.world) == (again ? "1 2 3 4" : "1 2 3"));
            CHECK(pad.sync->outbox() > 0);
            pad.world->on_error = {};
        }
    }

    dv::save::Loaded loaded = dv::save::load(board_dir.path);
    REQUIRE(loaded.world);
    REQUIRE(loaded.board_id == kBoard);
    Machine main = main_with(kBoard, address, std::move(loaded.world));
    Forest forest{main, {&pad}};
    REQUIRE(forest.until([&] { return pad.sync->joined() && main.sync->joined(machine) && notes(*main.world) == "1 2 3 4"; }, 4 * kJoinMs));
    CHECK(pad.sync->other_board() == 0);
    CHECK(notes(*pad.world) == "1 2 3 4");
    quit(pad, pad_saver);
}

TEST_CASE("sync: an iPad with no saved world joins and learns the board's id, and joins that board again from the world it saved under that id") {
    ScratchDir pad_dir;
    Machine main = main_with(kBoard);
    Id made;
    {
        Machine pad = ipad(pad_dir.path, main);
        CHECK(pad.sync->board() == 0);
        Forest forest{main, {&pad}};
        const Id machine = join(forest, pad);
        CHECK(pad.sync->board() == kBoard);
        CHECK(pad.sync->other_board() == 0);
        std::unique_ptr<Saver> saver = saver_of(pad, pad_dir.path);
        made = make(*pad.world, machine, 1);
        REQUIRE(forest.until([&] { return note_of(*main.world, made) == 1; }));
        forest.run(10);
        quit(pad, saver);
    }
    CHECK(saved_world(pad_dir.path).board_id == kBoard);
    Machine pad = ipad(pad_dir.path, main);
    CHECK(note_of(*pad.world, made) == 1);
    Forest forest{main, {&pad}};
    join(forest, pad);
    CHECK(pad.sync->board() == kBoard);
    CHECK(pad.sync->other_board() == 0);
    // Taken as the world it is: only what it missed comes.
    CHECK(pad.sync->caught_up());
    CHECK(notes(*pad.world) == "1");
}

TEST_CASE("sync: what an iPad makes after it starts again from its saved world, with its main node away, reaches the main node with its values once that is back") {
    ScratchDir board_dir, pad_dir;
    std::string address;
    Machine pad;
    std::unique_ptr<Saver> pad_saver;
    Id machine;
    {
        Machine main = main_with(kBoard);
        address = address_of(*main.stack);
        Saver saver(*main.world, board_dir.path, kBoard);
        pad = ipad(pad_dir.path, main);
        Forest forest{main, {&pad}};
        machine = join(forest, pad);
        pad_saver = saver_of(pad, pad_dir.path);
        make(*pad.world, machine, 1);
        REQUIRE(forest.until([&] { return notes(*main.world) == "1" && pad.sync->outbox() == 0; }));
        saver.flush();
        quit(pad, pad_saver);
        pad = ipad(pad_dir.path, main);
        pad_saver = saver_of(pad, pad_dir.path);
    }
    // No main node: the iPad has only what it saved.
    const dv::Store& s = pad.world->store();
    CHECK(s.to_wire(pad.world->type<Note>()) != dv::kNoType);
    const Id made = make(*pad.world, machine, 2);
    for (int i = 0; i < 10; ++i) {
        pad.world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    quit(pad, pad_saver);

    dv::save::Loaded loaded = dv::save::load(board_dir.path);
    REQUIRE(loaded.world);
    Machine main = main_with(kBoard, address, std::move(loaded.world));
    pad = ipad(pad_dir.path, main);
    pad_saver = saver_of(pad, pad_dir.path);
    CHECK(note_of(*pad.world, made) == 2);
    Forest forest{main, {&pad}};
    REQUIRE(forest.until([&] { return pad.sync->joined() && main.world->alive(made); }, 4 * kJoinMs));
    forest.run(int(4 * dv::sync::Timing{}.summary_every));
    CHECK(notes(*main.world) == "1 2");
    CHECK(notes(*pad.world) == "1 2");
    quit(pad, pad_saver);
}

} // namespace
} // namespace quic_test
