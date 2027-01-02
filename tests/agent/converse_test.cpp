#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "agent/act.hpp"
#include "agent/agents.hpp"
#include "agent/work.hpp"
#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "test_support.hpp"

using namespace dv;

namespace converse_test {
struct Example { Vec3 colour; Hash128 text; Id other; bool enabled = false; };
}
DV_FIELDS(converse_test::Example, colour, text, other, enabled)

namespace {
struct StreamState { std::atomic<bool> release{false}; std::atomic<unsigned> starts{0}; };

class StreamModel : public agents::Model {
public:
    explicit StreamModel(std::shared_ptr<StreamState> state) : state_(std::move(state)) {}
    uint64_t start(std::shared_ptr<const agents::ModelRequest> request) override {
        request_ = std::move(request); ++state_->starts; return 1;
    }
    void cancel(uint64_t) override { cancelled_ = true; }
    std::vector<agents::ModelEvent> poll() override {
        if (cancelled_ || finished_) return {};
        if (!first_) {
            first_ = true;
            return {{1, request_, {agents::ModelEventKind::Text, {}, "{\"say\":\"hello\""}},
                    {1, request_, {agents::ModelEventKind::Speech, {}, "hello"}}};
        }
        if (!state_->release) return {};
        finished_ = true;
        return {{1, request_, {agents::ModelEventKind::Text, {}, ",\"send\":[],\"act\":[],\"remember\":[],\"drop\":[],\"stop\":[]}"}},
                {1, request_, {agents::ModelEventKind::End, {}, {}}}};
    }
    bool active() const override { return !cancelled_ && !finished_; }
private:
    std::shared_ptr<StreamState> state_;
    std::shared_ptr<const agents::ModelRequest> request_;
    bool first_ = false, finished_ = false, cancelled_ = false;
};

bool has_kind(World& w, Id agent, agents::Kind kind) {
    const agents::History* history = w.get<agents::History>(agent);
    Id id = history ? history->last : Id{};
    while (id) {
        const agents::Entry* entry = w.get<agents::Entry>(id);
        if (!entry) return false;
        if (entry->kind == uint8_t(kind)) return true;
        id = entry->previous;
    }
    return false;
}

template<class F> bool step_until(World& w, F condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
        w.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}
}

TEST_CASE("converse: streamed speech is delivered before the form finishes") {
    auto w = World::create(0);
    agents::install(*w);
    const Id ipad = w->create();
    agents::Identity identity; identity.ipad = ipad; identity.hand = 1;
    const Id agent = w->create({}, identity);
    auto state = std::make_shared<StreamState>();
    agents::ModelFactory factory = [state](std::span<const std::byte>) { return std::make_unique<StreamModel>(state); };
    w->system("system_ipad_1_interaction_agent", [agent, factory](World& copy) {
        agents::converse_loop(copy, agent, factory);
    }, asynchronous, Author{kLocalDevice, 1});
    REQUIRE(agents::converse(*w, agent, "hello", 0, true, false));
    REQUIRE(step_until(*w, [&] { return has_kind(*w, agent, agents::Kind::Speech); }));
    CHECK(state->starts == 1);
    CHECK_FALSE(has_kind(*w, agent, agents::Kind::End));
    state->release = true;
    CHECK(step_until(*w, [&] { return has_kind(*w, agent, agents::Kind::End); }));
}

