#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

#include "davinci/net/key_index.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

// Drops a datagram that arrives after a newer one of the same (traffic, channel, key), in two generations so memory stays bounded.
class DatagramGuard {
public:
    explicit DatagramGuard(std::size_t capacity) : generation_size_(capacity < 2 ? 1 : capacity / 2) {}

    // True when the record is newer than every record seen under its identity; a stale one must be dropped.
    bool accept(TrafficKind traffic, ChannelId channel, RecordKey key, RecordId id) {
        const Identity identity{traffic, channel, key};
        const RecordId seen = std::max(last_in(current_, identity), last_in(previous_, identity));
        if (id <= seen) return false;
        if (current_.size() >= generation_size_ && current_.find(identity) == current_.end()) {
            previous_ = std::move(current_);
            current_.clear();
        }
        current_[identity] = id;
        return true;
    }

    void clear() {
        current_.clear();
        previous_.clear();
    }

    std::size_t size() const { return current_.size() + previous_.size(); }

private:
    struct Identity {
        TrafficKind traffic;
        ChannelId channel;
        RecordKey key;
        bool operator==(const Identity& other) const { return traffic == other.traffic && channel == other.channel && key == other.key; }
    };

    struct IdentityHash {
        std::size_t operator()(const Identity& identity) const {
            return static_cast<std::size_t>(mix_bits(mix_bits(identity.channel ^ (std::uint64_t(identity.traffic) << 62)) ^ identity.key));
        }
    };

    using Table = std::unordered_map<Identity, RecordId, IdentityHash>;

    static RecordId last_in(const Table& table, const Identity& identity) {
        const auto found = table.find(identity);
        return found == table.end() ? 0 : found->second;
    }

    std::size_t generation_size_;
    Table current_;
    Table previous_;
};

} // namespace dv::net
