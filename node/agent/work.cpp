#include "agent/work.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "agent/agents.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents::work {
namespace {
std::string plain(std::string_view text) {
    std::string result;
    bool space = false;
    for (unsigned char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (space && !result.empty()) result.push_back(' ');
            result.push_back(static_cast<char>(c));
            space = false;
        } else space = true;
    }
    return result;
}

bool text_of(World& w, Id owner, Hash128 hash, std::string& text) {
    if (!hash) { text.clear(); return true; }
    Payloads::For needed(w.payloads(), owner);
    const auto* bytes = w.payloads().fetch(hash, w.step_number());
    if (!bytes) return false;
    if (bytes->empty()) text.clear();
    else text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    return true;
}

bool find(World& w, std::string_view name, Id& found) {
    const std::string target = plain(name);
    if (target.empty()) return false;
    bool complete = true;
    w.query<const Work>().each([&](Id id, const Work& value) {
        if (value.state == uint8_t(Status::Stopped)) return;
        std::string existing;
        if (!text_of(w, id, value.name, existing)) { complete = false; return; }
        if (plain(existing) == target) {
            if (found) complete = false;
            else found = id;
        }
    });
    return complete;
}
} // namespace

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

Id send_named(World& w, Id main, Id interaction, std::string_view name, std::string_view text) {
    const Identity* speaker = w.get<Identity>(interaction);
    if (!speaker || !speaker->ipad || !w.has<Identity>(main)) return {};
    const Id ipad = speaker->ipad;
    Id target;
    if (!find(w, name, target)) return {};
    bool created = false;
    if (!target) {
        Work value;
        value.ipad = ipad;
        value.name = w.payloads().put(name.data(), name.size(), w.step_number());
        Identity identity;
        identity.hand = agents::next_hand(w);
        if (!identity.hand) { w.report("agent: no hand numbers remain"); return {}; }
        const size_t count = std::min(name.size(), sizeof(identity.name) - 1);
        std::memcpy(identity.name, name.data(), count);
        target = w.create(main, identity, value);
        created = true;
    }
    const Work* value = w.get<Work>(target);
    if (!value) { if (created) w.destroy(target); return {}; }
    Work next = *value;
    std::string message(text);
    if (next.question) {
        std::string question;
        if (!text_of(w, target, next.question, question)) return {};
        message += " [said while this was open: " + question + "]";
    }
    if (!agents::send(w, target, interaction, message)) { if (created) w.destroy(target); return {}; }
    ++next.version;
    next.finished = 0;
    next.tries = 0;
    next.state = uint8_t(Status::Running);
    w.set(target, next);
    return target;
}

bool stop_named(World& w, Id interaction, std::string_view name) {
    Id target;
    if (!find(w, name, target) || !target) return false;
    const Work* current = w.get<Work>(target);
    if (!current) return false;
    Work next = *current;
    if (!agents::send(w, target, interaction, "Stop.", 0, uint8_t(Kind::Stop))) return false;
    next.state = uint8_t(Status::Stopped);
    ++next.version;
    w.set(target, next);
    return true;
}

bool finish(World& w, Id work, std::string_view report) {
    const Work* current = w.get<Work>(work);
    if (!current || current->state == uint8_t(Status::Stopped)) return false;
    Work next = *current;
    next.report = w.payloads().put(report.data(), report.size(), w.step_number());
    next.finished = 1;
    next.state = uint8_t(Status::Checking);
    ++next.version;
    w.set(work, next);
    return true;
}

Id outside(World& w, Id work, std::string_view action, std::string_view what) {
    const Work* current = w.get<Work>(work);
    if (!current || current->state == uint8_t(Status::Stopped) || what.empty() ||
        (action != "buy" && action != "send" && action != "publish" && action != "delete")) return {};
    Work next = *current;
    Id existing;
    bool complete = true;
    w.query<const Outside>().each([&](Id id, const Outside& value) {
        if (w.parent(id) != work) return;
        std::string content;
        if (!text_of(w, id, value.what, content)) { complete = false; return; }
        if (content == what) existing = id;
    });
    if (!complete) return {};
    if (existing) return existing;
    Outside request;
    request.action = w.payloads().put(action.data(), action.size(), w.step_number());
    request.what = w.payloads().put(what.data(), what.size(), w.step_number());
    const Id id = w.create(work, request);
    if (!id) return {};
    ++next.version;
    next.state = uint8_t(Status::Waiting);
    w.set(work, next);
    return id;
}

} // namespace dv::agents::work