namespace {
struct Reply { std::string json, speech; bool held = false; agents::ModelUsage usage{}; };
struct Script {
    std::mutex mutex;
    std::vector<Reply> replies;
    std::vector<std::string> requests;
    std::vector<int64_t> start_times;
    std::atomic<unsigned> cancellations{0};
    std::atomic<bool> release{false};
    std::atomic<int64_t> started_ns{0}, closed_ns{0};
};

class ScriptModel : public agents::Model {
public:
    explicit ScriptModel(std::shared_ptr<Script> script) : script_(std::move(script)) {}
    uint64_t start(std::shared_ptr<const agents::ModelRequest> request) override {
        std::lock_guard lock(script_->mutex);
        const size_t index = script_->requests.size();
        script_->requests.push_back(request->words);
        reply_ = index < script_->replies.size() ? script_->replies[index] : Reply{R"({"say":"","send":[]})", ""};
        request_ = std::move(request); active_ = true;
        script_->started_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        script_->start_times.push_back(script_->started_ns);
        return ++call_;
    }
    void cancel(uint64_t call) override { if (call == call_ && active_) { active_ = false; ++script_->cancellations; } }
    std::vector<agents::ModelEvent> poll() override {
        if (!active_ || (reply_.held && !script_->release)) return {};
        active_ = false;
        std::vector<agents::ModelEvent> out;
        out.push_back({call_, request_, {agents::ModelEventKind::Text, {}, reply_.json}});
        if (!reply_.speech.empty()) {
            script_->closed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            out.push_back({call_, request_, {agents::ModelEventKind::Speech, {}, reply_.speech}});
        }
        out.push_back({call_, request_, {agents::ModelEventKind::End, {}, {}}, reply_.usage});
        return out;
    }
    bool active() const override { return active_; }
private:
    std::shared_ptr<Script> script_;
    std::shared_ptr<const agents::ModelRequest> request_;
    Reply reply_;
    uint64_t call_ = 0;
    bool active_ = false;
};

struct ConverseBoard {
    std::unique_ptr<World> w = World::create(0);
    std::shared_ptr<Script> script = std::make_shared<Script>();
    Id main, ipad, agent;
    ConverseBoard() {
        agents::install(*w);
        main = w->create({}, agents::Identity{});
        ipad = w->create();
        agents::Identity identity; identity.ipad = ipad; identity.hand = 1;
        agent = w->create({}, identity);
    }
    void start_agent(Id id, unsigned hand) {
        auto state = script;
        agents::ModelFactory factory = [state](std::span<const std::byte>) { return std::make_unique<ScriptModel>(state); };
        w->system("system_ipad_" + std::to_string(hand) + "_interaction_agent", [id, factory](World& copy) {
            agents::converse_loop(copy, id, factory);
        }, asynchronous, Author{kLocalDevice, uint16_t(hand)});
    }
    void start() { start_agent(agent, 1); }
    size_t starts() { std::lock_guard lock(script->mutex); return script->requests.size(); }
    std::string request(size_t index) { std::lock_guard lock(script->mutex); return script->requests.at(index); }
    Hash128 text(std::string_view value) { return w->payloads().put(value.data(), value.size(), w->step_number()); }
    bool say(std::string_view value) { return agents::converse(*w, agent, value, 0, true, false); }
};

constexpr const char* empty_turn = R"({"say":"","send":[],"act":[],"remember":[],"drop":[],"stop":[]})";
}

TEST_CASE("converse: a person can hand work to the main agent") {
    ConverseBoard b;
    b.script->replies.push_back({R"({"say":"On it","send":[{"work":"sun","text":"Make a sun"}],"act":[],"remember":[],"drop":[],"stop":[]})", "On it"});
    b.script->replies.push_back({empty_turn, ""});
    b.start();
    REQUIRE(b.say("Make a sun"));
    REQUIRE(step_until(*b.w, [&] { return bool(agents::work::find(*b.w, "sun")); }));
    const Id work = agents::work::find(*b.w, "sun");
    CHECK(b.w->parent(work) == b.main);
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.main, agents::Kind::Message); }));
    const auto* history = b.w->get<agents::History>(b.main);
    REQUIRE(history);
    const auto* entry = b.w->get<agents::Entry>(history->last);
    REQUIRE(entry);
    CHECK(entry->work == work);
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::End); }));
    REQUIRE(b.say("Thanks"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    CHECK(b.request(1).find("[you] sent to \"sun\": Make a sun") != std::string::npos);
}

TEST_CASE("converse: new words cancel the outstanding call") {
    ConverseBoard b;
    b.script->replies.push_back({empty_turn, "", true});
    b.script->replies.push_back({empty_turn, ""});
    b.start();
    REQUIRE(b.say("first"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() == 1; }));
    REQUIRE(b.say("second"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    CHECK(b.script->cancellations == 1);
    CHECK(b.request(1).find("first") != std::string::npos);
    CHECK(b.request(1).find("second") != std::string::npos);
}

TEST_CASE("converse: a finished work is reported once and again on a new completion") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "sun", b.ipad, true);
    agents::work::Checked checked; checked.state = uint8_t(agents::work::State::Done); checked.done = 1;
    checked.report = b.text("ready"); checked.choices = b.text("yellow");
    b.w->set(work, checked);
    b.script->replies.push_back({R"({"say":"Done","send":[]})", "Done"});
    b.script->replies.push_back({R"({"say":"Done again","send":[]})", "Done again"});
    b.start();
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 1; }));
    CHECK(b.request(0).find("Chosen, nobody said it: yellow") != std::string::npos);
    REQUIRE(step_until(*b.w, [&] { const auto* t = b.w->get<agents::work::Told>(work); return t && t->done == 1; }));
    CHECK(b.starts() == 1);
    checked.done = 2;
    b.w->set(work, checked);
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
}

