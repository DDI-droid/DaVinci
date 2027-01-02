#include "agent/history.hpp"

#include <algorithm>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

bool HistoryCache::update(World& w, Id agent, const History& history) {
    if (!loading && last == history.last && count == history.count) return true;
    if (history.count < count) *this = {};
    if (!loading) {
        target = next = history.last;
        target_count = history.count;
        loading = true;
    }
    while (count + pending.size() < target_count) {
        const Entry* entry = w.get<Entry>(next);
        if (!entry) return false;
        pending.push_back({*entry});
        next = entry->previous;
    }
    if (next != last) { *this = {}; return false; }
    bool missing = false;
    Payloads::For needed(w.payloads(), agent);
    for (Pending& p : pending) if (!p.ready) {
        const PayloadBytes* bytes = w.payloads().fetch(p.entry.text, w.step_number());
        if (!bytes) { missing = true; continue; }
        if (!bytes->empty()) p.text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        if (p.entry.provider_state) {
            const PayloadBytes* state = w.payloads().fetch(p.entry.provider_state, w.step_number());
            if (!state) { missing = true; continue; }
            Reader in(*state);
            const auto [provider, provider_size] = in.bytes();
            const auto [data, data_size] = in.bytes();
            if (in.failed() || !in.done()) return false;
            if (provider_size) p.state.provider.assign(reinterpret_cast<const char*>(provider), provider_size);
            if (data_size) p.state.data.assign(reinterpret_cast<const char*>(data), data_size);
        }
        if (p.entry.pictures) {
            const PayloadBytes* pictures = w.payloads().fetch(p.entry.pictures, w.step_number());
            if (!pictures) { missing = true; continue; }
            Reader in(*pictures);
            const uint64_t count = in.var();
            if (in.failed() || count > 1000) return false;
            p.pictures.clear();
            for (uint64_t i = 0; i < count; ++i) {
                ModelPicture picture;
                const auto [type, type_size] = in.bytes();
                const auto [data, data_size] = in.bytes();
                if (in.failed()) return false;
                if (type_size) picture.media_type.assign(reinterpret_cast<const char*>(type), type_size);
                if (data_size) picture.bytes.assign(data, data + data_size);
                p.pictures.push_back(std::move(picture));
            }
            if (!in.done()) return false;
        }
        p.ready = true;
    }
    if (missing) return false;
    auto batch = std::make_shared<HistoryChunk>();
    auto speech = std::make_shared<HistoryChunk>();
    batch->previous = tail;
    speech->previous = spoken_tail;
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
        const Entry& entry = it->entry;
        Line line{entry.previous, entry.from, entry.call, entry.kind, std::move(it->text)};
        line.state = std::move(it->state);
        line.pictures = std::move(it->pictures);
        line.work = entry.work;
        line.made_ms = entry.made_ms;
        ++count;
        max_call = std::max(max_call, entry.call);
        if (entry.kind == uint8_t(Kind::Said)) last_said = count;
        if (entry.kind == uint8_t(Kind::Said) || entry.kind == uint8_t(Kind::Heard)) speech->entries.push_back(line);
        batch->entries.push_back(std::move(line));
    }
    if (!batch->entries.empty()) tail = std::move(batch);
    if (!speech->entries.empty()) spoken_tail = std::move(speech);
    last = target;
    pending.clear();
    loading = false;
    return last == history.last && count == history.count;
}

bool text_of(World& w, Id owner, Hash128 hash, std::string& out) {
    out.clear();
    if (!hash) return true;
    Payloads::For needed(w.payloads(), owner);
    const PayloadBytes* const bytes = w.payloads().fetch(hash, w.step_number());
    if (!bytes) return false;
    if (!bytes->empty()) out.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    return true;
}

bool Histories::update(World& w) {
    std::map<Id, Identity> agents;
    w.query<const Identity>().each([&](Id id, const Identity& identity) { agents.emplace(id, identity); });
    std::erase_if(all_, [&](const auto& one) { return !agents.contains(one.first); });
    bool whole = true;
    for (const auto& [id, identity] : agents) {
        One& one = all_[id];
        one.identity = identity;
        HistoryCache& cache = caches_[id];
        const History* const history = w.get<History>(id);
        if (!cache.update(w, id, history ? *history : History{})) whole = false;
        std::shared_ptr<const HistoryChunk>& read = read_[id];
        std::vector<const HistoryChunk*> more;
        const HistoryChunk* chunk = cache.tail.get();
        for (; chunk && chunk != read.get(); chunk = chunk->previous.get()) more.push_back(chunk);
        if (chunk != read.get()) one.lines.clear();
        for (auto at = more.rbegin(); at != more.rend(); ++at)
            for (const Line& line : (*at)->entries) one.lines.push_back(&line);
        read = cache.tail;
    }
    std::erase_if(caches_, [&](const auto& one) { return !agents.contains(one.first); });
    std::erase_if(read_, [&](const auto& one) { return !agents.contains(one.first); });
    return whole;
}

const Histories::One* Histories::of(Id agent) const {
    const auto at = all_.find(agent);
    return at == all_.end() ? nullptr : &at->second;
}

} // namespace dv::agents
