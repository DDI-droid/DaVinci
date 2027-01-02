#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "agent/agents.hpp"

// An agent's history as its own copy of the board has it, read on from where it was read before.
namespace dv::agents {

struct HistoryCache {
    struct Pending { Entry entry; std::string text; ProviderState state; std::vector<ModelPicture> pictures; bool ready = false; };
    Id last, target, next;
    uint64_t count = 0, target_count = 0, last_said = 0, max_call = 0;
    bool loading = false;
    std::shared_ptr<const HistoryChunk> tail, spoken_tail;
    std::vector<Pending> pending;

    // False while something of it isn't here yet.
    bool update(World& w, Id agent, const History& history);
};

// A payload of an entity as text, empty for none; false while it isn't here yet.
bool text_of(World& w, Id owner, Hash128 hash, std::string& out);

// The histories of all the board's agents, for an agent that follows the others.
class Histories {
public:
    struct One {
        Identity identity;
        // Oldest first; good until the next update.
        std::vector<const Line*> lines;
    };
    bool update(World& w);
    const std::map<Id, One>& all() const { return all_; }
    const One* of(Id agent) const;

private:
    std::map<Id, One> all_;
    std::map<Id, HistoryCache> caches_;
    std::map<Id, std::shared_ptr<const HistoryChunk>> read_;
};

} // namespace dv::agents
