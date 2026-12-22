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

// The network's times as the app and the node have them, not the tests' shorter ones.
void as_shipped(QuicConfig& config) {
    const QuicConfig shipped;
    config.handshake_timeout_ms = shipped.handshake_timeout_ms;
    config.idle_timeout_ms = shipped.idle_timeout_ms;
    config.reconnect_min_ms = shipped.reconnect_min_ms;
    config.reconnect_max_ms = shipped.reconnect_max_ms;
}

// The main node with this board open; the key is the same whichever board it is.
Machine main_with(uint64_t board, const std::string& address = {}, std::unique_ptr<World> world = {}) {
    Start options;
    options.tune = as_shipped;
    options.sync.board = board;
    if (!address.empty()) options.listen = address;
    options.world = std::move(world);
    return main_with_types(std::move(options));
}

dv::save::Loaded saved_world(const std::string& dir) {
    return dv::save::load(dir + "/world", [] { return test_world(900); });
}

// The iPad as its app starts it: on the world and session file it saved, naming the board they belong to, or the one it opens a new folder for.
Machine ipad(const std::string& dir, const Machine& main, uint64_t board = 0) {
    dv::save::Loaded saved = saved_world(dir);
    Start options;
    options.tune = as_shipped;
    options.sync.board = board ? board : saved.board_id;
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

int64_t ms_since(std::chrono::steady_clock::time_point began) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
}

// How long the machine's world goes on showing its link to the peer as up.
int64_t ms_still_up(World& w, Id machine, Id peer) {
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(wait_until(
        [&] {
            w.step();
            return !up(w, machine, peer);
        },
        60000));
    return ms_since(began);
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

TEST_CASE("sync: a new iPad asks which board is open before it has a folder, then opens a folder for that board and joins from it, that time and the next") {
    Machine main = main_with(kBoard);
    uint64_t board = 0;
    {
        Machine asking = joining("n7-pad", dv::MachineKind::IPad, main);
        Forest forest{main, {&asking}};
        REQUIRE(forest.until([&] { return asking.sync->board() != 0; }));
        board = asking.sync->board();
    }
    REQUIRE(board == kBoard);
    ScratchDir folder;
    Id made;
    {
        Machine pad = ipad(folder.path, main, board);
        std::unique_ptr<Saver> saver = saver_of(pad, folder.path);
        Forest forest{main, {&pad}};
        const Id machine = join(forest, pad);
        CHECK(pad.sync->board() == kBoard);
        made = make(*pad.world, machine, 1);
        REQUIRE(forest.until([&] { return note_of(*main.world, made) == 1; }));
        forest.run(10);
        quit(pad, saver);
    }
    CHECK(saved_world(folder.path).board_id == kBoard);
    Machine pad = ipad(folder.path, main);
    CHECK(note_of(*pad.world, made) == 1);
    Forest forest{main, {&pad}};
    join(forest, pad);
    CHECK(pad.sync->other_board() == 0);
    CHECK(pad.sync->caught_up());
    CHECK(notes(*main.world) == "1");
}

TEST_CASE("sync: a main node that stops tells its iPad at once, which soon finds the board that opens in its place; an iPad that stops tells the main node") {
    ScratchDir dir;
    Machine main = main_with(kBoard);
    const std::string address = address_of(*main.stack);
    Machine pad = ipad(dir.path, main);
    Id machine;
    {
        Forest forest{main, {&pad}};
        machine = join(forest, pad);
    }
    const auto stopping = std::chrono::steady_clock::now();
    main.stop();
    const int64_t stopped = ms_since(stopping);
    const int64_t pad_heard = ms_still_up(*pad.world, machine, kMainMachine);

    main = main_with(kOther, address);
    Forest forest{main, {&pad}};
    const auto opened = std::chrono::steady_clock::now();
    REQUIRE(forest.until([&] { return pad.sync->other_board() != 0; }));
    const int64_t found = ms_since(opened);
    CHECK(pad.sync->other_board() == kOther);

    const Id element = forest.element(pad);
    REQUIRE(up(*main.world, kMainMachine, element));
    pad.stop();
    const int64_t main_heard = ms_still_up(*main.world, kMainMachine, element);
    MESSAGE("the main node took " << stopped << " ms to stop; the iPad's link was down " << pad_heard << " ms later, and it found the other board " << found
                                  << " ms after that opened; the main node's link to the iPad was down " << main_heard << " ms after the iPad stopped");
    CHECK(pad_heard < 1000 * kSlowdown);
    CHECK(found < 5000 * kSlowdown);
    CHECK(main_heard < 1000 * kSlowdown);
}

TEST_CASE("sync: before its welcome an iPad takes nothing from the main node: another board's component numbers and changes are left, and nothing is reported of them") {
    using dv::sync::Msg;
    ScratchDir dir;
    Machine main = main_with(kOther);
    Machine pad = ipad(dir.path, main, kBoard);
    Forest forest{main, {&pad}};
    REQUIRE(forest.until([&] { return pad.sync->other_board() == kOther; }));
    std::vector<std::string> reports;
    pad.world->on_error = [&](const std::string& m) { reports.push_back(m); };

    World& w = *main.world;
    dv::sync::FrameWriter f;
    f.begin(Msg::TypeDef);
    dv::sync::write_typedef(w.store(), w.type<Note>(), f.w);
    f.end();
    f.begin(Msg::Destroy);
    f.w.id(kMainMachine);
    f.end();
    const LinkId link = main.network->link_of(machines::end_to(w, kMainMachine, forest.element(pad)));
    send_raw(forest, main, link, dv::sync::kStepChannel, std::move(f.w.buf()));
    REQUIRE(forest.until([&] {
        const auto stats = main.stack->link_stats(link);
        return stats && stats->held_records == 0;
    }));
    forest.run(20);
    CHECK(pad.world->store().to_wire(pad.world->type<Note>()) == dv::kNoType);
    CHECK_FALSE(heard(reports, "outside a step"));
}

TEST_CASE("sync: an iPad that knows two addresses of its main node, one of them dead, finds the board it opens next at the live one within two seconds, also after a long time away") {
    for (const int away_ms : {0, int(QuicConfig{}.handshake_timeout_ms) + 2000}) {
        CAPTURE(away_ms);
        Machine main = main_with(kBoard);
        const std::string address = address_of(*main.stack);
        UdpRelay dead(address);
        dead.block(true);
        Start options;
        options.tune = [](QuicConfig& config) {
            as_shipped(config);
            config.listen.clear();
        };
        Machine pad = joining("n7-pad", dv::MachineKind::IPad, main, std::move(options));
        Id machine;
        {
            Forest forest{main, {&pad}};
            machine = join(forest, pad);
            REQUIRE(pad.network->set_main_endpoint(dead.address() + "#" + main.stack->key()));
            forest.run(10);
        }
        main.stop();
        ms_still_up(*pad.world, machine, kMainMachine);
        for (const auto left = std::chrono::steady_clock::now(); ms_since(left) < away_ms; std::this_thread::sleep_for(std::chrono::milliseconds(1))) pad.world->step();

        main = main_with(kOther, address);
        Forest forest{main, {&pad}};
        const auto opened = std::chrono::steady_clock::now();
        REQUIRE(forest.until([&] { return pad.sync->other_board() != 0; }));
        const int64_t found = ms_since(opened);
        MESSAGE("the main node was away for " << away_ms << " ms; the iPad found the other board " << found << " ms after that opened");
        CHECK(pad.sync->other_board() == kOther);
        CHECK(found < 2000 * kSlowdown);
    }
}

} // namespace
} // namespace quic_test
