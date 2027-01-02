#include <cstring>
#include <string>
#include <utility>

#include <doctest/doctest.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "agent/work.hpp"
#include "davinci/lib/machines.hpp"
#include "played_model.hpp"

using namespace agent_board;

namespace {

HostSettings work_settings() {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    return settings;
}

struct WorkBoard : AgentBoard {
    WorkBoard() : AgentBoard(work_settings()) {}

    Id ipad_agent(unsigned char key) {
        MachineArrived arrived{};
        arrived.kind = MachineKind::IPad;
        arrived.key[0] = key;
        const Id ipad = machines::pair(*world, arrived);
        if (!ipad) return {};
        Id found;
        if (!step_until([&] {
                world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
                    if (identity.ipad == ipad) found = id;
                });
                return bool(found);
            })) return {};
        return found;
    }

    void script(Id agent, const agents::ModelScript& script) {
        const auto bytes = agents::encode_script(script);
        const Hash128 hash = world->payloads().put(bytes.data(), bytes.size(), world->step_number());
        auto identity = *world->get<agents::Identity>(agent);
        identity.model = hash;
        world->set(agent, identity);
    }

    bool entry(Id agent, agents::Kind kind, const std::string& text) {
        const auto* history = world->get<agents::History>(agent);
        Id next = history ? history->last : Id{};
        Payloads::For needed(world->payloads(), agent);
        for (uint64_t n = history ? history->count : 0; n && next; --n) {
            const auto* value = world->get<agents::Entry>(next);
            if (!value) return false;
            const auto snapshot = *value;
            const auto* bytes = world->payloads().fetch(snapshot.text, world->step_number());
            if (bytes && snapshot.kind == uint8_t(kind) &&
                std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) == text) return true;
            next = snapshot.previous;
        }
        return false;
    }

    Id named(const char* name) {
        Id found;
        world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
            if (std::strncmp(identity.name, name, sizeof(identity.name)) == 0) found = id;
        });
        return found;
    }
};

struct ReaderState {
    agents::ModelRequest request;
    std::vector<agents::ModelEvent> events;
    unsigned starts = 0;
};

class ReaderModel : public agents::Model {
public:
    explicit ReaderModel(std::shared_ptr<ReaderState> state) : state_(std::move(state)) {}
    uint64_t start(std::shared_ptr<const agents::ModelRequest> request) override {
        state_->request = *request;
        ++state_->starts;
        return 7;
    }
    void cancel(uint64_t) override {}
    std::vector<agents::ModelEvent> poll() override { return std::exchange(state_->events, {}); }
    bool active() const override { return true; }
private:
    std::shared_ptr<ReaderState> state_;
};

} // namespace

TEST_CASE("work: structured turns are validated before applying anything") {
    agents::work::Turn turn;
    const std::string person = R"({"say":"Okay","send":[{"work":"sun","text":"Make a sun"}],"act":[{"op":"set","id":"clock","values":{"colour":"yellow"}}],"remember":["ask first"],"drop":[],"stop":[]})";
    REQUIRE(agents::work::parse_turn(person, false, turn));
    CHECK(turn.say == "Okay");
    REQUIRE(turn.send.size() == 1);
    CHECK(turn.send[0].text == "Make a sun");
    REQUIRE(turn.act.size() == 1);
    CHECK(turn.act[0].values_json == R"({"colour":"yellow"})");
    CHECK_FALSE(agents::work::parse_turn(person, true, turn));
    CHECK(turn.say == "Okay");
    CHECK_FALSE(agents::work::parse_turn(R"({"say":"bad","send":[],"act":[{"op":"create","id":"x"}],"remember":[],"drop":[],"stop":[]})", false, turn));
    CHECK_FALSE(agents::work::parse_turn(R"({"say":"bad","send":[],"act":[{"op":"set","id":"x"}],"remember":[],"drop":[],"stop":[]})", false, turn));
    CHECK_FALSE(agents::work::parse_turn(R"({"say":"bad","send":[],"act":[],"remember":[],"drop":[],"stop":[],"extra":0})", false, turn));
    REQUIRE(agents::work::parse_turn(R"({"say":"Done","send":[]})", true, turn));
    CHECK(turn.say == "Done");
    CHECK(turn.act.empty());
    CHECK_FALSE(agents::work::parse_turn(R"({"say":"Done","send":[],"act":[]})", true, turn));
    CHECK(agents::work::interaction_form(true).find("remember") == std::string::npos);
    CHECK(agents::work::interaction_form(false).find("remember") != std::string::npos);
}

