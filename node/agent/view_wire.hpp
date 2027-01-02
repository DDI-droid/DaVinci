#pragma once

#include "agent/view_read.hpp"
#include "davinci/bytes.hpp"

namespace dv::agent_view {

constexpr uint32_t kRead = 26, kPage = 27;

struct Request {
    Id agent, after, cursor;
    uint64_t offset = 0;
    bool wait = false;
    uint64_t input = 0, answered = 0;
    uint8_t talking = 0, words = 0;
};

inline std::vector<std::byte> encode(const Request& request) {
    Writer w;
    w.id(request.agent);
    w.id(request.after);
    w.id(request.cursor);
    w.u64(request.offset);
    w.u8(request.wait);
    w.u64(request.input);
    w.u64(request.answered);
    w.u8(request.talking);
    w.u8(request.words);
    return std::move(w.buf());
}

inline bool decode(std::span<const std::byte> bytes, Request& request) {
    Reader r(bytes);
    request.agent = r.id();
    request.after = r.id();
    request.cursor = r.id();
    request.offset = r.u64();
    const uint8_t wait = r.u8();
    request.wait = wait != 0;
    request.input = r.u64();
    request.answered = r.u64();
    request.talking = r.u8();
    request.words = r.u8();
    return !r.failed() && r.done() && wait <= 1 && request.talking <= 1 && request.words <= 1;
}

inline std::vector<std::byte> encode(const std::vector<AgentInfo>& agents, const Page& page) {
    Writer w;
    w.var(agents.size());
    for (const AgentInfo& agent : agents) {
        w.id(agent.id);
        w.id(agent.parent);
        w.id(agent.ipad);
        w.str(agent.name);
        w.id(agent.history.last);
        w.u64(agent.history.count);
        w.u64(agent.history.input);
        w.u64(agent.history.answered);
        w.u8(agent.history.talking);
        w.u8(bool(agent.history.words));
    }
    w.var(page.entries.size());
    for (const ReadEntry& entry : page.entries) {
        w.id(entry.id);
        w.id(entry.from);
        w.u64(entry.call);
        w.u8(entry.kind);
        w.u64(entry.offset);
        w.u8(entry.complete);
        w.str(entry.text);
    }
    w.id(page.next);
    w.u64(page.next_offset);
    w.u8(page.waiting);
    return std::move(w.buf());
}

inline bool decode(std::span<const std::byte> bytes, std::vector<AgentInfo>& agents, Page& page) {
    Reader r(bytes);
    agents.clear();
    page = {};
    const uint64_t count = r.var();
    if (r.failed() || count > r.left()) return false;
    for (uint64_t i = 0; i < count; ++i) {
        AgentInfo item;
        item.id = r.id();
        item.parent = r.id();
        item.ipad = r.id();
        item.name = r.str();
        item.history.last = r.id();
        item.history.count = r.u64();
        item.history.input = r.u64();
        item.history.answered = r.u64();
        item.history.talking = r.u8();
        if (r.u8()) item.history.words.lo = 1;
        if (r.failed()) return false;
        agents.push_back(std::move(item));
    }
    const uint64_t entries = r.var();
    if (r.failed() || entries > r.left() || entries > 128) return false;
    for (uint64_t i = 0; i < entries; ++i) {
        ReadEntry item;
        item.id = r.id();
        item.from = r.id();
        item.call = r.u64();
        item.kind = r.u8();
        item.offset = size_t(r.u64());
        item.complete = r.u8() != 0;
        item.text = r.str();
        if (r.failed()) return false;
        page.entries.push_back(std::move(item));
    }
    page.next = r.id();
    page.next_offset = size_t(r.u64());
    page.waiting = r.u8() != 0;
    return !r.failed() && r.done();
}

} // namespace dv::agent_view
