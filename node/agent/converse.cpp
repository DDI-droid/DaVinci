#include "agent/agents.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "agent/act.hpp"
#include "agent/forms.hpp"
#include "agent/history.hpp"
#include "agent/prompts.hpp"
#include "agent/show.hpp"
#include "agent/work.hpp"
#include "davinci/bytes.hpp"
#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {
namespace {

using Clock = std::chrono::steady_clock;
using namespace work;

struct News {
    Id work;
    Checked checked;
    std::vector<Id> outside;
    bool question = false, done = false;
};

uint64_t now_ms() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

ModelSettings settings(bool news) {
    ModelSettings out;
    out.instructions = std::string(prompts::interaction);
    out.form_json = interaction_form(news);
    return out;
}

struct Conversation {
    World& w;
    Id agent;
    const ModelFactory& factory;
    Histories histories;
    HistoryCache own;
    Identity identity;
    History history;
    std::unique_ptr<Model> models[2];
    Model* model = nullptr;
    std::shared_ptr<ModelRequest> request;
    std::vector<News> news;
    uint64_t call = 0, call_input = 0, person_seen = 0, token = 0, stops = 0, last_input = 0;
    bool initialized = false, news_call = false, failed = false, spoken = false;
    std::string answer;
    Clock::time_point retry_at{}, news_at{};
    std::string pending_news;
    unsigned failures = 0;

    Conversation(World& world, Id id, const ModelFactory& make) : w(world), agent(id), factory(make) {}

    bool refresh() {
        const Identity* current = w.get<Identity>(agent);
        if (!current || !current->ipad) return false;
        identity = *current;
        const History* h = w.get<History>(agent);
        history = h ? *h : History{};
        return own.update(w, agent, history) && histories.update(w);
    }

    Id main_agent() {
        Id result;
        w.query<const Identity>().each([&](Id id, const Identity& other) {
            if (!other.ipad && w.parent(id) == w.parent(agent) && (!result || id < result)) result = id;
        });
        return result;
    }

    bool question_in_air() const {
        bool question = false;
        if (const auto* one = histories.of(agent)) for (const Line* line : one->lines) {
            if (line->kind == uint8_t(Kind::Said) || line->kind == uint8_t(Kind::Heard)) question = false;
            else if (line->kind == uint8_t(Kind::Speech) && line->text.find('?') != std::string::npos) question = true;
        }
        return question;
    }

    bool work_text(std::string& out) {
        out.clear();
        bool ready = true;
        w.query<const Work>().each([&](Id id, const Work& work) {
            if (w.has<Stopped>(id)) return;
            const Checked* c = w.get<Checked>(id);
            std::string question, choices, report;
            if (c && (!text_of(w, id, c->question, question) || !text_of(w, id, c->choices, choices) || !text_of(w, id, c->report, report))) {
                ready = false; return;
            }
            static constexpr const char* states[] = {"running", "waiting", "checking", "done"};
            out += "Work \"" + name(w, id) + "\" (for " + ipad_name(work.ipad) + "): ";
            out += c && c->state < 4 ? states[c->state] : "running";
            out += "\n  asked for:";
            bool first = true;
            for (const auto& [who, one] : histories.all()) for (const Line* line : one.lines)
                if (line->kind == uint8_t(Kind::Message) && line->work == id) {
                    out += first ? " " : " / ";
                    out += line->text;
                    first = false;
                }
            if (!question.empty()) out += "\n  open question: " + question;
            if (!choices.empty()) out += "\n  chosen, nobody said it: " + choices;
            if (!report.empty()) out += "\n  report: " + report;
            out += "\n";
        });
        if (out.empty()) out = "none\n";
        return ready;
    }

    bool collect_news(std::string& text) {
        text.clear(); news.clear();
        uint64_t newest = 0;
        for (const auto& [who, one] : histories.all()) if (one.identity.ipad)
            for (const Line* line : one.lines) if (line->kind == uint8_t(Kind::Said)) newest = std::max(newest, line->made_ms);
        bool ready = true;
        w.query<const Work>().each([&](Id id, const Work& work) {
            if (work.ipad != identity.ipad || w.has<Stopped>(id)) return;
            const Checked* checked = w.get<Checked>(id);
            const Told* told = w.get<Told>(id);
            News item; item.work = id; if (checked) item.checked = *checked;
            w.children(id, [&](Id child) {
                const Outside* outside = w.get<Outside>(child);
                if (!outside) return;
                const Answer* a = w.get<Answer>(child);
                const Asked* asked = w.get<Asked>(child);
                if ((a && a->consent != uint8_t(Consent::Open)) || (asked && (asked->at_ms || asked->told >= 2))) return;
                std::string action, what;
                if (!text_of(w, child, outside->action, action) || !text_of(w, child, outside->what, what)) { ready = false; return; }
                text += "- \"" + name(w, id) + "\" wants to " + action + ": " + what + ". It needs the person's own yes; if you're asking for exactly that already, say nothing.\n";
                item.outside.push_back(child);
            });
            if (checked && checked->question && checked->lines_ms == newest && (!told || told->question != checked->question || told->question_ms != checked->lines_ms)) {
                std::string question;
                if (!text_of(w, id, checked->question, question)) ready = false;
                else {
                    text += "- \"" + name(w, id) + "\" has a question: " + question + ((!told || !told->asked) ? " They haven't been asked yet." : "") + "\n";
                    item.question = true;
                }
            }
            if (checked && checked->state == uint8_t(State::Done) && checked->done && (!told || checked->done != told->done)) {
                std::string report, choices, wrong;
                if (!text_of(w, id, checked->report, report) || !text_of(w, id, checked->choices, choices) || !text_of(w, id, checked->wrong, wrong)) ready = false;
                else {
                    text += "- \"" + name(w, id) + "\" is finished: " + report + (choices.empty() ? "\n  Nothing in it was left open." : "\n  Chosen, nobody said it: " + choices);
                    if (!wrong.empty()) text += "\n  The companion still sees: " + wrong;
                    text += "\n"; item.done = true;
                }
            }
            if (item.question || item.done || !item.outside.empty()) news.push_back(std::move(item));
        });
        return ready;
    }