TEST_CASE("converse: cancelled news comes back after the person's turn") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "shed", b.ipad, true);
    agents::work::Checked checked; checked.state = uint8_t(agents::work::State::Done); checked.done = 1;
    checked.report = b.text("ready"); b.w->set(work, checked);
    b.script->replies.push_back({R"({"say":"","send":[]})", "", true});
    b.script->replies.push_back({empty_turn, ""});
    b.script->replies.push_back({R"({"say":"Ready","send":[]})", "Ready"});
    b.start();
    REQUIRE(step_until(*b.w, [&] { return b.starts() == 1; }));
    REQUIRE(b.say("Hello"));
    REQUIRE(step_until(*b.w, [&] { return b.script->cancellations > 0; }));
    b.script->release = true;
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 3; }));
    CHECK(b.request(2).find("is finished: ready") != std::string::npos);
}

TEST_CASE("converse: a failed answer retries and records model usage") {
    ConverseBoard b;
    b.script->replies.push_back({"not json", ""});
    b.script->replies.push_back({empty_turn, "", false, {12, 3, 4, 5, true}});
    b.start(); REQUIRE(b.say("Hello"));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::End); }));
    CHECK(b.starts() == 2);
    const auto* history = b.w->get<agents::History>(b.agent);
    REQUIRE(history);
    const auto* end = b.w->get<agents::Entry>(history->last);
    REQUIRE(end);
    CHECK(end->kind == uint8_t(agents::Kind::End));
    CHECK(end->tokens_fresh == 12);
    CHECK(end->tokens_cached == 3);
    CHECK(end->tokens_written == 4);
    CHECK(end->tokens_output == 5);
    CHECK(end->usage_available);
}

TEST_CASE("converse: failed person turns back off and apologize after three errors") {
    ConverseBoard b;
    b.script->replies.push_back({"bad", ""});
    b.script->replies.push_back({"bad", ""});
    b.script->replies.push_back({"bad", ""});
    b.script->replies.push_back({empty_turn, ""});
    b.start(); REQUIRE(b.say("Hello"));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::Speech); }));
    CHECK(b.starts() == 3);
    {
        std::lock_guard lock(b.script->mutex);
        REQUIRE(b.script->start_times.size() >= 3);
        CHECK(b.script->start_times[1] - b.script->start_times[0] >= 900000000);
        CHECK(b.script->start_times[2] - b.script->start_times[1] >= 1900000000);
    }
    const auto* history = b.w->get<agents::History>(b.agent);
    REQUIRE(history);
    const auto* speech = b.w->get<agents::Entry>(history->last);
    REQUIRE(speech);
    const auto* bytes = b.w->payloads().get(speech->text);
    REQUIRE(bytes);
    CHECK(std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) == "Sorry, I can't think right now.");
}

