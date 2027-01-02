#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "agent/model.hpp"
#include "scratch_dir.hpp"

extern char** environ;

using namespace dv::agents;
using namespace std::chrono_literals;

namespace {

using Json = nlohmann::json;

constexpr const char* kKey = "a-key-that-stays-here";
constexpr const char* kTools = R"([{"name":"look","description":"Look at a thing.","input_schema":{"type":"object","properties":{"at":{"type":"string"}}}}])";

bool within(std::chrono::seconds time, const std::function<bool()>& done) {
    const auto end = std::chrono::steady_clock::now() + time;
    while (!done() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(2ms);
    return done();
}

// A main node whose Claude Code is the stand-in, with these turns to play.
struct Machine {
    ScratchDir scratch;
    std::map<std::string, std::optional<std::string>> before;

    explicit Machine(const Json& script) {
        std::filesystem::create_directories(scratch.path + "/bin");
        std::filesystem::create_directories(board());
        std::filesystem::create_symlink(DV_CLAUDE_STAND_IN, scratch.path + "/bin/claude");
        std::ofstream(scratch.path + "/script") << script.dump();
        set("HOME", scratch.path);
        set("PATH", scratch.path + "/bin");
        for (const char* name : {"ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "CLAUDE_CODE_OAUTH_TOKEN", "DV_CLAUDE_KEY_FILE", "OPENAI_API_KEY"}) set(name, kKey);
    }
    ~Machine() {
        for (const auto& [name, value] : before) value ? setenv(name.c_str(), value->c_str(), 1) : unsetenv(name.c_str());
    }
    void set(const std::string& name, const std::string& value) {
        const char* const old = std::getenv(name.c_str());
        before.emplace(name, old ? std::optional<std::string>(old) : std::nullopt);
        setenv(name.c_str(), value.c_str(), 1);
    }
    std::string board() const { return scratch.path + "/board"; }
    // What the stand-in noted, a line each.
    std::vector<Json> noted(const std::string& file) const {
        std::vector<Json> result;
        std::ifstream in(scratch.path + "/" + file);
        for (std::string line; std::getline(in, line);)
            if (Json one = Json::parse(line, nullptr, false); !one.is_discarded()) result.push_back(std::move(one));
        return result;
    }
    std::string told(size_t index) const {
        std::string text;
        for (const Json& block : noted("told").at(index).at("message").at("content")) text += block.value("text", std::string{});
        return text;
    }
};

ModelSettings settings() {
    ModelSettings result;
    result.provider = "claude-code";
    result.instructions = "You work on this board.";
    result.tools_json = kTools;
    return result;
}

std::unique_ptr<Model> model_in(const std::string& folder, const ModelSettings& chosen) {
    auto routes = std::make_shared<ModelRoutes>();
    routes->folder = folder;
    return model_factory({}, routes)(encode_model_settings(chosen));
}

struct Answer {
    std::string text, reasoning;
    std::vector<std::string> pieces, errors;
    std::vector<Json> tools;
    std::vector<uint64_t> calls;
    dv::agents::ModelUsage usage;
};

// Keeps the history as the agents' loop does.
struct Agent {
    std::unique_ptr<Model> model;
    std::vector<Line> history;
    uint64_t token = 0;

    explicit Agent(const Machine& machine, const ModelSettings& chosen = settings()) : model(model_in(machine.board(), chosen)) { REQUIRE(model); }

    void add(Kind kind, const std::string& text, uint64_t call = 0, const ProviderState& state = {}) {
        Line line;
        line.kind = uint8_t(kind);
        line.text = text;
        line.call = call;
        line.state = state;
        history.push_back(std::move(line));
    }
    uint64_t start() {
        ModelRequest request;
        request.entries = history;
        const uint64_t id = model->start(request);
        REQUIRE(id);
        return id;
    }
    void take(Answer& answer) {
        for (const ModelEvent& event : model->poll()) {
            const ModelPiece& piece = event.piece;
            uint64_t call = 0;
            if (piece.kind == ModelEventKind::Text) { answer.text += piece.text; answer.pieces.push_back(piece.text); add(Kind::Answer, piece.text, 0, piece.state); }
            if (piece.kind == ModelEventKind::Reasoning) { answer.reasoning += piece.text; add(Kind::Reasoning, piece.text, 0, piece.state); }
            if (piece.kind == ModelEventKind::Error) { answer.errors.push_back(piece.text); add(Kind::Error, piece.text); }
            if (piece.kind == ModelEventKind::End) { answer.usage = event.usage; add(Kind::End, "", 0, piece.state); }
            if (piece.kind == ModelEventKind::Tool) {
                call = ++token;
                answer.tools.push_back(Json::parse(piece.text));
                answer.calls.push_back(call);
                add(Kind::Tool, piece.text, call, piece.state);
            }
        }
    }
    Answer finish() {
        Answer answer;
        REQUIRE(within(30s, [&] { take(answer); return !model->active(); }));
        return answer;
    }
    Answer ask(const std::string& message) {
        add(Kind::Message, message);
        start();
        return finish();
    }
    Answer go_on() {
        start();
        return finish();
    }
};

Json call(const std::string& at) { return {{"name", "look"}, {"arguments", {{"at", at}}}}; }
Json turns(std::vector<Json> all) { return Json(std::move(all)); }

bool runs(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    std::string stat;
    return std::getline(in, stat) && stat.substr(stat.rfind(')') + 2, 1) != "Z";
}

bool has(const Json& arguments, const std::string& one, const std::optional<std::string>& next = {}) {
    for (size_t i = 0; i < arguments.size(); ++i)
        if (arguments[i] == one) return !next || (i + 1 < arguments.size() && arguments[i + 1] == *next);
    return false;
}

} // namespace

TEST_CASE("claude code: words come as they stream, and one process goes on with the conversation") {
    Machine machine(turns({Json::array({{{"say", "Hello from the plan."}}}), Json::array({{{"say", "And again."}}})}));
    Agent agent(machine);
    const Answer first = agent.ask("Say hello.");
    CHECK(first.errors.empty());
    CHECK(first.text == "Hello from the plan.");
    CHECK(first.pieces.size() == 3);
    CHECK(first.reasoning == "A short thought.");
    CHECK(first.usage.available);
    CHECK(first.usage.fresh == 10);
    CHECK(first.usage.cached == 200);
    CHECK(first.usage.output == 7);
    CHECK(agent.ask("Once more.").text == "And again.");
    CHECK(machine.told(0) == "Say hello.");
    CHECK(machine.told(1) == "Once more.");
    CHECK(machine.noted("starts").size() == 1);
}

TEST_CASE("claude code: it starts clean, in the board's folder, and without any key") {
    Machine machine(turns({Json::array({{{"say", "Here."}}})}));
    ModelSettings chosen = settings();
    chosen.effort = "high";
    Agent agent(machine, chosen);
    REQUIRE(agent.ask("Where are you?").errors.empty());
    const Json start = machine.noted("starts").at(0);
    CHECK(std::filesystem::equivalent(start.at("folder").get<std::string>(), machine.board()));
    const Json& arguments = start.at("arguments");
    for (const char* flag : {"-p", "--verbose", "--include-partial-messages", "--strict-mcp-config", "--disable-slash-commands", "--setting-sources=", "--system-prompt=You work on this board."}) {
        CAPTURE(flag);
        CHECK(has(arguments, flag));
    }
    CHECK(has(arguments, "--input-format", "stream-json"));
    CHECK(has(arguments, "--output-format", "stream-json"));
    CHECK(has(arguments, "--tools", ""));
    CHECK(has(arguments, "--allowedTools", "mcp__davinci__*"));
    CHECK(has(arguments, "--model", "claude-opus-5-6"));
    CHECK(has(arguments, "--effort", "high"));
    CHECK_FALSE(has(arguments, "--bare"));
    CHECK_FALSE(has(arguments, "--resume"));
    CHECK(start.dump().find(kKey) == std::string::npos);
    const Json& environment = start.at("environment");
    CHECK(has(environment, "HOME=" + machine.scratch.path));
    CHECK(has(environment, "CLAUDE_CODE_DISABLE_CLAUDE_MDS=1"));
    CHECK(has(environment, "CLAUDE_CODE_DISABLE_AUTO_MEMORY=1"));
    const Json& tool = machine.noted("listed").at(0).at("tools").at(0);
    CHECK(tool.at("name") == "look");
    CHECK(tool.at("inputSchema") == Json::parse(kTools)[0]["input_schema"]);
}

TEST_CASE("claude code: two tool calls side by side get their own results from DaVinci's loop") {
    Json step = {{"call", Json::array({call("the left"), call("the right")})}};
    SUBCASE("Claude Code asks for both at once") {}
    SUBCASE("Claude Code asks for one after the other") { step["one_by_one"] = true; }
    Machine machine(turns({Json::array({step, {{"say", "Both are there."}}})}));
    Agent agent(machine);
    const Answer asked = agent.ask("Look at both.");
    CHECK(asked.errors.empty());
    REQUIRE(asked.tools.size() == 2);
    CHECK(asked.tools[0] == call("the left"));
    CHECK(asked.tools[1] == call("the right"));
    CHECK(asked.usage.available);
    CHECK(machine.noted("results").empty());
    agent.add(Kind::Result, "a tree", asked.calls[1]);
    agent.add(Kind::Result, "a house", asked.calls[0]);
    const Answer answer = agent.go_on();
    CHECK(answer.errors.empty());
    CHECK(answer.text == "Both are there.");
    std::map<std::string, std::string> results;
    for (const Json& one : machine.noted("results")) results[one["arguments"]["at"]] = one["text"];
    CHECK(results == std::map<std::string, std::string>{{"the left", "a house"}, {"the right", "a tree"}});
    CHECK(machine.noted("told").size() == 1);
}

TEST_CASE("claude code: a message during a tool is answered with the tool's result") {
    Json step = {{"call", Json::array({call("the door")})}};
    Json script;
    std::string expected = "I saw both.";
    SUBCASE("read in the same turn") {
        step["hears"] = true;
        script = turns({Json::array({step, {{"say", "I saw both."}}})});
    }
    SUBCASE("too late for the turn, so it has the next one") {
        script = turns({Json::array({step, {{"say", "It's open. "}}}), Json::array({{{"say", "I saw both."}}})});
        expected = "It's open. I saw both.";
    }
    Machine machine(script);
    Agent agent(machine);
    const Answer asked = agent.ask("Look at the door.");
    REQUIRE(asked.calls.size() == 1);
    agent.add(Kind::Message, "And at the window.");
    agent.add(Kind::Result, "open", asked.calls[0]);
    const Answer answer = agent.go_on();
    CHECK(answer.errors.empty());
    CHECK(answer.text == expected);
    CHECK(machine.told(1) == "And at the window.");
    CHECK(machine.noted("results").at(0).at("text") == "open");
}

TEST_CASE("claude code: a cancelled answer ends, and the conversation goes on in the same process") {
    Machine machine(turns({Json::array({{{"hang", true}}}), Json::array({{{"say", "Something else."}}})}));
    Agent agent(machine);
    agent.add(Kind::Message, "Count to a million.");
    const uint64_t id = agent.start();
    Answer half;
    REQUIRE(within(30s, [&] { agent.take(half); return half.text == "Half a"; }));
    agent.model->cancel(id);
    CHECK_FALSE(agent.model->active());
    CHECK(agent.ask("Do something else.").text == "Something else.");
    CHECK(machine.told(1) == "Do something else.");
    CHECK(machine.noted("interrupts").at(0).at("request").at("subtype") == "interrupt");
    CHECK(machine.noted("starts").size() == 1);
}

TEST_CASE("claude code: a process that dies is said, and the next message goes on in its session") {
    SUBCASE("in the middle of an answer") {
        Machine machine(turns({Json::array({{{"say", "One."}}}), Json::array({{{"die", true}}}), Json::array({{{"say", "Back."}}})}));
        Agent agent(machine);
        REQUIRE(agent.ask("First.").text == "One.");
        const Answer broken = agent.ask("Second.");
        CHECK(broken.errors == std::vector<std::string>{"Claude Code stopped in the middle of its work on the main node; send a message to go on."});
        CHECK(agent.ask("Third.").text == "Back.");
        CHECK(has(machine.noted("starts").at(1).at("arguments"), "--resume", "session-" + machine.noted("starts").at(0).at("pid").dump()));
        CHECK(machine.told(2) == "Second.\n\nThird.");
    }
    SUBCASE("while DaVinci runs its tool") {
        Machine machine(turns({Json::array({{{"call", Json::array({call("the roof")})}}}), Json::array({{{"say", "It's red."}}})}));
        Agent agent(machine);
        const Answer asked = agent.ask("Look at the roof.");
        REQUIRE(asked.calls.size() == 1);
        const pid_t pid = machine.noted("starts").at(0).at("pid").get<pid_t>();
        REQUIRE(kill(pid, SIGKILL) == 0);
        REQUIRE(within(30s, [&] { return !std::filesystem::exists("/proc/" + std::to_string(pid)); }));
        agent.add(Kind::Result, "red tiles", asked.calls[0]);
        CHECK(agent.go_on().text == "It's red.");
        CHECK(machine.told(1).find("red tiles") != std::string::npos);
        CHECK(machine.noted("starts").size() == 2);
    }
}

TEST_CASE("claude code: after a restart of the node the session goes on, or a new one is told the history") {
    Machine machine(turns({Json::array({{{"say", "The house is blue."}}}), Json::array({{{"say", "Still blue."}}})}));
    std::vector<Line> history;
    {
        Agent before(machine);
        REQUIRE(before.ask("What colour is it?").text == "The house is blue.");
        history = before.history;
    }
    bool lost = false;
    SUBCASE("the session is there") {}
    SUBCASE("the session is gone") {
        lost = true;
        std::filesystem::remove_all(machine.scratch.path + "/sessions");
    }
    Agent after(machine);
    after.history = history;
    const Answer answer = after.ask("And now?");
    CHECK(answer.errors.empty());
    CHECK(answer.text == "Still blue.");
    const std::vector<Json> starts = machine.noted("starts");
    REQUIRE(starts.size() == (lost ? 3 : 2));
    CHECK(has(starts[1].at("arguments"), "--resume"));
    if (!lost) CHECK(machine.told(1) == "And now?");
    else {
        CHECK_FALSE(has(starts[2].at("arguments"), "--resume"));
        for (const char* said : {"To you: What colour is it?", "You: The house is blue.", "To you: And now?"}) {
            CAPTURE(said);
            CHECK(machine.told(1).find(said) != std::string::npos);
        }
    }
}

TEST_CASE("claude code: what the user has to do on the main node is said in one sentence") {
    SUBCASE("not installed") {
        Machine machine(Json::array());
        std::filesystem::remove(machine.scratch.path + "/bin/claude");
        CHECK(Agent(machine).ask("Hello?").errors ==
              std::vector<std::string>{"Claude Code isn't installed on the main node; install it there, run `claude auth login`, then send a message to go on."});
    }
    SUBCASE("not signed in, until the user does") {
        Machine machine(turns({Json::array({{{"error", "authentication_failed"}, {"text", "Not logged in \xC2\xB7 Please run /login"}}}), Json::array({{{"say", "Hello."}}})}));
        Agent agent(machine);
        CHECK(agent.ask("Hello?").errors ==
              std::vector<std::string>{"Claude Code isn't signed in on the main node; run `claude auth login` there, then send a message to go on."});
        CHECK(agent.ask("And now?").text == "Hello.");
        CHECK(machine.told(1) == "Hello?\n\nAnd now?");
    }
    SUBCASE("the plan's limit") {
        Machine machine(turns({Json::array({{{"error", "rate_limit"}, {"text", "You've hit your session limit \xC2\xB7 resets 3:45pm"}}})}));
        CHECK(Agent(machine).ask("Hello?").errors == std::vector<std::string>{"The Claude plan's limit is reached until 3:45pm; send a message after that to go on."});
    }
}

TEST_CASE("claude code: an agent that needs a fixed form gets an error that says so") {
    Machine machine(Json::array());
    ModelSettings chosen = settings();
    chosen.form_json = R"({"type":"object"})";
    const Answer answer = Agent(machine, chosen).ask("Hello?");
    REQUIRE(answer.errors.size() == 1);
    CHECK(answer.errors[0].find("fixed form") != std::string::npos);
    CHECK(machine.noted("starts").empty());
}

TEST_CASE("claude code: nobody uses the door without its secret") {
    Machine machine(turns({Json::array({{{"knock", true}}, {{"say", "Done."}}})}));
    Agent agent(machine);
    REQUIRE(agent.ask("Knock.").text == "Done.");
    CHECK(machine.noted("knocks") == std::vector<Json>{401, 401, 200});
    const Json arguments = machine.noted("starts").at(0).at("arguments");
    for (size_t i = 0; i < arguments.size(); ++i)
        if (arguments[i] == "--mcp-config") CHECK_FALSE(std::filesystem::exists(arguments[i + 1].get<std::string>()));
}

TEST_CASE("claude code: nothing runs on after its agent") {
    const Machine machine(turns({Json::array({{{"hang", true}}})}));
    const auto started = [&] { return !machine.noted("told").empty(); };
    SUBCASE("the agent ends") {
        {
            Agent agent(machine);
            agent.add(Kind::Message, "Count to a million.");
            agent.start();
            REQUIRE(within(30s, started));
        }
        CHECK_FALSE(runs(machine.noted("starts").at(0).at("pid").get<pid_t>()));
    }
    SUBCASE("its process is killed") {
        std::string program = "/proc/self/exe", only = "--test-case=claude code helper*", all = "--no-skip";
        char* const arguments[] = {program.data(), only.data(), all.data(), nullptr};
        pid_t owner = 0;
        REQUIRE(posix_spawn(&owner, program.c_str(), nullptr, nullptr, arguments, environ) == 0);
        const bool told = within(30s, started);
        kill(owner, SIGKILL);
        waitpid(owner, nullptr, 0);
        REQUIRE(told);
        const pid_t pid = machine.noted("starts").at(0).at("pid").get<pid_t>();
        CHECK(within(10s, [&] { return !runs(pid); }));
    }
}

// Started by the test above, which kills it.
TEST_CASE("claude code helper: an agent at work" * doctest::skip()) {
    const auto model = model_in(std::string(std::getenv("HOME")) + "/board", settings());
    ModelRequest request;
    request.entries.emplace_back().text = "Count to a million.";
    model->start(request);
    std::this_thread::sleep_for(60s);
}
