#include <doctest/doctest.h>
#include <signal.h>

#include <map>

#include "agent/turn_commands.hpp"
#include "agent_board.hpp"
#include "assets.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/payloads.hpp"
#include "red_png.hpp"
#include "slow_files.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace payloads_test {
struct Note {
    Hash128 text;
};
} // namespace payloads_test
DV_FIELDS(payloads_test::Note, text)

namespace {

using payloads_test::Note;

constexpr uint64_t kGrace = 600;

// What agents' code includes to read a board's text, ink and pictures.
const std::string kLibrary = std::string(kHeaders) +
                             "#include \"davinci/lib/ink.hpp\"\n#include \"davinci/lib/media.hpp\"\n#include \"davinci/lib/text.hpp\"\n"
                             "#include \"davinci/payloads.hpp\"\n";

std::string literal(Hash128 h) { return "dv::Hash128{" + std::to_string(h.lo) + "ull, " + std::to_string(h.hi) + "ull}"; }

// A system of agents' code whose body writes what it found to `r`, the StepRate of `into`.
std::string system_call(const std::string& name, Id into, const std::string& body) {
    return "dv::code_process::system(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(into) + "); " + body + " });\n";
}

void compile_and_step(AgentBoard& b, const std::string& calls) {
    const CompileResult r = b.compile(kLibrary + calls);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    for (int i = 0; i < 5; ++i) b.step();
}

// The board's world and the deferred world of agents' code over the same store, as the two processes hold them.
struct BothWorlds {
    std::unique_ptr<World> board = World::create(kNodeDevice, kTestReserve);
    World agents{&board->store()};
    TurnCommands commands{agents};

    void end_turn() {
        const CommandsApplied r = apply_commands(*board, commands.take());
        CHECK(r.error.empty());
        CHECK(r.refused == 0);
    }
};

// A payload kept outside the board's memory.
struct OnDisk {
    std::string text;
    Hash128 hash = content_hash(text.data(), text.size());
    int asked = 0;

    // Answers as the board's payload files do, counting how often it is asked.
    std::function<bool(Hash128, std::vector<std::byte>&)> files() {
        return [this](Hash128 h, std::vector<std::byte>& out) {
            ++asked;
            const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
            if (h == hash) out.assign(bytes, bytes + text.size());
            return h == hash;
        };
    }
};

} // namespace

TEST_CASE("payloads in agents' code: the words of a text, the samples of a Pencil stroke and the size of a picture read as in the library") {
    AgentBoard b;
    REQUIRE(b.attach());
    World& w = *b.world;
    const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    const Id words = text::create(w, "hello from the board", text::add_font(w, font.data(), font.size()), text::Style{}, Placement{}, b.root);
    ink::Pen pencil;
    pencil.tilt = true;
    std::vector<ink::Sample> line;
    for (int i = 0; i < 40; ++i) line.push_back({float(i) * 3, float(i % 7), 0.5f, float(i) * 4, 0.9f, 0.3f});
    const Id stroke = ink::create(w, line, ink::Brush{}, pencil, Placement{}, b.root);
    const Id picture = image::create(w, kRedPng, sizeof(kRedPng), Placement{}, b.root);
    const Id sized = w.create(b.root);
    w.set(sized, StepRate{0});

    compile_and_step(b, system_call("words", b.counted, "r->hz = dv::text::get_text(w, " + id_of(words) + ") == \"hello from the board\";") +
                            system_call("samples", b.other, "r->hz = float(dv::ink::samples(w, " + id_of(stroke) + ").size());") +
                            system_call("size", sized,
                                        "std::vector<uint8_t> pixels; uint32_t wide = 0, high = 0;"
                                        "const auto* file = w.payloads().fetch(w.get<dv::image::Image>(" +
                                            id_of(picture) +
                                            ")->encoded);"
                                            "if (file && dv::image::decode_rgba(*file, pixels, wide, high)) r->hz = float(wide * 10 + high);"));
    CHECK(b.count() == 1);
    CHECK(b.count(b.other) == float(line.size()));
    CHECK(b.count(sized) == 43);
}

TEST_CASE("payloads in agents' code: what a system puts it reads at once, and the next system reads it in the same step") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string said = "const std::string said = \"said in step \" + std::to_string(w.step_number());";
    compile_and_step(b, system_call("says", b.counted, said + "const dv::Hash128 h = w.payloads().put(said.data(), said.size(), w.step_number());"
                                                              "if (w.payloads().fetch(h)) r->hz = float(w.step_number());") +
                            system_call("hears", b.other, said + "if (w.payloads().fetch(dv::content_hash(said.data(), said.size()))) r->hz = float(w.step_number());"));
    CHECK(b.count() > 0);
    CHECK(b.count(b.other) == b.count());
}

