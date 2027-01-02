#include <signal.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "agent_board.hpp"
#include "davinci/payloads.hpp"

using namespace agent_board;
using Json = nlohmann::json;

namespace {

// A main node on which the user has Claude Code, here the stand-in with these turns to play.
struct SignedIn {
    ScratchDir home;
    std::vector<std::pair<std::string, std::optional<std::string>>> before;

    explicit SignedIn(const Json& script) {
        std::filesystem::create_directories(home.path + "/.local/bin");
        std::filesystem::create_symlink(DV_CLAUDE_STAND_IN, home.path + "/.local/bin/claude");
        std::ofstream(home.path + "/script") << script.dump();
        set("HOME", home.path);
        set("DV_MODEL_PROVIDER", "claude-code");
        set("DV_MODEL_TOOLS", R"([{"name":"look","description":"Look at a thing.","input_schema":{"type":"object"}}])");
    }
    ~SignedIn() {
        for (const auto& [name, value] : before) value ? setenv(name.c_str(), value->c_str(), 1) : unsetenv(name.c_str());
    }
    void set(const std::string& name, const std::string& value) {
        const char* const old = std::getenv(name.c_str());
        before.emplace_back(name, old ? std::optional<std::string>(old) : std::nullopt);
        setenv(name.c_str(), value.c_str(), 1);
    }
    std::vector<Json> starts() const {
        std::vector<Json> result;
        std::ifstream in(home.path + "/starts");
        for (std::string line; std::getline(in, line);) result.push_back(Json::parse(line));
        return result;
    }
};

// All that an agent's history has of a kind, oldest first, and its last call.
std::pair<std::string, uint64_t> said(World& w, Id agent, agents::Kind kind) {
    const agents::History* const history = w.get<agents::History>(agent);
    std::pair<std::string, uint64_t> result;
    Payloads::For needed(w.payloads(), agent);
    for (Id next = history ? history->last : Id{}; next;) {
        const agents::Entry* const entry = w.get<agents::Entry>(next);
        if (!entry) break;
        next = entry->previous;
        if (entry->kind != uint8_t(kind)) continue;
        if (!result.second) result.second = entry->call;
        if (const PayloadBytes* bytes = w.payloads().fetch(entry->text, w.step_number()); bytes && !bytes->empty())
            result.first.insert(0, reinterpret_cast<const char*>(bytes->data()), bytes->size());
    }
    return result;
}

} // namespace

TEST_CASE("claude code: a board's agent works on it in the board's folder, and goes on after a restart") {
    const SignedIn node(Json::array({Json::array({{{"call", Json::array({{{"name", "look"}, {"arguments", {{"at", "the left"}}}}})}}, {{"say", "A tree."}}}), Json::array({{{"say", "Still a tree."}}})}));
    AgentBoard b;
    REQUIRE(b.attach());
    Id agent;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    const auto of = [&](agents::Kind kind) { return said(*b.world, agent, kind); };

    REQUIRE(agents::send(*b.world, agent, b.counted, "What is on the left?"));
    REQUIRE(b.step_until([&] { return of(agents::Kind::Tool).second != 0; }));
    CHECK(Json::parse(of(agents::Kind::Tool).first) == Json{{"name", "look"}, {"arguments", {{"at", "the left"}}}});
    REQUIRE(agents::send(*b.world, agent, b.other, "a tree", of(agents::Kind::Tool).second, uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] { return of(agents::Kind::Answer).first == "A tree."; }));
    REQUIRE(b.step_until([&] { const auto* history = b.world->get<agents::History>(agent); return history->answered == history->input; }));
    REQUIRE(node.starts().size() == 1);
    CHECK(std::filesystem::equivalent(node.starts()[0].at("folder").get<std::string>(), b.dir.path));

    const pid_t pid = node.starts()[0].at("pid").get<pid_t>();
    b.code_process_controller.reset();
    b.open();
    REQUIRE(b.attach());
    CHECK(b.step_until([&] { return kill(pid, 0) != 0; }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "And now?"));
    REQUIRE(b.step_until([&] { return of(agents::Kind::Answer).first == "A tree.Still a tree."; }));
    CHECK(of(agents::Kind::Error).first.empty());
    REQUIRE(node.starts().size() == 2);
    CHECK(node.starts()[1].at("arguments").dump().find("\"--resume\",\"session-" + std::to_string(pid) + "\"") != std::string::npos);
}
