#include "agent/voice.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <unordered_map>

#include "agent/agents.hpp"
#include "davinci/lib/voice.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"

namespace dv::agent_voice {
namespace {

struct Turn {
    uint64_t call = 0, next = 0, heard = 0;
    bool answering = false, listening = false;
    std::string partial;
};

using Turns = std::unordered_map<Id, Turn, IdHash>;

std::string text(World& w, Hash128 hash) {
    const PayloadBytes* bytes = w.payloads().get(hash);
    return bytes && !bytes->empty() ? std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) : std::string{};
}

void wire(World& w, Id agent) {
    const agents::Identity* identity = w.get<agents::Identity>(agent);
    if (!identity || !identity->ipad) return;
    const Id ipad = identity->ipad;
    w.set(agent, SendTo<voice::Words>{kMainMachine});
    w.set(agent, SendTo<voice::Spoken>{kMainMachine});
    w.set(agent, SendTo<voice::Speak>{ipad});
    w.set(agent, SendTo<voice::Hush>{ipad});
}

void sentence(World& w, Id agent, Turn& turn, std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char c) { return std::isspace(c); });
    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char c) { return std::isspace(c); }).base();
    if (first >= last) return;
    value = std::string(first, last);
    const Hash128 body = w.payloads().put(value.data(), value.size(), w.step_number());
    w.emit(agent, voice::Speak{++turn.next, body});
}

void pieces(World& w, Id agent, Turn& turn, bool final) {
    size_t start = 0;
    for (size_t i = 0; i < turn.partial.size(); ++i) {
        const char c = turn.partial[i];
        if (c != '.' && c != '!' && c != '?') continue;
        if (c == '.' && i + 1 == turn.partial.size() && !final) continue;
        if (c == '.' && i + 1 < turn.partial.size() && !std::isspace(static_cast<unsigned char>(turn.partial[i + 1]))) continue;
        sentence(w, agent, turn, turn.partial.substr(start, i + 1 - start));
        start = i + 1;
    }
    turn.partial.erase(0, start);
    if (final) {
        sentence(w, agent, turn, turn.partial);
        turn.partial.clear();
    }
}

template <class Kind> bool is_stop(uint8_t value) {
    if constexpr (requires { Kind::Stop; }) return value == uint8_t(Kind::Stop);
    return false;
}

} // namespace

void install(World& w) {
    auto turns = std::make_shared<Turns>();
    w.on_add<agents::Identity>("dv.voice.agent", wire, Existing::Hear);
    w.on_remove<agents::Identity>("dv.voice.forget", [turns](World&, Id agent, const agents::Identity&) { turns->erase(agent); });
    w.on<voice::Words>("dv.voice.words", [turns](World& world, Id agent, const voice::Words& words) {
        const auto* identity = world.get<agents::Identity>(agent);
        if (!identity || !identity->ipad) return;
        const PayloadBytes* bytes = world.payloads().get(words.text);
        if (!bytes) return;
        const std::string value = bytes->empty() ? std::string{} : std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        Turn& turn = (*turns)[agent];
        turn.listening = words.talking != 0;
        if (!value.empty() && turn.answering) {
            world.emit(agent, voice::Hush{});
            turn.answering = false;
            turn.partial.clear();
        }
        agents::converse(world, agent, value, 0, words.final != 0, words.talking != 0);
    });
    w.on<voice::Spoken>("dv.voice.spoken", [turns](World& world, Id agent, const voice::Spoken& spoken) {
        const auto* identity = world.get<agents::Identity>(agent);
        if (!identity || !identity->ipad) return;
        Turn& turn = (*turns)[agent];
        if (spoken.number <= turn.heard || spoken.number > turn.next) return;
        const PayloadBytes* bytes = world.payloads().get(spoken.text);
        if (!bytes) return;
        turn.heard = spoken.number;
        if (bytes->empty()) return;
        const std::string value(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        agents::converse(world, agent, value, 1, true, false);
    });
    w.on<agents::Message>("dv.voice.answer", [turns](World& world, Id agent, const agents::Message& message) {
        const auto* identity = world.get<agents::Identity>(agent);
        if (!identity || !identity->ipad || message.from != agent) return;
        const auto* history = world.get<agents::History>(agent);
        if (message.input != (history ? history->input : 0)) return;
        Turn& turn = (*turns)[agent];
        if (turn.listening && !is_stop<agents::Kind>(message.kind)) return;
        if (is_stop<agents::Kind>(message.kind)) {
            world.emit(agent, voice::Hush{});
            turn.answering = false;
            turn.partial.clear();
        } else if (message.kind == uint8_t(agents::Kind::Speech)) {
            if (!turn.answering || turn.call != message.call) {
                world.emit(agent, voice::Hush{});
                turn.answering = true;
                turn.call = message.call;
                turn.partial.clear();
            }
            turn.partial += text(world, message.text);
            pieces(world, agent, turn, false);
        } else if (message.kind == uint8_t(agents::Kind::End) && turn.answering) {
            pieces(world, agent, turn, true);
            turn.answering = false;
        }
    });
}

} // namespace dv::agent_voice