TEST_CASE("payloads in agents' code: one that is only on disk after a restart is not here at first, and is some steps later") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Hash128 file = b.world->get<image::Image>(image::create(*b.world, kRedPng, sizeof(kRedPng), Placement{}, b.root))->encoded;
    b.step();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    REQUIRE_FALSE(b.world->payloads().has(file));

    compile_and_step(b, system_call("waits", b.counted,
                                    "static int missed = 0; if (!w.payloads().fetch(" + literal(file) + ")) ++missed; else if (!r->hz) r->hz = float(1000 + missed);"));
    CHECK(b.count() > 1000);
}

TEST_CASE("payloads in agents' code: code that runs once and misses some is told how many and to run again, and then has them") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    std::vector<Hash128> kept;
    for (unsigned char number = 0; number < 3; ++number) {
        std::vector<unsigned char> png(std::begin(kRedPng), std::end(kRedPng));
        png.push_back(number);
        kept.push_back(b.world->get<image::Image>(image::create(*b.world, png.data(), png.size(), Placement{}, b.root))->encoded);
    }
    b.step();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());

    std::string reads = "dv::code_process::once([](dv::World& w) { int here = 0; for (dv::Hash128 h : {" + literal(kept[0]) + ", " + literal(kept[1]) + ", " +
                        literal(kept[2]) + "}) here += w.payloads().fetch(h) != nullptr; dv::code_process::print(std::to_string(here) + \" here\"); });\n";
    const std::string source = kLibrary + "#include <string>\n" + reads;
    const CompileResult missed = b.compile(source);
    REQUIRE_MESSAGE(missed.ok, missed.diagnostics);
    CHECK(missed.output == "0 here\n3 payloads it read weren't there yet and will be in some steps: run it again\n");
    REQUIRE(b.step_until([&] { return std::all_of(kept.begin(), kept.end(), [&](Hash128 h) { return b.world->payloads().has(h); }); }));
    const CompileResult again = b.compile(source);
    CHECK(again.output == "3 here");
}

