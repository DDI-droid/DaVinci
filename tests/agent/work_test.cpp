#include <cstring>
#include <string>
#include <utility>

#include <doctest/doctest.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "agent/checks.hpp"
#include "agent/history.hpp"
#include "agent/show.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/machines.hpp"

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
    checked.state = uint8_t(State::Waiting);
    checked.tries = 2;
    b.world->set(work, checked);
    b.world->set(work, agents::work::Told{text, 12});
    b.world->add<Stopped>(work);
    b.world->set(request, Answer{uint8_t(Consent::Declined)});
    b.world->set(request, Asked{12});
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, work_settings());
    REQUIRE(b.attach());
    REQUIRE(b.step_until([&] { return b.world->has<Checked>(work) && b.world->has<Asked>(request); }));
    REQUIRE(b.world->get<Checked>(work));
    REQUIRE(b.world->get<agents::work::Told>(work));
    REQUIRE(b.world->get<Answer>(request));
    REQUIRE(b.world->get<Asked>(request));
    CHECK(b.world->has<Stopped>(work));
    CHECK(b.world->get<Checked>(work)->question == text);
    CHECK(b.world->get<Checked>(work)->tries == 2);
    CHECK(b.world->get<agents::work::Told>(work)->question_ms == 12);
    CHECK(b.world->get<Answer>(request)->consent == uint8_t(Consent::Declined));
    CHECK(b.world->get<Asked>(request)->at_ms == 12);
}

TEST_CASE("work: structured turns are validated before applying anything") {
    agents::work::Turn turn;
    const std::string person = R"({"say":"Okay","send":[{"work":"sun","text":"Make a sun"}],"act":[{"op":"set","id":"#17","field":"Placement.pos","value":"10, 20, 0"}],"remember":["ask first"],"drop":[],"stop":[]})";
    REQUIRE(agents::work::parse_turn(person, false, turn));
    CHECK(turn.say == "Okay");
    REQUIRE(turn.send.size() == 1);
    CHECK(turn.send[0].text == "Make a sun");
    REQUIRE(turn.act.size() == 1);
    CHECK(turn.act[0].id == "#17");
    CHECK(turn.act[0].field == "Placement.pos");
    CHECK(turn.act[0].value == "10, 20, 0");
    CHECK_FALSE(agents::work::parse_turn(person, true, turn));
    CHECK(turn.say == "Okay");
    CHECK_FALSE(agents::work::parse_turn(R"({"say":"bad","send":[],"act":[{"op":"create","id":"x","field":"","value":""}],"remember":[],"drop":[],"stop":[]})", false, turn));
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

TEST_CASE("work: a name finds its work by its words, and a handed-over work goes to the subagent") {
    using namespace agents::work;
    auto w = World::create(0);
    agents::install(*w);
    const Id main = w->create({}, agents::Identity{}), child = w->create(main, agents::Identity{});
    const Id ipad = w->create();
    const Id sun = make(*w, main, "Warm Sun", ipad, true);
    REQUIRE(sun);
    CHECK(name(*w, sun) == "Warm Sun");
    CHECK(find(*w, "warm-sun!") == sun);
    CHECK_FALSE(find(*w, "sun"));
    CHECK_FALSE(find(*w, ""));

    CHECK_FALSE(current(*w, main));
    REQUIRE(agents::send(*w, main, {}, "[work \"Warm Sun\", iPad 2] Make a sun", 0, uint8_t(agents::Kind::Message), {}, sun));
    REQUIRE(agents::send(*w, main, {}, "about nothing"));
    w->step();
    CHECK(current(*w, main) == sun);

    CHECK(hand_over(*w, main, child, "warm sun", "draw the sun") == sun);
    CHECK(w->parent(sun) == child);
    CHECK(w->get<Work>(sun)->from_person == 1);

    // One nobody asked for by name is the subagent's own, for the iPad of what the agent is at.
    const Id other = w->create(main, agents::Identity{});
    const Id own = hand_over(*w, main, other, "", "look up the weather");
    REQUIRE(own);
    CHECK(own != sun);
    CHECK(w->parent(own) == other);
    CHECK(name(*w, own) == "look up the weather");
    CHECK(w->get<Work>(own)->from_person == 0);
    CHECK(w->get<Work>(own)->ipad == ipad);

    w->add<Stopped>(sun);
    CHECK_FALSE(find(*w, "warm sun"));
    const std::string long_name(100, 'x');
    CHECK(name(*w, make(*w, main, long_name, ipad, true)).size() == 63);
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

TEST_CASE("work: what is for outside the board stands under its work once") {
    using namespace agents::work;
    auto w = World::create(0);
    const Id main = w->create({}, agents::Identity{});
    const Id job = make(*w, main, "report", {}, true);
    const Id request = outside(*w, job, "send", "the report");
    REQUIRE(request);
    CHECK(w->parent(request) == job);
    CHECK(outside(*w, job, "send", "the report") == request);
    CHECK(outside(*w, job, "publish", "the report") != request);
    CHECK_FALSE(outside(*w, job, "borrow", "the report"));
    CHECK_FALSE(outside(*w, main, "send", "the report"));
    w->add<Stopped>(job);
    CHECK_FALSE(outside(*w, job, "send", "another report"));
}

TEST_CASE("work: done needs a finished work that the last look saw as it is, with nothing open or wrong") {
    using agents::work::settle;
    using agents::work::Stand;
    using agents::work::State;
    const Stand now{3, 4, true}, old{3, 3, true}, running{3, 4, false};
    CHECK(settle(true, false, false, now, now) == State::Waiting);
    CHECK(settle(false, false, true, now, now) == State::Waiting);
    CHECK(settle(false, false, false, running, running) == State::Running);
    CHECK(settle(false, false, false, old, now) == State::Checking);
    CHECK(settle(false, true, false, now, now) == State::Checking);
    CHECK(settle(false, false, false, now, now) == State::Done);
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
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Open);
    CHECK(reader.active());
    CHECK(shared->starts == 1);
    CHECK(shared->request.words == "ASKED\nMay I send this: the report?\n\nTHEY SAID\nyes, send it");
    CHECK(shared->request.entries.empty());
    CHECK(shared->request.conversations.empty());
    CHECK_FALSE(shared->request.tail);
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Agreed);

    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Open);
    CHECK(reader.active());
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":false})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    CHECK_FALSE(reader.active());
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Open);
    CHECK(reader.active());
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true})"}}, {7, {}, {ModelEventKind::Error, {}, "failed"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    CHECK_FALSE(reader.active());
    CHECK(reader.begin("yes", "send", "the report", "yes, send it", said, reader_model()) == Consent::Open);
    CHECK(reader.active());
    shared->events = {{7, {}, {ModelEventKind::Text, {}, R"({"agreed":true,"extra":true})"}}, {7, {}, {ModelEventKind::End, {}, {}}}};
    CHECK(reader.poll() == Consent::Open);
    CHECK_FALSE(reader.active());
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

