#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "agent/agents.hpp"
#include "davinci/payloads.hpp"

namespace dv::agent_view {

struct AgentInfo {
    Id id, parent, ipad;
    std::string name;
    agents::History history;
};
struct ReadEntry {
    Id id, from;
    uint64_t call = 0;
    uint8_t kind = 0;
    std::string text;
    size_t offset = 0;
    bool complete = true;
};
struct Page {
    std::vector<ReadEntry> entries;
    Id next;
    size_t next_offset = 0;
    bool waiting = false;
};

inline std::vector<AgentInfo> list(World& w) {
    std::vector<AgentInfo> out;
    w.query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        const auto end = std::find(std::begin(identity.name), std::end(identity.name), '\0');
        AgentInfo item{id, w.parent(id), identity.ipad, std::string(std::begin(identity.name), end), {}};
        if (const agents::History* history = w.get<agents::History>(id)) item.history = *history;
        out.push_back(std::move(item));
    });
    return out;
}

inline Page read(World& w, Id agent, Id cursor, Id stop, size_t limit, size_t offset = 0) {
    constexpr size_t kBytes = 64 * 1024;
    constexpr size_t kEntries = 128;
    Page page;
    if (!w.has<agents::Identity>(agent) || !limit) return page;
    const agents::History* history = w.get<agents::History>(agent);
    Id current = cursor ? cursor : history ? history->last : Id{};
    size_t remaining = kBytes;
    limit = std::min(limit, kEntries);
    while (current && current != stop && page.entries.size() < limit && remaining) {
        if (w.parent(current) != agent) break;
        const agents::Entry* entry = w.get<agents::Entry>(current);
        if (!entry) break;
        const PayloadBytes* text = w.payloads().fetch(entry->text, w.step_number());
        if (!text) {
            page.next = current;
            page.next_offset = offset;
            page.waiting = true;
            return page;
        }
        if (offset > text->size()) break;
        const size_t count = std::min(remaining, text->size() - offset);
        ReadEntry value{current, entry->from, entry->call, entry->kind, {}, offset, offset + count == text->size()};
        if (count) value.text.assign(reinterpret_cast<const char*>(text->data() + offset), count);
        page.entries.push_back(std::move(value));
        remaining -= count;
        if (offset + count != text->size()) {
            page.next = current;
            page.next_offset = offset + count;
            return page;
        }
        current = entry->previous;
        offset = 0;
    }
    if (current && current != stop) page.next = current;
    return page;
}

} // namespace dv::agent_view
