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

TEST_CASE("agent: a new hand follows the greatest existing hand and never wraps") {
    auto w = World::create(0);
    CHECK(agents::next_hand(*w) == 1);
    agents::Identity first;
    first.hand = 1;
    const Id id = w->create({}, first);
    REQUIRE(id);
    CHECK(agents::next_hand(*w) == 2);
    agents::Identity other;
    other.hand = 42;
    REQUIRE(w->create({}, other));
    CHECK(agents::next_hand(*w) == 43);
    other.hand = UINT16_MAX;
    REQUIRE(w->create({}, other));
    CHECK(agents::next_hand(*w) == 0);
}

TEST_CASE("agent: main and iPad agents retain distinct hands across restart") {
    WorkBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id a = b.ipad_agent(79);
    const Id main = b.named("main_board_agent");
    REQUIRE(a);
    REQUIRE(main);
    const auto* main_identity = b.world->get<agents::Identity>(main);
    const auto* ipad_identity = b.world->get<agents::Identity>(a);
    REQUIRE(main_identity);
    REQUIRE(ipad_identity);
    const uint16_t first = main_identity->hand, second = ipad_identity->hand;
    CHECK(first != 0);
    CHECK(second != 0);
    CHECK(first != second);
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, work_settings());
    REQUIRE(b.attach());
    REQUIRE(b.step_until([&] { return b.world->get<agents::Identity>(main) && b.world->get<agents::Identity>(a); }));
    CHECK(b.world->get<agents::Identity>(main)->hand == first);
    CHECK(b.world->get<agents::Identity>(a)->hand == second);
}

TEST_CASE("work: separately written review and notification records survive restart") {
    using namespace agents::work;
    WorkBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id work = b.world->create(b.root);
    const Id request = b.world->create(work);
    REQUIRE(work);
    REQUIRE(request);
    const std::string question = "What colour?";
    const Hash128 text = b.world->payloads().put(question.data(), question.size(), b.world->step_number());
    Checked checked;
    checked.question = text;
    checked.state = uint8_t(Status::Waiting);
    checked.tries = 2;
    b.world->set(work, checked);
    b.world->set(work, Told{text, {}, 12});
    b.world->add<Stopped>(work);
    b.world->set(request, Answer{3});
    b.world->set(request, Asked{12});
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, work_settings());
    REQUIRE(b.attach());
    REQUIRE(b.step_until([&] { return b.world->has<Checked>(work) && b.world->has<Asked>(request); }));
    REQUIRE(b.world->get<Checked>(work));
    REQUIRE(b.world->get<Told>(work));
    REQUIRE(b.world->get<Answer>(request));
    REQUIRE(b.world->get<Asked>(request));
    CHECK(b.world->has<Stopped>(work));
    CHECK(b.world->get<Checked>(work)->question == text);
    CHECK(b.world->get<Checked>(work)->tries == 2);
    CHECK(b.world->get<Told>(work)->asked_at == 12);
    CHECK(b.world->get<Answer>(request)->state == 3);
    CHECK(b.world->get<Asked>(request)->at == 12);
}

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