TEST_CASE("converse: an outside question in the model's speech marks it asked") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "shopping", b.ipad, true);
    const Id outside = agents::work::outside(*b.w, work, "buy", "a lamp");
    REQUIRE(outside);
    b.script->replies.push_back({R"({"say":"May I buy a lamp?","send":[]})", "May I buy a lamp?"});
    b.start();
    REQUIRE(step_until(*b.w, [&] { const auto* a = b.w->get<agents::work::Asked>(outside); return a && a->at_ms; }));
    CHECK(b.w->get<agents::work::Asked>(outside)->told == 1);
    CHECK(b.starts() == 1);
}

TEST_CASE("converse: an outside action falls back to a direct question after two tellings") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "shopping", b.ipad, true);
    const Id outside = agents::work::outside(*b.w, work, "buy", "a lamp");
    REQUIRE(outside);
    b.script->replies.push_back({R"({"say":"All right","send":[]})", "All right"});
    b.script->replies.push_back({R"({"say":"Noted","send":[]})", "Noted"});
    b.start();
    REQUIRE(step_until(*b.w, [&] { const auto* a = b.w->get<agents::work::Asked>(outside); return a && a->at_ms; }));
    const auto* asked = b.w->get<agents::work::Asked>(outside);
    REQUIRE(asked);
    CHECK(asked->told == 2);
    CHECK(b.starts() == 2);
}

TEST_CASE("converse: a second iPad sends to the same work") {
    ConverseBoard b;
    const Id ipad2 = b.w->create();
    agents::Identity identity; identity.ipad = ipad2; identity.hand = 2;
    const Id agent2 = b.w->create({}, identity);
    b.script->replies.push_back({R"({"say":"","send":[{"work":"sun","text":"Start"}],"act":[],"remember":[],"drop":[],"stop":[]})", ""});
    b.script->replies.push_back({R"({"say":"","send":[{"work":"sun","text":"Make it red"}],"act":[],"remember":[],"drop":[],"stop":[]})", ""});
    b.start(); b.start_agent(agent2, 2);
    REQUIRE(b.say("Start"));
    REQUIRE(step_until(*b.w, [&] { return bool(agents::work::find(*b.w, "sun")); }));
    const Id work = agents::work::find(*b.w, "sun");
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::End); }));
    REQUIRE(agents::converse(*b.w, agent2, "Make it red", 0, true, false));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, agent2, agents::Kind::End); }));
    CHECK(agents::work::find(*b.w, "sun") == work);
    const auto* history = b.w->get<agents::History>(b.main);
    REQUIRE(history);
    const auto* entry = b.w->get<agents::Entry>(history->last);
    REQUIRE(entry);
    CHECK(entry->work == work);
    CHECK(entry->from == agent2);
}

TEST_CASE("converse: a question is fresh again after a new person line") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "sun", b.ipad, true);
    agents::work::Checked checked; checked.question = b.text("Which colour?");
    b.w->set(work, checked);
    b.script->replies.push_back({R"({"say":"Which colour?","send":[]})", "Which colour?"});
    b.script->replies.push_back({empty_turn, ""});
    b.script->replies.push_back({R"({"say":"Still which colour?","send":[]})", "Still which colour?"});
    b.start();
    REQUIRE(step_until(*b.w, [&] { const auto* t = b.w->get<agents::work::Told>(work); return t && t->question == checked.question; }));
    CHECK(b.starts() == 1);
    REQUIRE(b.say("I am not sure"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    const auto* history = b.w->get<agents::History>(b.agent);
    REQUIRE(history);
    Id id = history->last;
    while (id && b.w->get<agents::Entry>(id)->kind != uint8_t(agents::Kind::Said)) id = b.w->get<agents::Entry>(id)->previous;
    REQUIRE(id);
    checked.lines_ms = b.w->get<agents::Entry>(id)->made_ms;
    b.w->set(work, checked);
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 3; }));
    CHECK(b.request(2).find("Which colour?") != std::string::npos);
}

