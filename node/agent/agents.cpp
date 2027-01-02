#include "agent/agents.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <limits>
#include <nlohmann/json.hpp>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {
std::string comparable_words(const PayloadBytes& bytes) {
    std::string result, word;
    auto finish = [&] {
        while (!word.empty() && std::string_view(".,;:!?").find(word.back()) != std::string_view::npos) word.pop_back();
        if (!word.empty()) {
            if (!result.empty()) result.push_back(' ');
            result += word;
            word.clear();
        }
    };
    for (const std::byte value : bytes) {
        const auto c = static_cast<unsigned char>(value);
        if (c == ' ') finish();
        else word.push_back(char(std::tolower(c)));
    }
    finish();
    return result;
}
} // namespace

uint16_t next_hand(World& w) {
    uint16_t largest = 0;
    w.query<const Identity>().each([&](Id, const Identity& identity) { largest = std::max(largest, identity.hand); });
    return largest == std::numeric_limits<uint16_t>::max() ? 0 : uint16_t(largest + 1);
}

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call, uint8_t kind, std::span<const ModelPicture> pictures, Id work) {
    Message message;
    message.from = from;
    message.text = w.payloads().put(text.data(), text.size(), w.step_number());
    if (!pictures.empty()) {
        Writer out;
        out.var(pictures.size());
        for (const auto& picture : pictures) {
            out.str(picture.media_type);
            out.bytes(picture.bytes.data(), picture.bytes.size());
        }
        message.pictures = w.payloads().put(out.buf().data(), out.size(), w.step_number());
    }
    message.call = call;
    message.kind = kind;
    message.work = work;
    return w.send(target, message);
}

bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking) {
    if (speaker && !final) return true;
    Message message;
    message.text = w.payloads().put(text.data(), text.size(), w.step_number());
    message.kind = uint8_t(speaker ? Kind::Heard : final ? Kind::Said : Kind::Words);
    message.talking = talking;
    return w.send(interaction, message);
}

void install(World& w) {
    w.on<Message>("dv.agents.message", [](World& world, Id agent, const Message& message) {
        const Identity* identity = world.get<Identity>(agent);
        if (!identity) return;
        if ((message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said) || message.kind == uint8_t(Kind::Heard)) && !identity->ipad) return;
        const PayloadBytes* body = world.payloads().get(message.text);
        if (!body) return world.report("agent message: its text is not here");
        const History* current = world.get<History>(agent);
        History next = current ? *current : History{};
        uint8_t kind = message.kind;
        bool late_result = false;
        Hash128 text = message.text;
        if (kind == uint8_t(Kind::Result)) {
            bool answered = false;
            std::string tool;
            for (Id id = next.last; id;) {
                const Entry* previous = world.get<Entry>(id);
                if (!previous) break;
                if (previous->call == message.call && previous->kind == uint8_t(Kind::Result)) answered = true;
                if (previous->call == message.call && previous->kind == uint8_t(Kind::Tool)) {
                    if (const PayloadBytes* name = world.payloads().get(previous->text); name && !name->empty())
                        tool.assign(reinterpret_cast<const char*>(name->data()), name->size());
                    break;
                }
                id = previous->previous;
            }
            if (answered) {
                const auto parsed = nlohmann::json::parse(tool, nullptr, false);
                if (parsed.is_object()) {
                    const auto name = parsed.find("name");
                    if (name != parsed.end() && name->is_string()) tool = name->get<std::string>();
                }
                std::string value = tool.empty() ? "Tool" : tool;
                value += ": ";
                if (!body->empty()) value.append(reinterpret_cast<const char*>(body->data()), body->size());
                text = world.payloads().put(value.data(), value.size(), world.step_number());
                kind = uint8_t(Kind::Message);
                late_result = true;
            }
        }
        if (message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said)) {
            const Hash128 words = body->empty() ? Hash128{} : message.text;
            next.stopped = 0;
            if (next.words != words) {
                const PayloadBytes* previous = next.words ? world.payloads().get(next.words) : nullptr;
                if (!previous || comparable_words(*previous) != comparable_words(*body)) ++next.input;
            }
            next.words = words;
            next.talking = message.talking;
            if (message.kind == uint8_t(Kind::Words)) {
                world.set(agent, next);
                return;
            }
            next.words = {};
        } else if (kind == uint8_t(Kind::Message) || kind == uint8_t(Kind::Result)) {
            if (kind == uint8_t(Kind::Message) && !late_result) next.stopped = 0;
            ++next.input;
        } else if (kind == uint8_t(Kind::Stop)) {
            ++next.stops;
            next.stopped = 1;
            next.stop_input = ++next.input;
            next.answered = next.input;
        } else if (kind != uint8_t(Kind::Heard) && !(kind == uint8_t(Kind::Handoff) && !message.target) && !(kind == uint8_t(Kind::Error) && message.from == agent && message.call == 0) &&
                   (message.input < next.stop_input || (identity->replace_on_input && message.input != next.input))) {
            return;
        }
        const uint64_t made = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        next.last = world.create(agent, Entry{next.last, message.from, message.call, text, kind, message.provider_state,
            message.tokens_fresh, message.tokens_cached, message.tokens_written, message.tokens_output, message.usage_available, message.pictures, made, message.work});
        ++next.count;
        if (kind == uint8_t(Kind::End)) next.answered = message.input;
        world.set(agent, next);
        if (message.kind == uint8_t(Kind::Handoff) && message.target) {
            Message forwarded;
            forwarded.from = agent;
            forwarded.text = message.text;
            forwarded.call = message.call;
            world.send(message.target, forwarded);
        }
    });
}

} // namespace dv::agents