    bool begin(bool is_news, const std::string& event) {
        news_call = is_news;
        std::string common, works;
        if (!common_text(w, histories, identity.ipad, {}, true, common) || !work_text(works)) return false;
        auto& selected = models[is_news ? 1 : 0];
        if (!selected && factory) {
            const auto encoded = encode_model_settings(settings(is_news));
            selected = factory(encoded);
        }
        model = selected.get();
        if (!model) return false;
        request = std::make_shared<ModelRequest>();
        request->input = history.input;
        request->history = history.last;
        request->words = common + "\n\nWORKS\n" + works + "\nYou talk with " + ipad_name(identity.ipad) + ".\nNOW\n" + event;
        call = model->start(request);
        if (!call) { model = nullptr; return false; }
        call_input = history.input; news_call = is_news; failed = spoken = false; answer.clear(); ++token;
        return true;
    }

    void entry(Kind kind, std::string_view text, const ModelUsage& usage = {}) {
        Message out;
        out.from = agent; out.kind = uint8_t(kind); out.input = call_input; out.call = token;
        out.text = w.payloads().put(text.data(), text.size(), w.step_number());
        out.tokens_fresh = usage.fresh; out.tokens_cached = usage.cached; out.tokens_written = usage.written;
        out.tokens_output = usage.output; out.usage_available = usage.available;
        w.send(agent, out);
    }

    bool dispatch(const Send& message) {
        const Id main = main_agent();
        if (!main || message.work.empty() || message.text.empty()) return false;
        Id id = find(w, message.work);
        std::string text = message.text;
        if (id) {
            if (const Checked* checked = w.get<Checked>(id); checked && checked->question) {
                std::string question;
                if (!text_of(w, id, checked->question, question)) return false;
                if (!question.empty()) text += " [said while this was open: " + question + "]";
            }
        } else id = make(w, main, message.work, identity.ipad, true);
        if (!id || !send(w, w.parent(id), agent, "[work \"" + message.work + "\", " + ipad_name(identity.ipad) + "] " + text, 0, uint8_t(Kind::Message), {}, id)) return false;
        entry(Kind::Handoff, "sent to \"" + message.work + "\": " + message.text);
        return true;
    }

    bool finish(const ModelUsage& usage) {
        Turn turn;
        if (failed || !parse_turn(answer, news_call, turn)) return false;
        if (!turn.send.empty() && !main_agent()) return false;
        for (const Send& item : turn.send) {
            if (item.work.empty() || item.text.empty()) return false;
            if (const Id id = find(w, item.work)) if (const Checked* checked = w.get<Checked>(id)) {
                std::string question;
                if (!text_of(w, id, checked->question, question)) return false;
            }
        }
        if (!news_call && !update_wishes(w, agent, turn.remember, turn.drop)) return false;
        for (const Send& item : turn.send) if (!dispatch(item)) return false;
        for (const Act& item : turn.act) { std::string did; apply_act(w, item, did); entry(Kind::Handoff, did); }
        for (const std::string& value : turn.stop) if (const Id id = find(w, value)) {
            const Id owner = w.parent(id);
            w.set(id, Stopped{});
            if (owner == main_agent()) send(w, owner, agent, "Stop the work \"" + value + "\".", 0, uint8_t(Kind::Message), {}, id);
            else send(w, owner, agent, {}, 0, uint8_t(Kind::Stop), {}, id);
            entry(Kind::Handoff, "stopped \"" + value + "\"");
        }
        if (!spoken && !turn.say.empty()) { entry(Kind::Speech, turn.say); spoken = true; }
        if (news_call) for (const News& item : news) {
            Told told = w.get<Told>(item.work) ? *w.get<Told>(item.work) : Told{};
            if (item.question) { told.question = item.checked.question; told.question_ms = item.checked.lines_ms; }
            if (item.done) told.done = item.checked.done;
            const bool question = turn.say.find('?') != std::string::npos || question_in_air();
            if (question) told.asked = 1;
            for (Id id : item.outside) {
                Asked asked = w.get<Asked>(id) ? *w.get<Asked>(id) : Asked{};
                if (asked.told < 255) ++asked.told;
                if (question) asked.at_ms = now_ms();
                if (!asked.at_ms && asked.told >= 2) {
                    const Outside* outside = w.get<Outside>(id);
                    std::string action, what;
                    if (outside && text_of(w, id, outside->action, action) && text_of(w, id, outside->what, what)) {
                        entry(Kind::Speech, "May I " + action + " this: " + what + "?");
                        asked.at_ms = now_ms();
                        told.asked = 1;
                    }
                }
                w.set(id, asked);
            }
            w.set(item.work, told);
        }
        entry(Kind::End, {}, usage);
        return true;
    }