TEST_CASE("converse: news waits while the person is talking") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "sun", b.ipad, true);
    agents::work::Checked checked; checked.state = uint8_t(agents::work::State::Done); checked.done = 1;
    checked.report = b.text("ready"); b.w->set(work, checked);
    b.script->replies.push_back({empty_turn, ""});
    b.script->replies.push_back({R"({"say":"Ready","send":[]})", "Ready"});
    REQUIRE(agents::converse(*b.w, b.agent, "still", 0, false, true));
    b.start();
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    while (std::chrono::steady_clock::now() < until) { b.w->step(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    CHECK(b.starts() == 0);
    REQUIRE(b.say("still talking"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    CHECK(b.request(1).find("is finished") != std::string::npos);
}

TEST_CASE("converse: unfinished words also defer news without the talking flag") {
    ConverseBoard b;
    const Id work = agents::work::make(*b.w, b.main, "shed", b.ipad, true);
    agents::work::Checked checked;
    checked.state = uint8_t(agents::work::State::Done); checked.done = 1;
    checked.report = b.text("ready");
    b.w->set(work, checked);
    REQUIRE(agents::converse(*b.w, b.agent, "partial", 0, false, false));
    b.start();
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    while (std::chrono::steady_clock::now() < end) { b.w->step(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    CHECK(b.starts() == 0);
    REQUIRE(b.say("Finished speaking"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() > 0; }));
}

TEST_CASE("converse: remembered and dropped wishes appear on both iPads") {
    ConverseBoard b;
    const Id ipad2 = b.w->create();
    agents::Identity identity; identity.ipad = ipad2; identity.hand = 2;
    const Id agent2 = b.w->create({}, identity);
    b.script->replies.push_back({R"({"say":"","send":[],"act":[],"remember":["Use blue"],"drop":[],"stop":[]})", ""});
    b.script->replies.push_back({empty_turn, ""});
    b.script->replies.push_back({R"({"say":"","send":[],"act":[],"remember":[],"drop":["blue"],"stop":[]})", ""});
    b.script->replies.push_back({empty_turn, ""});
    b.start(); b.start_agent(agent2, 2);
    REQUIRE(b.say("Remember blue"));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::End); }));
    REQUIRE(agents::converse(*b.w, agent2, "Hello", 0, true, false));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    CHECK(b.request(1).find("Use blue") != std::string::npos);
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, agent2, agents::Kind::End); }));
    REQUIRE(b.say("Forget blue"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 3; }));
    CHECK(b.request(2).find("Use blue") != std::string::npos);
    REQUIRE(step_until(*b.w, [&] { bool any = false; b.w->query<const agents::work::Wish>().each([&](Id, const auto&) { any = true; }); return !any; }));
    REQUIRE(agents::converse(*b.w, agent2, "Again", 0, true, false));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 4; }));
    CHECK(b.request(3).find("Use blue") == std::string::npos);
}

TEST_CASE("converse: an unanswered person line is recovered from disk") {
    ScratchDir disk;
    Id agent;
    {
        auto w = World::create(0);
        agents::install(*w);
        board::Library lib(*w);
        const Id root = lib.open();
        const Id ipad = w->create(root);
        agents::Identity identity; identity.ipad = ipad; identity.hand = 1;
        agent = w->create(root, identity);
        save::Saver saver(*w, disk.path, 1);
        REQUIRE(agents::converse(*w, agent, "Unanswered", 0, true, false));
        w->step(); w->step(); saver.flush();
    }
    auto loaded = save::load(disk.path, [] { auto w = World::create(0); agents::install(*w); return w; });
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    auto& w = *loaded.world;
    w.payloads().backing = save::payload_reader(disk.path);
    auto script = std::make_shared<Script>();
    script->replies.push_back({empty_turn, ""});
    agents::ModelFactory factory = [script](std::span<const std::byte>) { return std::make_unique<ScriptModel>(script); };
    w.system("system_ipad_1_interaction_agent", [agent, factory](World& copy) {
        agents::converse_loop(copy, agent, factory);
    }, asynchronous, Author{kLocalDevice, 1});
    REQUIRE(step_until(w, [&] { return has_kind(w, agent, agents::Kind::End); }));
    std::lock_guard lock(script->mutex);
    REQUIRE(script->requests.size() == 1);
    CHECK(script->requests[0].find("Unanswered") != std::string::npos);
}