TEST_CASE("work: the histories of all agents are read on, each line with its work") {
    auto w = World::create(0);
    agents::install(*w);
    const Id main = w->create({}, agents::Identity{}), other = w->create({}, agents::Identity{}), job = w->create();
    agents::Histories histories;
    REQUIRE(histories.update(*w));
    REQUIRE(histories.of(main));
    CHECK(histories.of(main)->lines.empty());
    agents::send(*w, main, {}, "one", 0, uint8_t(agents::Kind::Message), {}, job);
    agents::send(*w, other, {}, "elsewhere");
    w->step();
    REQUIRE(histories.update(*w));
    agents::send(*w, main, {}, "two");
    w->step();
    REQUIRE(histories.update(*w));
    REQUIRE(histories.update(*w));
    const auto& lines = histories.of(main)->lines;
    REQUIRE(lines.size() == 2);
    CHECK(lines[0]->text == "one");
    CHECK(lines[0]->work == job);
    CHECK(lines[0]->made_ms > 0);
    CHECK(lines[1]->text == "two");
    CHECK_FALSE(lines[1]->work);
    w->destroy(other);
    REQUIRE(histories.update(*w));
    CHECK_FALSE(histories.of(other));
}

TEST_CASE("work: a model reads the board as things with their numbers and what was set on them") {
    auto w = World::create(0);
    board::Library library(*w);
    agents::install(*w);
    const Id root = library.open();
    const std::string milk = "Milk";
    text::Text words;
    words.utf8 = w->payloads().put(milk.data(), milk.size(), w->step_number());
    words.style.size = 30;
    Placement place;
    place.pos = {10, 20.5f, 0};
    const Id note = w->create(root, words, place);
    w->create(root, agents::Identity{});
    w->step();

    CHECK(agents::thing(*w, note) == "#" + std::to_string(note.v) + " (text::Text)");
    CHECK(agents::thing_named(agents::thing(*w, note)) == note);
    CHECK_FALSE(agents::thing_named("the clock"));

    text::Text before = *w->get<text::Text>(note);
    before.style.size = 20;
    before.style.color = {1, 0, 0, 1};
    std::vector<agents::FieldLine> fields;
    REQUIRE(agents::field_lines(*w, note, w->type<text::Text>(), reinterpret_cast<const std::byte*>(&before), fields));
    REQUIRE(fields.size() == 2);
    CHECK(fields[0].field == "style.size");
    CHECK(fields[0].now == "30");
    CHECK(fields[0].was == "20");
    CHECK(fields[1].field == "style.color");
    CHECK(fields[1].now == "0, 0, 0, 1");
    CHECK(fields[1].was == "1, 0, 0, 1");

    std::string board;
    REQUIRE(agents::board_text(*w, {}, {}, 200, board));
    CHECK(board.find(agents::thing(*w, note) + ":") != std::string::npos);
    CHECK(board.find("\"Milk\"") != std::string::npos);
    CHECK(board.find("10, 20.5, 0") != std::string::npos);
    CHECK(board.find("Identity") == std::string::npos);
    for (int i = 0; i < 5; ++i) w->create(root, words);
    w->step();
    REQUIRE(agents::board_text(*w, {}, {note}, 3, board));
    CHECK(board.find(agents::thing(*w, note)) == 0);
    CHECK(board.find("and 3 more things") != std::string::npos);
}