TEST_CASE("payloads in agents' code: what a turn missed is read together and beside the steps") {
    constexpr int kMissed = 12;
    constexpr double kLongStep = 100;
    std::map<uint64_t, std::string> texts;
    std::string reads;
    std::vector<Hash128> asked;
    for (int i = 0; i < kMissed; ++i) {
        const std::string text = "kept on disk " + std::to_string(i);
        asked.push_back(content_hash(text.data(), text.size()));
        texts[asked.back().lo] = text;
        reads += "here += w.payloads().fetch(" + literal(asked.back()) + ") != nullptr;";
    }
    SlowFiles files(
        [&](Hash128 h, std::vector<std::byte>& out) {
            const std::string& text = texts.at(h.lo);
            out.assign(reinterpret_cast<const std::byte*>(text.data()), reinterpret_cast<const std::byte*>(text.data()) + text.size());
            return true;
        },
        std::chrono::milliseconds(200));
    AgentBoard b;
    b.world->payloads().backing = files.reader();
    REQUIRE(b.attach());
    const CompileResult r = b.compile(kLibrary + system_call("reads", b.counted, "if (w.get<dv::StepRate>(" + id_of(b.other) + ")->hz) { int here = 0; " + reads + "r->hz = float(here); }"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    b.world->set(b.other, StepRate{1});
    Longest steps;
    const auto began = std::chrono::steady_clock::now();
    while (b.count() < kMissed && std::chrono::steady_clock::now() - began < kPatience) steps.of([&] { b.step(); });
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    MESSAGE("all " << kMissed << " there after " << took << " ms, longest step " << steps.ms << " ms");
    CHECK(b.count() == kMissed);
    CHECK(took < kMissed * 200);
    CHECK(steps.ms < kLongStep);
    CHECK(files.by_the_steps == 0);
    CHECK(files.read().size() == kMissed);
}

TEST_CASE("payloads in agents' code: one that nothing named for 600 steps is gone in both processes, and the board has its memory back") {
    AgentBoard b;
    REQUIRE(b.attach());
    constexpr size_t kBig = size_t(20) << 20, kSlack = size_t(1) << 20;
    const std::vector<std::byte> bytes(kBig, std::byte{7});
    const Hash128 h = content_hash(bytes.data(), bytes.size());
    compile_and_step(b, system_call("sizes", b.counted, "const auto* d = w.payloads().fetch(" + literal(h) + "); r->hz = d ? float(d->size()) : -1;"));
    CHECK(b.count() == -1);

    const Arena& memory = b.shared->arena();
    const size_t before = memory.used();
    const uint64_t put_at = b.world->step_number();
    b.world->payloads().put(bytes.data(), bytes.size(), put_at);
    CHECK(memory.used() >= before + kBig);
    b.step();
    CHECK(b.count() == float(kBig));
    b.world->payloads().sweep(put_at + kGrace - 1, kGrace);
    CHECK(b.world->payloads().has(h));
    b.world->payloads().sweep(put_at + kGrace, kGrace);
    CHECK_FALSE(b.world->payloads().has(h));
    b.step();
    CHECK(b.count() == -1);
    CHECK(b.step_until([&] { return memory.used() < before + kSlack; }));
}

TEST_CASE("payloads in agents' code: a share its process still holds when it is killed keeps nothing of the board") {
    AgentBoard b;
    REQUIRE(b.attach());
    constexpr size_t kBig = size_t(4) << 20, kSlack = size_t(1) << 20;
    const std::vector<std::byte> bytes(kBig, std::byte{7});
    const size_t before = b.shared->arena().used();
    const uint64_t put_at = b.world->step_number();
    const Hash128 h = b.world->payloads().put(bytes.data(), bytes.size(), put_at);
    compile_and_step(b, system_call("keeps", b.counted, "static const auto kept = w.payloads().share(" + literal(h) + "); r->hz = kept ? float(kept->size()) : -1;"));
    CHECK(b.count() == float(kBig));

    kill(b.code_process_controller->host().pid(), SIGKILL);
    b.code_process_controller.reset();
    b.world->payloads().sweep(put_at + kGrace, kGrace);
    CHECK_FALSE(b.world->payloads().has(h));
    CHECK(b.step_until([&] { return b.shared->arena().used() < before + kSlack; }));
}

TEST_CASE("payloads in agents' code: one that is not here is asked for once a turn, and is here in the next") {
    BothWorlds p;
    OnDisk kept{"kept on disk"};
    p.board->payloads().backing = kept.files();
    CHECK_FALSE(p.agents.payloads().fetch(kept.hash));
    CHECK_FALSE(p.agents.payloads().fetch(kept.hash));
    CHECK(kept.asked == 0);
    p.end_turn();
    CHECK(kept.asked == 1);
    const auto* here = p.agents.payloads().fetch(kept.hash);
    REQUIRE(here);
    CHECK(here == p.board->payloads().get(kept.hash));
    CHECK(p.commands.take().empty());
}

TEST_CASE("payloads in agents' code: held asks only what this machine keeps, and fetch then asks the peers") {
    BothWorlds p;
    OnDisk kept{"kept on this machine"}, elsewhere{"kept by a peer"};
    std::vector<Hash128> asked;
    p.board->payloads().backing = kept.files();
    p.board->payloads().ask_peers = [&](Hash128 h) { asked.push_back(h); };
    CHECK_FALSE(p.agents.payloads().held(kept.hash));
    CHECK_FALSE(p.agents.payloads().held(elsewhere.hash));
    p.end_turn();
    CHECK(p.agents.payloads().held(kept.hash));
    CHECK_FALSE(p.agents.payloads().held(elsewhere.hash));
    CHECK(asked.empty());
    p.end_turn();
    CHECK(p.agents.payloads().fetch(kept.hash));
    CHECK_FALSE(p.agents.payloads().fetch(elsewhere.hash));
    p.end_turn();
    CHECK((asked == std::vector<Hash128>{elsewhere.hash}));
}

TEST_CASE("payloads in agents' code: bytes the board has are not sent to it again, and putting them keeps them") {
    BothWorlds p;
    const std::string text = "the board has these";
    const Hash128 h = p.board->payloads().put(text.data(), text.size(), p.board->step_number());
    const uint64_t first = p.board->step_number();
    for (int i = 0; i < 5; ++i) p.board->step();
    CHECK(p.agents.payloads().put(text.data(), text.size()) == h);
    CHECK(p.commands.take().empty());
    p.board->payloads().sweep(first + kGrace, kGrace);
    CHECK(p.board->payloads().has(h));
    p.board->payloads().sweep(p.board->step_number() + kGrace, kGrace);
    CHECK_FALSE(p.board->payloads().has(h));
}

TEST_CASE("payloads in agents' code: while the newest version is on its way, the one before it is found as on the board") {
    BothWorlds p;
    const std::string first = "first version", second = "second version";
    const Hash128 newest = content_hash(second.data(), second.size());
    const Id e = p.board->create();
    const Hash128 before = p.board->payloads().put(first.data(), first.size(), p.board->step_number());
    p.board->set(e, Note{before});
    p.board->step();
    p.board->set(e, Note{newest});
    p.board->step();
    Hash128 on_board, in_agents;
    REQUIRE(p.board->payloads().newest_held(newest, p.board->step_number(), false, on_board));
    CHECK(p.agents.payloads().newest_held(newest, p.agents.step_number(), false, in_agents));
    CHECK(in_agents == before);
    CHECK(in_agents == on_board);
    CHECK(p.agents.payloads().previous(newest) == before);
}