TEST_CASE("converse: stopping work tells its owner and frees its name") {
    ConverseBoard b;
    const Id child = b.w->create(b.main, agents::Identity{});
    const Id one = agents::work::make(*b.w, b.main, "sun", b.ipad, true);
    const Id two = agents::work::make(*b.w, child, "moon", b.ipad, true);
    b.script->replies.push_back({R"({"say":"","send":[],"act":[],"remember":[],"drop":[],"stop":["sun","moon"]})", ""});
    b.script->replies.push_back({R"({"say":"","send":[{"work":"sun","text":"Again"}],"act":[],"remember":[],"drop":[],"stop":[]})", ""});
    b.start();
    REQUIRE(b.say("Stop both"));
    REQUIRE(step_until(*b.w, [&] { return b.w->has<agents::work::Stopped>(one) && b.w->has<agents::work::Stopped>(two); }));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.main, agents::Kind::Message) && has_kind(*b.w, child, agents::Kind::Stop); }));
    REQUIRE(b.say("Make the sun again"));
    REQUIRE(step_until(*b.w, [&] { return bool(agents::work::find(*b.w, "sun")); }));
    CHECK(agents::work::find(*b.w, "sun") != one);
}

TEST_CASE("converse: actions from a form edit and delete and report failures") {
    ConverseBoard b;
    const Id item = b.w->create({}, Placement{}, converse_test::Example{});
    const Id doomed = b.w->create({}, Placement{});
    auto observer_ready = std::make_shared<std::atomic<bool>>(false);
    auto own_edit = std::make_shared<std::atomic<bool>>(false);
    b.w->system("interaction_edit_observer", [item, observer_ready, own_edit](World& copy) {
        if (!pull(copy)) return;
        keep_edits(copy);
        const TypeId placement = copy.type<Placement>();
        *observer_ready = true;
        while (wait(copy)) for (const Edit& edit : take_edits(copy))
            if (edit.id == item && edit.type == placement && edit.hand == 1) *own_edit = true;
    }, asynchronous);
    REQUIRE(step_until(*b.w, [&] { return observer_ready->load(); }));
    const std::string target = "#" + std::to_string(item.v), deleted = "#" + std::to_string(doomed.v);
    const std::string json = "{\"say\":\"\",\"send\":[],\"act\":["
        "{\"op\":\"set\",\"id\":\"" + target + "\",\"field\":\"Placement.pos\",\"value\":\"10, 20, 0\"},"
        "{\"op\":\"set\",\"id\":\"" + target + "\",\"field\":\"converse_test::Example.colour\",\"value\":\"0.2, 0.4, 0.6\"},"
        "{\"op\":\"set\",\"id\":\"" + target + "\",\"field\":\"converse_test::Example.text\",\"value\":\"\\\"hello\\\"\"},"
        "{\"op\":\"set\",\"id\":\"" + target + "\",\"field\":\"Placement.nope\",\"value\":\"1\"},"
        "{\"op\":\"delete\",\"id\":\"" + deleted + "\",\"field\":\"\",\"value\":\"\"}],"
        "\"remember\":[],\"drop\":[],\"stop\":[]}";
    b.script->replies.push_back({json, ""});
    b.script->replies.push_back({empty_turn, ""});
    b.start();
    REQUIRE(b.say("Edit them"));
    REQUIRE(step_until(*b.w, [&] { return has_kind(*b.w, b.agent, agents::Kind::End); }));
    REQUIRE(b.w->get<Placement>(item));
    CHECK(b.w->get<Placement>(item)->pos.x == 10);
    CHECK(step_until(*b.w, [&] { return own_edit->load(); }));
    CHECK(b.w->get<converse_test::Example>(item)->colour.y == doctest::Approx(0.4));
    CHECK_FALSE(b.w->alive(doomed));
    REQUIRE(b.say("What happened?"));
    REQUIRE(step_until(*b.w, [&] { return b.starts() >= 2; }));
    CHECK(b.request(1).find("[you] couldn't:") != std::string::npos);
}

