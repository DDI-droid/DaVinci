#include "agent/work.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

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

LookUse look_use(Stand began, Stand now, bool was_open) {
    if (began == now) return LookUse::Fresh;
    if (began.person_lines != now.person_lines || was_open) return LookUse::Ignore;
    return LookUse::FirstQuestion;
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