TEST_CASE("work: named messages reuse active work and carry an open question") {
    auto w = World::create(0);
    agents::install(*w);
    const Id main = w->create({}, agents::Identity{});
    const Id ipad_a = w->create(), ipad_b = w->create();
    agents::Identity a, b;
    a.ipad = ipad_a;
    b.ipad = ipad_b;
    const Id first = w->create(main, a), second = w->create(main, b);
    const Id sun = agents::work::send_named(*w, main, first, "Warm Sun", "Make a sun");
    REQUIRE(sun);
    REQUIRE(w->get<agents::work::Work>(sun));
    CHECK(w->get<agents::work::Work>(sun)->ipad == ipad_a);
    auto data = *w->get<agents::work::Work>(sun);
    const std::string question = "What colour?";
    data.question = w->payloads().put(question.data(), question.size(), w->step_number());
    w->set(sun, data);
    CHECK(agents::work::send_named(*w, main, second, "warm-sun", "Yellow") == sun);
    w->step();
    const auto* history = w->get<agents::History>(sun);
    REQUIRE(history);
    const auto* last = w->get<agents::Entry>(history->last);
    REQUIRE(last);
    const auto* body = w->payloads().get(last->text);
    REQUIRE(body);
    CHECK(std::string(reinterpret_cast<const char*>(body->data()), body->size()) == "Yellow [said while this was open: What colour?]");
    CHECK(last->from == second);
    CHECK(agents::work::stop_named(*w, first, "WARM SUN"));
    CHECK(w->get<agents::work::Work>(sun)->state == uint8_t(agents::work::Status::Stopped));
    const Id again = agents::work::send_named(*w, main, second, "warm sun", "Start again");
    CHECK(again);
    CHECK(again != sun);
    CHECK(w->get<agents::work::Work>(again)->ipad == ipad_b);
}

TEST_CASE("work: finish and outside requests remain subject to review") {
    auto w = World::create(0);
    agents::install(*w);
    const Id main = w->create({}, agents::Identity{});
    agents::Identity interaction;
    interaction.ipad = w->create();
    const Id person = w->create(main, interaction);
    const Id job = agents::work::send_named(*w, main, person, "report", "Write a report");
    REQUIRE(job);
    const Id request = agents::work::outside(*w, job, "send", "the report");
    REQUIRE(request);
    REQUIRE(w->get<agents::work::Outside>(request));
    CHECK(w->get<agents::work::Outside>(request)->state == uint8_t(agents::work::OutsideState::Waits));
    CHECK(agents::work::outside(*w, job, "send", "the report") == request);
    CHECK(agents::work::finish(*w, job, "Ready"));
    CHECK(w->get<agents::work::Work>(job)->finished == 1);
    CHECK(w->get<agents::work::Work>(job)->state == uint8_t(agents::work::Status::Checking));
    CHECK(w->get<agents::work::Outside>(request)->state == uint8_t(agents::work::OutsideState::Waits));
    REQUIRE(agents::work::stop_named(*w, person, "report"));
    CHECK_FALSE(agents::work::finish(*w, job, "Ready"));
    CHECK_FALSE(agents::work::outside(*w, job, "send", "another report"));
}

TEST_CASE("work: done requires a fresh finished look with nothing open or wrong") {
    using agents::work::settle;
    using agents::work::Stand;
    using agents::work::Status;
    const Stand now{3, 4, true}, old{3, 3, true}, running{3, 4, false};
    CHECK(settle(Status::Stopped, false, false, false, now, now) == Status::Stopped);
    CHECK(settle(Status::Running, true, false, false, now, now) == Status::Waiting);
    CHECK(settle(Status::Running, false, false, true, now, now) == Status::Waiting);
    CHECK(settle(Status::Running, false, false, false, running, running) == Status::Running);
    CHECK(settle(Status::Checking, false, false, false, old, now) == Status::Checking);
    CHECK(settle(Status::Checking, false, true, false, now, now) == Status::Checking);
    CHECK(settle(Status::Checking, false, false, false, now, now) == Status::Done);
}

TEST_CASE("work: supporting quotes must come from the person's lines") {
    const std::vector<std::string> lines{"A: Make the sun a warm yellow", "B: Put it at the top"};
    CHECK(agents::work::stands("make sun yellow", lines));
    CHECK(agents::work::stands("A: make the sun... B: at the top", lines));
    CHECK(agents::work::stands("Make the sun. Put it at the top", lines));
    CHECK_FALSE(agents::work::stands("yellow sun", lines));
    CHECK_FALSE(agents::work::stands("sun at the top", lines));
    CHECK_FALSE(agents::work::stands("...", lines));
    CHECK_FALSE(agents::work::stands("make the moon", lines));
}