TEST_CASE("converse: first call and streamed speech have low latency") {
    ConverseBoard b;
    b.script->replies.push_back({R"({"say":"Hello","send":[],"act":[],"remember":[],"drop":[],"stop":[]})", "Hello"});
    b.start();
    const auto ready = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (std::chrono::steady_clock::now() < ready) { b.w->step(); std::this_thread::yield(); }
    const auto said = std::chrono::steady_clock::now();
    REQUIRE(b.say("Hello"));
    const auto deadline = said + std::chrono::seconds(2);
    while (!has_kind(*b.w, b.agent, agents::Kind::Speech) && std::chrono::steady_clock::now() < deadline) {
        b.w->step(); std::this_thread::yield();
    }
    const auto seen = std::chrono::steady_clock::now();
    REQUIRE(has_kind(*b.w, b.agent, agents::Kind::Speech));
    const auto said_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(said.time_since_epoch()).count();
    const auto seen_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(seen.time_since_epoch()).count();
    REQUIRE(b.script->started_ns > 0);
    REQUIRE(b.script->closed_ns > 0);
    std::cout << "said-to-start ns=" << b.script->started_ns - said_ns
              << " closed-to-board ns=" << seen_ns - b.script->closed_ns << '\n';
    CHECK(b.script->started_ns - said_ns <= 2000000);
    CHECK(seen_ns - b.script->closed_ns <= 2000000);
}

TEST_CASE("converse: reflected edits are atomic and reject protected targets") {
    auto w = World::create(0);
    const Id item = w->create({}, Placement{}, converse_test::Example{});
    REQUIRE(item);
    std::string why;
    REQUIRE(agents::set_field(*w, item, "Placement.pos", "10, 20, 0", why));
    CHECK(w->get<Placement>(item)->pos.x == 10);
    CHECK(w->get<Placement>(item)->pos.y == 20);
    REQUIRE(agents::set_field(*w, item, "dv::converse_test::Example.colour", "0.2, 0.4, 0.6", why));
    CHECK(w->get<converse_test::Example>(item)->colour.y == doctest::Approx(0.4));
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.text", "\"hello\"", why));
    const auto* payload = w->payloads().get(w->get<converse_test::Example>(item)->text);
    REQUIRE(payload);
    CHECK(std::string(reinterpret_cast<const char*>(payload->data()), payload->size()) == "hello");
    CHECK_FALSE(agents::set_field(*w, item, "Placement.pos", "1, invalid, 3", why));
    CHECK(w->get<Placement>(item)->pos.x == 10);
    CHECK_FALSE(agents::set_field(*w, item, "Placement.unknown", "1", why));
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.enabled", "true", why));
    CHECK(w->get<converse_test::Example>(item)->enabled);
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.other", "#17", why));
    CHECK(w->get<converse_test::Example>(item)->other == Id{17});
    CHECK_FALSE(agents::set_field(*w, item, "converse_test::Example.enabled", "1", why));
    CHECK(w->get<converse_test::Example>(item)->enabled);
    w->component<Bounds>(Storage::Table, kTypeNoSync | kTypeNoSave);
    w->set(item, Bounds{});
    CHECK_FALSE(agents::set_field(*w, item, "Bounds.min", "1, 2, 3", why));
    const Id agent = w->create({}, agents::Identity{});
    CHECK_FALSE(agents::set_field(*w, agent, "agents::Identity.hand", "5", why));
    const Id machine = w->create({}, IPad{}, Placement{});
    CHECK_FALSE(agents::set_field(*w, machine, "Placement.pos", "1, 2, 3", why));
    std::string description;
    CHECK_FALSE(agents::apply_act(*w, {"delete", "#" + std::to_string(machine.v), "", ""}, description));
    CHECK(w->alive(machine));
    CHECK(description.find("couldn't:") == 0);
    REQUIRE(agents::apply_act(*w, {"delete", "#" + std::to_string(item.v), "", ""}, description));
    CHECK_FALSE(w->alive(item));
}
