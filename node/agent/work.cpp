#include "agent/work.hpp"

#include <algorithm>
#include <cstring>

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

} // namespace dv::agents::work
