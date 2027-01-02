#include "agent/work.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

#include <nlohmann/json.hpp>

#include "davinci/payloads.hpp"

namespace dv::agents::work {
namespace {

bool word(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

std::vector<std::string> words(std::string_view text) {
    std::vector<std::string> out;
    bool in_word = false;
    for (unsigned char c : text) {
        if (!word(c)) { in_word = false; continue; }
        if (!in_word) out.emplace_back();
        out.back().push_back(char(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c));
        in_word = true;
    }
    return out;
}

std::string_view without_speaker(std::string_view text) {
    size_t pos = 0;
    while (pos < text.size() && !word(static_cast<unsigned char>(text[pos])) && text[pos] != '_') ++pos;
    const size_t start = pos;
    while (pos < text.size() && (word(static_cast<unsigned char>(text[pos])) || text[pos] == '_')) ++pos;
    if (pos > start && text.substr(pos, 2) == ": ") return text.substr(pos + 2);
    return text;
}

bool within(const std::vector<std::string>& wanted, const std::vector<std::string>& line) {
    auto at = line.begin();
    for (const std::string& item : wanted) {
        at = std::find(at, line.end(), item);
        if (at == line.end()) return false;
        ++at;
    }
    return true;
}

} // namespace

ModelSettings yes_settings(ModelSettings settings) {
    settings.instructions = "Somebody was asked whether something should be done for them outside their own board: bought, sent, published or deleted. You see the question and what they said. `agreed`: true only if their words clearly agree to exactly this. Leaving it to somebody else (\"you decide\"), a question, a condition that isn't met yet, doubt, or agreeing to something else is no agreement.";
    settings.effort = "low";
    settings.tools_json.clear();
    settings.form_json = R"({"type":"object","additionalProperties":false,"properties":{"agreed":{"type":"boolean"}},"required":["agreed"]})";
    return settings;
}

ModelRequest yes_request(std::string_view action, std::string_view what, std::string_view quote) {
    ModelRequest request;
    request.words = "ASKED\nMay I " + std::string(action) + " this: " + std::string(what) + "?\n\nTHEY SAID\n" + std::string(quote);
    return request;
}

Consent YesReader::begin(std::string_view answer, std::string_view action, std::string_view what, std::string_view quote,
                         std::span<const std::string> since_asked, std::unique_ptr<Model> model) {
    if (model_ && state_ == Consent::Checking) model_->cancel(call_);
    model_.reset();
    call_ = 0;
    text_.clear();
    error_ = false;
    state_ = Consent::Open;
    if ((answer != "yes" && answer != "no") || !stands(quote, since_asked)) return state_;
    if (answer == "no") return state_ = Consent::Declined;
    if (!model) return state_;
    model_ = std::move(model);
    try {
        call_ = model_->start(yes_request(action, what, quote));
        if (call_) state_ = Consent::Checking;
        else model_.reset();
    } catch (const std::exception&) {
        model_.reset();
    }
    return state_;
}

Consent YesReader::poll() {
    if (state_ != Consent::Checking) return state_;
    bool ended = false;
    try {
        for (const auto& event : model_->poll()) {
            if (event.call != call_) continue;
            if (event.piece.kind == ModelEventKind::Text) {
                if (text_.size() + event.piece.text.size() > 65536) error_ = true;
                else text_ += event.piece.text;
            } else if (event.piece.kind == ModelEventKind::End) ended = true;
            else if (event.piece.kind != ModelEventKind::Reasoning) error_ = true;
        }
    } catch (const std::exception&) { error_ = true; ended = true; }
    if (!ended && model_->active()) return state_;
    if (!ended) error_ = true;
    const auto result = nlohmann::json::parse(text_, nullptr, false);
    state_ = !error_ && result.is_object() && result.size() == 1 && result.contains("agreed") &&
                     result["agreed"].is_boolean() && result["agreed"].get<bool>() ? Consent::Agreed : Consent::Open;
    model_.reset();
    return state_;
}

Status settle(Status current, bool question, bool wrong, bool outside_pending, Stand looked, Stand now) {
    if (current == Status::Stopped) return Status::Stopped;
    if (question || outside_pending) return Status::Waiting;
    if (!now.finished) return Status::Running;
    if (looked != now || wrong) return Status::Checking;
    return Status::Done;
}

LookUse look_use(Stand began, Stand now, bool was_open) {
    if (began == now) return LookUse::Fresh;
    if (began.person_lines != now.person_lines || was_open) return LookUse::Ignore;
    return LookUse::FirstQuestion;
}

bool is_choice(bool here_too, std::string_view quote, std::string_view other, std::span<const std::string> lines) {
    const bool has_other = std::any_of(other.begin(), other.end(), [](unsigned char c) { return !std::isspace(c); });
    return (has_other || !stands(quote, lines)) && !(here_too && quote.empty());
}

bool update_choices(World& w, Id work, std::span<const ChoiceFact> facts, std::span<const FactReview> reviews,
                    std::span<const std::string> person_lines) {
    if (!w.get<Work>(work)) return false;
    struct Made { Id entity; std::string what, value; };
    std::vector<Made> wanted;
    for (size_t i = 0; i < facts.size(); ++i) {
        const ChoiceFact& fact = facts[i];
        const FactReview* row = nullptr;
        for (const FactReview& review : reviews)
            if (review.n > 0 && uint64_t(review.n) == i + 1) row = &review;
        const std::string_view quote = row ? std::string_view(row->quote) : std::string_view{};
        const std::string_view other = row ? std::string_view(row->other) : std::string_view("?");
        if (!is_choice(fact.here_too, quote, other, person_lines)) continue;
        if (!w.store().alive(fact.entity)) return false;
        const size_t split = fact.text.find(": ");
        wanted.push_back({fact.entity, row ? row->what : fact.text.substr(0, split),
                          split == std::string::npos ? fact.text : fact.text.substr(split + 2)});
    }
    std::vector<Id> old;
    w.query<const Choice>().each([&](Id id, const Choice& choice) { if (choice.work == work) old.push_back(id); });
    std::vector<Id> created;
    for (const Made& item : wanted) {
        Choice choice;
        choice.work = work;
        choice.what = w.payloads().put(item.what.data(), item.what.size(), w.step_number());
        choice.value = w.payloads().put(item.value.data(), item.value.size(), w.step_number());
        const Id id = w.create(item.entity, choice);
        if (!id) {
            for (Id made : created) w.destroy(made);
            return false;
        }
        created.push_back(id);
    }
    for (Id id : old) w.destroy(id);
    return true;
}

bool stands(std::string_view quote, std::span<const std::string> lines) {
    std::vector<std::vector<std::string>> prepared;
    prepared.reserve(lines.size());
    for (const std::string& line : lines) prepared.push_back(words(line));
    bool any = false;
    const auto check = [&](std::string_view piece) {
        const auto wanted = words(without_speaker(piece));
        if (wanted.empty()) return true;
        any = true;
        return std::any_of(prepared.begin(), prepared.end(), [&](const auto& line) { return within(wanted, line); });
    };
    size_t begin = 0;
    for (size_t pos = 0; pos < quote.size();) {
        size_t length = 0;
        if (quote.substr(pos, 3) == "..." || quote.substr(pos, 3) == "\xe2\x80\xa6") length = 3;
        else if (quote[pos] == '\n') length = 1;
        else if ((quote[pos] == '.' || quote[pos] == '!' || quote[pos] == '?') && pos + 1 < quote.size() && quote[pos + 1] == ' ') {
            ++pos;
            length = 1;
        }
        if (!length) { ++pos; continue; }
        if (!check(quote.substr(begin, pos - begin))) return false;
        pos += length;
        begin = pos;
    }
    return check(quote.substr(begin)) && any;
}

} // namespace dv::agents::work
