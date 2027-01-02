#include "agent/work.hpp"

#include <algorithm>
#include <cstring>

#include "agent/agents.hpp"
#include "agent/history.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents::work {

namespace {

std::string plain(std::string_view text) {
    std::string result;
    bool space = false;
    for (unsigned char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        const bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80;
        if (word && space && !result.empty()) result.push_back(' ');
        if (word) result.push_back(static_cast<char>(c));
        space = !word;
    }
    return result;
}

Hash128 put(World& w, std::string_view text) { return w.payloads().put(text.data(), text.size(), w.step_number()); }

} // namespace

std::string name(World& w, Id work) {
    const Work* const value = w.get<Work>(work);
    return value ? std::string(value->name, strnlen(value->name, sizeof(value->name))) : std::string();
}

Id find(World& w, std::string_view wanted) {
    const std::string words = plain(wanted);
    Id found;
    if (!words.empty())
        w.query<const Work>().each([&](Id id, const Work&) {
            if (!w.has<Stopped>(id) && plain(name(w, id)) == words && (!found || id < found)) found = id;
        });
    return found;
}

Id make(World& w, Id agent, std::string_view wanted, Id ipad, bool from_person) {
    Work work;
    work.ipad = ipad;
    work.from_person = from_person;
    size_t size = std::min(wanted.size(), sizeof(work.name) - 1);
    while (size < wanted.size() && size > 0 && (static_cast<unsigned char>(wanted[size]) & 0xC0) == 0x80) --size;
    std::memcpy(work.name, wanted.data(), size);
    return w.create(agent, work);
}

Id hand_over(World& w, Id agent, Id child, std::string_view wanted, std::string_view description) {
    const Id work = wanted.empty() ? Id{} : find(w, wanted);
    if (work && w.parent(work) == agent && w.set_parent(work, child)) return work;
    const Work* const now = w.get<Work>(current(w, agent));
    return make(w, child, wanted.empty() ? description : wanted, now ? now->ipad : Id{}, false);
}

Id current(World& w, Id agent) {
    const History* const history = w.get<History>(agent);
    for (Id id = history ? history->last : Id{}; id;) {
        const Entry* const entry = w.get<Entry>(id);
        if (!entry) break;
        if (entry->kind == uint8_t(Kind::Message) && w.has<Work>(entry->work)) return entry->work;
        id = entry->previous;
    }
    return {};
}

Id outside(World& w, Id work, std::string_view action, std::string_view what) {
    if (!w.has<Work>(work) || w.has<Stopped>(work) || what.empty()) return {};
    if (action != "buy" && action != "send" && action != "publish" && action != "delete") return {};
    const Outside asked{put(w, action), put(w, what)};
    Id there;
    w.query<const Outside>().each([&](Id id, const Outside& o) {
        if (w.parent(id) == work && o.action == asked.action && o.what == asked.what) there = id;
    });
    return there ? there : w.create(work, asked);
}

bool update_wishes(World& w, Id interaction, std::span<const std::string> remember, std::span<const std::string> drop) {
    const Identity* identity = w.get<Identity>(interaction);
    if (!identity || !identity->ipad) return false;
    std::vector<std::string> dropped;
    dropped.reserve(drop.size());
    for (const auto& value : drop) dropped.push_back(plain(value));
    std::vector<Id> remove;
    bool complete = true;
    if (!dropped.empty()) w.query<const Wish>().each([&](Id id, const Wish& wish) {
        if (w.parent(id) != interaction) return;
        std::string text;
        if (!text_of(w, id, wish.text, text)) { complete = false; return; }
        const std::string prior = plain(text);
        if (std::any_of(dropped.begin(), dropped.end(), [&](const auto& d) {
                return prior.find(d) != std::string::npos || d.find(prior) != std::string::npos;
            })) remove.push_back(id);
    });
    if (!complete) return false;
    std::vector<Id> added;
    for (const auto& text : remember) {
        Wish wish;
        wish.text = w.payloads().put(text.data(), text.size(), w.step_number());
        wish.made_step = w.step_number();
        const Id id = w.create(interaction, wish);
        if (!id) {
            for (Id created : added) w.destroy(created);
            return false;
        }
        added.push_back(id);
    }
    for (Id id : remove) w.destroy(id);
    return true;
}

bool wish_lines(World& w, Id board, std::vector<WishLine>& lines) {
    struct Row { uint64_t step; Id id, interaction; std::string text; };
    std::vector<Row> rows;
    bool complete = true;
    w.query<const Wish>().each([&](Id id, const Wish& wish) {
        const Id interaction = w.parent(id);
        const Identity* identity = w.get<Identity>(interaction);
        if (!identity || !identity->ipad || w.parent(interaction) != board) return;
        std::string text;
        if (!text_of(w, id, wish.text, text)) { complete = false; return; }
        rows.push_back({wish.made_step, id, interaction, std::move(text)});
    });
    if (!complete) return false;
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.step != b.step ? a.step < b.step : a.id < b.id;
    });
    std::vector<WishLine> result;
    result.reserve(rows.size());
    for (auto& row : rows) result.push_back({row.interaction, std::move(row.text)});
    lines = std::move(result);
    return true;
}

} // namespace dv::agents::work
