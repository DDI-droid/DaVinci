#include "agent/checks.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/prompts.hpp"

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
    settings.instructions = prompts::yes;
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
    if (model_) model_->cancel(call_);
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
        if (!call_) model_.reset();
    } catch (const std::exception&) {
        model_.reset();
    }
    return state_;
}

Consent YesReader::poll() {
    if (!model_) return state_;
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

State settle(bool question, bool wrong, bool outside_open, Stand looked, Stand now) {
    if (question || outside_open) return State::Waiting;
    if (!now.finished) return State::Running;
    return looked != now || wrong ? State::Checking : State::Done;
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

std::vector<Wrong> supported_wrong(std::span<const Wrong> wrong, size_t facts, bool finished, bool question_open, bool fresh) {
    std::vector<Wrong> result;
    if (!fresh || question_open) return result;
    for (const Wrong& item : wrong)
        if ((item.n == 0 && finished) || (item.n > 0 && uint64_t(item.n) <= facts)) result.push_back(item);
    return result;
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