TEST_CASE("work: a companion look is validated as a whole and wrong is bounded to facts") {
    using namespace agents::work;
    Look look;
    const std::string input = R"({"named":[{"name":"sun","is":"1"}],"facts":[{"n":1,"what":"colour","quote":"yellow","other":""}],"question":{"lost":"nothing","text":""},"waiting":[{"n":1,"answer":"no","quote":"no"}],"wrong":[{"n":0,"what":"missing"},{"n":1,"what":"colour"},{"n":2,"what":"not our fact"},{"n":-1,"what":"invalid"}]})";
    REQUIRE(parse_look(input, look));
    REQUIRE(look.wrong.size() == 4);
    const auto running = supported_wrong(look.wrong, 1, false, false, true);
    REQUIRE(running.size() == 1);
    CHECK(running[0].what == "colour");
    CHECK(supported_wrong(look.wrong, 1, true, false, true).size() == 2);
    CHECK(supported_wrong(look.wrong, 1, true, true, true).empty());
    CHECK(supported_wrong(look.wrong, 1, true, false, false).empty());
    CHECK_FALSE(parse_look(R"({"named":[],"facts":[],"question":{"lost":"invented","text":""},"waiting":[],"wrong":[]})", look));
    CHECK(look.wrong.size() == 4);
    CHECK_FALSE(parse_look(R"({"named":[],"facts":[],"question":{"lost":"nothing","text":""},"waiting":[{"n":1,"answer":"maybe","quote":""}],"wrong":[]})", look));
    CHECK_FALSE(parse_look(R"({"named":[],"facts":[],"question":{"lost":"nothing","text":""},"waiting":[],"wrong":[{"n":18446744073709551615,"what":"bad"}]})", look));
    CHECK(look_form().find("waiting") != std::string::npos);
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

TEST_CASE("work: wishes are shared in order, dropped only by their owner, and survive restart") {
    using namespace agents::work;
    WorkBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id a = b.ipad_agent(81), other = b.ipad_agent(82);
    REQUIRE(a);
    REQUIRE(other);
    const std::vector<std::string> none;
    REQUIRE(update_wishes(*b.world, a, std::vector<std::string>{"Ask before buying", "Use blue"}, none));
    REQUIRE(update_wishes(*b.world, other, std::vector<std::string>{"Ask before buying"}, none));
    REQUIRE(update_wishes(*b.world, a, std::vector<std::string>{"Use green"}, std::vector<std::string>{"use BLUE!"}));
    std::vector<WishLine> lines;
    REQUIRE(wish_lines(*b.world, b.root, lines));
    REQUIRE(lines.size() == 3);
    CHECK(lines[0].interaction == a);
    CHECK(lines[0].text == "Ask before buying");
    CHECK(lines[1].interaction == other);
    CHECK(lines[2].text == "Use green");
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, work_settings());
    REQUIRE(b.attach());
    lines.clear();
    REQUIRE(b.step_until([&] { return wish_lines(*b.world, b.root, lines) && lines.size() == 3; }));
    CHECK(lines[0].interaction == a);
    CHECK(lines[1].interaction == other);
    CHECK(lines[2].text == "Use green");
    REQUIRE(update_wishes(*b.world, a, none, std::vector<std::string>{"before buying"}));
    REQUIRE(wish_lines(*b.world, b.root, lines));
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].interaction == other);
    CHECK(lines[0].text == "Ask before buying");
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

TEST_CASE("work: a choice is based on supported words, alternatives, and the current ipad") {
    const std::vector<std::string> lines = {"make it yellow"};
    CHECK_FALSE(agents::work::is_choice(false, "make it yellow", "", lines));
    CHECK(agents::work::is_choice(false, "make it yellow", "gold", lines));
    CHECK(agents::work::is_choice(false, "make it blue", "", lines));
    CHECK(agents::work::is_choice(false, "", "", lines));
    CHECK_FALSE(agents::work::is_choice(true, "", "gold", lines));
    CHECK_FALSE(agents::work::is_choice(false, "make it yellow", " \t", lines));
}

TEST_CASE("work: choices belong to their fact and are replaced per work") {
    using namespace agents::work;
    auto w = World::create(0);
    const Id work = w->create({}, Work{}), other = w->create({}, Work{});
    const Id sun = w->create(), clock = w->create();
    const std::vector<ChoiceFact> facts{{sun, "sun (circle): colour = yellow", false},
                                        {clock, "clock: ipad = here", true}};
    const std::vector<std::string> lines{"make it yellow"};
    std::vector<FactReview> reviews{{1, "colour", "make it yellow", "gold"}, {2, "place", "", "another"}};
    REQUIRE(update_choices(*w, work, facts, reviews, lines));
    unsigned count = 0;
    w->query<const Choice>().each([&](Id id, const Choice& choice) {
        ++count;
        CHECK(w->parent(id) == sun);
        CHECK(choice.work == work);
        const auto* what = w->payloads().get(choice.what);
        const auto* value = w->payloads().get(choice.value);
        REQUIRE(what);
        REQUIRE(value);
        CHECK(std::string(reinterpret_cast<const char*>(what->data()), what->size()) == "colour");
        CHECK(std::string(reinterpret_cast<const char*>(value->data()), value->size()) == "colour = yellow");
    });
    CHECK(count == 1);
    REQUIRE(update_choices(*w, other, std::vector<ChoiceFact>{{sun, "sun: size = 4", false}}, {}, lines));
    CHECK_FALSE(update_choices(*w, work, std::vector<ChoiceFact>{{{}, "bad: value", false}}, {}, lines));
    reviews[0].other.clear();
    REQUIRE(update_choices(*w, work, facts, reviews, lines));
    count = 0;
    w->query<const Choice>().each([&](Id, const Choice& choice) { ++count; CHECK(choice.work == other); });
    CHECK(count == 1);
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

TEST_CASE("work: a named worker starts its agent process") {
    WorkBoard b;
    REQUIRE(b.attach());
    const Id interaction = b.ipad_agent(80);
    REQUIRE(interaction);
    const Id main = b.named("main_board_agent");
    REQUIRE(main);
    const Id worker = agents::work::send_named(*b.world, main, interaction, "research", "Find it");
    REQUIRE(worker);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "Found it"}}};
    b.script(worker, script);
    CHECK(b.step_until([&] { return b.entry(worker, agents::Kind::Answer, "Found it"); }));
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