    void delay() {
        ++failures;
        retry_at = Clock::now() + std::chrono::seconds(std::min(30u, 1u << std::min(failures - 1, 5u)));
        if (failures == 3 && !news_call) { entry(Kind::Speech, "Sorry, I can't think right now."); push(w); }
    }

    void run() {
        if (!pull(w)) return;
        while (w.alive(agent)) {
            if (!refresh()) { if (!wait(w, 0.01)) return; continue; }
            if (!initialized) {
                bool unanswered = false;
                if (const auto* one = histories.of(agent)) for (const Line* line : one->lines) {
                    if (line->kind == uint8_t(Kind::Said)) unanswered = true;
                    else if (line->kind == uint8_t(Kind::End)) unanswered = false;
                }
                person_seen = unanswered ? 0 : own.last_said;
                last_input = history.input; stops = history.stops; token = own.max_call; initialized = true;
            }
            if (history.input != last_input) { last_input = history.input; failures = 0; retry_at = {}; }
            const bool speaking = history.talking || bool(history.words);
            if (history.stops != stops || (model && (history.input != call_input || speaking || own.last_said > person_seen))) {
                stops = history.stops;
                if (model && call) model->cancel(call);
                model = nullptr; call = 0; answer.clear(); news.clear();
            }
            if (!model && !history.stopped && !speaking && Clock::now() >= retry_at) {
                if (own.last_said > person_seen) {
                    std::string words;
                    if (const auto* one = histories.of(agent)) for (auto it = one->lines.rbegin(); it != one->lines.rend(); ++it)
                        if ((*it)->kind == uint8_t(Kind::Said)) { words = (*it)->text; break; }
                    if (begin(false, ipad_name(identity.ipad) + " has just said: \"" + words + "\"")) person_seen = own.last_said;
                    else delay();
                } else {
                    std::string text;
                    if (collect_news(text)) {
                        if (text != pending_news) { pending_news = text; news_at = Clock::now() + std::chrono::milliseconds(150); }
                        if (!text.empty() && Clock::now() >= news_at && !begin(true, "News from the works, the person hasn't heard any of it:\n" + text)) delay();
                    }
                }
            }
            if (model) {
                bool changed = false;
                for (const ModelEvent& event : model->poll()) {
                    if (event.call != call) continue;
                    if (event.piece.kind == ModelEventKind::Text) answer += event.piece.text;
                    else if (event.piece.kind == ModelEventKind::Speech && !event.piece.text.empty() && !spoken && !speaking) {
                        entry(Kind::Speech, event.piece.text); push(w); spoken = true;
                    } else if (event.piece.kind == ModelEventKind::Error) failed = true;
                    else if (event.piece.kind == ModelEventKind::End) {
                        if (finish(event.usage)) { failures = 0; retry_at = {}; if (news_call) pending_news.clear(); }
                        else { if (!news_call) person_seen = 0; delay(); }
                        model = nullptr; call = 0; changed = true; break;
                    }
                }
                if (changed) push(w);
            }
            double seconds = model ? 0.001 : kForever;
            if (!model) {
                bool active = false;
                w.query<const Work>().each([&](Id id, const Work& work) {
                    const Checked* checked = w.get<Checked>(id);
                    if (work.ipad == identity.ipad && !w.has<Stopped>(id) && (!checked || checked->state != uint8_t(State::Done))) active = true;
                });
                if (active) seconds = 0.1;
                const auto now = Clock::now();
                if (retry_at > now) seconds = std::min(seconds, std::chrono::duration<double>(retry_at - now).count());
                if (!pending_news.empty() && news_at > now) seconds = std::min(seconds, std::chrono::duration<double>(news_at - now).count());
            }
            if (!wait(w, seconds)) return;
        }
        if (model && call) model->cancel(call);
    }
};

} // namespace

void converse_loop(World& w, Id agent, const ModelFactory& model) { Conversation(w, agent, model).run(); }

} // namespace dv::agents
