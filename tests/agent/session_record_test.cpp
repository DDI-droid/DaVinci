#include <doctest/doctest.h>
#include <unistd.h>

#include <filesystem>

#include "agent/session_record.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

constexpr uint64_t kBoardId = 0xB0A2D;

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dv-session-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

const std::vector<std::byte>& snippets_payload(World& w) {
    const AgentSession* a = nullptr;
    w.query<const AgentSession>().each([&](Handle, const AgentSession& s) { a = &s; });
    REQUIRE(a);
    const std::vector<std::byte>* b = w.payloads().get(a->snippets);
    REQUIRE(b);
    return *b;
}

} // namespace

TEST_CASE("session: kept on a node-owned element under the board element, saved and never synced") {
    auto w = World::create(0);
    board::Library lib(*w);
    Id root = lib.open();
    SessionRecord record(*w, root);
    CHECK(record.read() == SessionState{});

    SessionState s{{"struct Velocity { float x, y; };\n", "extern \"C\" int f() { return 1; }\n"}, {77}};
    record.write(s);
    CHECK(record.read() == s);

    Id holder;
    w->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    CHECK(w->parent(holder) == root);
    CHECK(w->owner(holder) == 0);
    uint32_t flags = w->store().type(w->type<AgentSession>()).flags;
    CHECK((flags & kTypeNoSync));
    CHECK_FALSE((flags & kTypeNoSave));

    // A second write keeps the one element.
    record.write(SessionState{{"int a = 1;\n"}, {}});
    size_t holders = 0;
    w->query<const AgentSession>().each([&](Handle, const AgentSession&) { ++holders; });
    CHECK(holders == 1);
    CHECK(record.read() == SessionState{{"int a = 1;\n"}, {}});
}

TEST_CASE("session: an iPad is never sent its element, not even that it exists, though the board around it syncs") {
    sync::Timing timing{60, 2, 2};
    auto node = World::create(0);
    board::Library lib(*node);
    Id root = lib.open();
    SessionRecord record(*node, root);
    record.write(SessionState{{"int a = 1;
"}, {}});
    Id holder;
    node->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    Id plain = node->create(root);
    node->set(plain, Placement{});

    sync::Server server(*node, 21, timing);
    auto pad = World::create(0);
    sync::Client client(*pad, 211, timing);
    auto [x, y] = sync::loop_pair();
    server.attach(std::move(x));
    client.connect(std::move(y));
    for (int k = 0; k < 30; ++k) node->step(), pad->step();
    REQUIRE(pad->alive(plain));
    CHECK_FALSE(pad->alive(holder));

    // Nor after it changes.
    record.write(SessionState{{"int a = 1;
", "int b = 2;
"}, {7}});
    for (int k = 0; k < 30; ++k) node->step(), pad->step();
    CHECK_FALSE(pad->alive(holder));
    CHECK(record.read() == SessionState{{"int a = 1;
", "int b = 2;
"}, {7}});
}

TEST_CASE("session: a new snippet only appends to the snippets payload, so the old bytes stay its prefix") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    SessionState s{{"int a = 1;\n", "int b = 2;\n"}, {}};
    record.write(s);
    std::vector<std::byte> before = snippets_payload(*w);
    s.snippets.push_back("int c = 3;\n");
    record.write(s);
    const std::vector<std::byte>& after = snippets_payload(*w);
    REQUIRE(after.size() > before.size());
    CHECK(std::equal(before.begin(), before.end(), after.begin()));
}

TEST_CASE("session: saved with the board and read back after the board loads, on the real saver") {
    TempDir dir;
    SessionState s{{"struct Ball { double r; };\n", "extern \"C\" int g() { return 2; }\n"}, {5, 9}};
    {
        auto w = World::create(0);
        board::Library lib(*w);
        Id root = lib.open();
        save::Saver saver(*w, dir.path, kBoardId);
        SessionRecord(*w, root).write(s);
        w->step();
        w->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    World& w = *loaded.world;
    w.payloads().backing = save::payload_reader(dir.path);
    board::Library lib(w);
    Id root = lib.open();
    CHECK(SessionRecord(w, root).read() == s);
}