TEST_CASE("work: a stale look can only contribute the first question") {
    using agents::work::LookUse;
    using agents::work::Stand;
    const Stand at{4, 2, false};
    CHECK(agents::work::look_use(at, at, false) == LookUse::Fresh);
    CHECK(agents::work::look_use(at, Stand{5, 2, false}, false) == LookUse::FirstQuestion);
    CHECK(agents::work::look_use(at, Stand{4, 2, true}, false) == LookUse::FirstQuestion);
    CHECK(agents::work::look_use(at, Stand{5, 2, false}, true) == LookUse::Ignore);
    CHECK(agents::work::look_use(at, Stand{4, 3, false}, false) == LookUse::Ignore);
}

TEST_CASE("work: outside yes requires an isolated agreeing second reader") {
    using agents::work::Consent;
    using agents::ModelEventKind;
    const std::vector<std::string> said{"A: yes, send it"};
    auto shared = std::make_shared<ReaderState>();
    auto reader_model = [&] { return std::make_unique<ReaderModel>(shared); };
    agents::work::YesReader reader;
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Checking);
    CHECK(shared->starts == 1);
    CHECK(shared->request.words == "ASKED\nMay I send this: the report?\n\nTHEY SAID\nyes, send it");
    CHECK(shared->request.entries.empty());
    CHECK(shared->request.conversations.empty());
    CHECK_FALSE(shared->request.tail);
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Agreed);

    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Checking);
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":false})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Checking);
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true})"}}, {7, {}, {ModelEventKind::Error, {}, "failed"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Checking);
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true,"extra":true})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    const auto starts = shared->starts;
    CHECK(reader.begin("yes", "send", "the report", "not said", said, reader_model()) == Consent::Open);
    CHECK(shared->starts == starts);
    CHECK(reader.begin("no", "send", "the report", "yes, send it", said, reader_model()) == Consent::Declined);
    CHECK(shared->starts == starts);
    CHECK(agents::work::kDeclined == "not wanted, nothing has been done and nothing is left to cancel");
    agents::ModelSettings defaults;
    defaults.instructions = "other context";
    defaults.tools_json = "[]";
    const auto settings = agents::work::yes_settings(defaults);
    CHECK(settings.tools_json.empty());
    CHECK(settings.instructions.find("Somebody was asked") == 0);
    CHECK(settings.form_json.find("agreed") != std::string::npos);
}

TEST_CASE("work: a person's structured turn speaks and creates named work") {
    WorkBoard b;
    REQUIRE(b.attach());
    const Id interaction = b.ipad_agent(81);
    REQUIRE(interaction);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {},
                      R"({"say":"I'll make a sun.","send":[{"work":"sun","text":"Make a sun"}],"act":[],"remember":[],"drop":[],"stop":[]})"}}};
    b.script(interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "Make a sun", 0, true, false));
    CHECK(b.step_until([&] { return b.entry(interaction, agents::Kind::Speech, "I'll make a sun."); }));
    CHECK(b.named("sun"));
}

TEST_CASE("work: two iPads can each send to the same named work") {
    WorkBoard b;
    REQUIRE(b.attach());
    const Id first = b.ipad_agent(82), second = b.ipad_agent(83);
    REQUIRE(first);
    REQUIRE(second);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {},
                      R"({"say":"","send":[{"work":"sun","text":"Make it yellow"}],"act":[],"remember":[],"drop":[],"stop":[]})"}}};
    b.script(first, script);
    script.calls = {{{0, agents::ModelEventKind::Text, {},
                      R"({"say":"","send":[{"work":"sun","text":"Put it high"}],"act":[],"remember":[],"drop":[],"stop":[]})"}}};
    b.script(second, script);
    REQUIRE(agents::converse(*b.world, first, "Make it yellow", 0, true, false));
    REQUIRE(agents::converse(*b.world, second, "Put it high", 0, true, false));
    REQUIRE(b.step_until([&] { return bool(b.named("sun")); }));
    const Id work = b.named("sun");
    CHECK(b.step_until([&] { return b.entry(work, agents::Kind::Message, "Make it yellow") && b.entry(work, agents::Kind::Message, "Put it high"); }));
}
