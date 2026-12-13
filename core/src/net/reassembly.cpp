#include "davinci/net/reassembly.hpp"

#include <memory>
#include <utility>

namespace dv::net {

Reassembler::Reassembler(ReassemblyLimits limits)
    : limits_(limits), hasher_(limits.hash_seed), entries_(limits.channels), index_(limits.channels) {
    initialize();
}

void Reassembler::initialize() {
    for (std::size_t i = 0; i < entries_.size(); ++i) entries_[i].next = i + 1 < entries_.size() ? i + 1 : kNone;
    free_head_ = entries_.empty() ? kNone : 0;
    idle_head_ = kNone;
    idle_tail_ = kNone;
    held_bytes_ = 0;
}

void Reassembler::reset() {
    entries_.assign(limits_.channels, Entry{});
    index_ = KeyIndex(limits_.channels);
    initialize();
}

void Reassembler::idle_append(std::size_t index) {
    Entry& entry = entries_[index];
    entry.previous = idle_tail_;
    entry.next = kNone;
    if (idle_tail_ == kNone) idle_head_ = index;
    else entries_[idle_tail_].next = index;
    idle_tail_ = index;
    entry.listed = true;
}

void Reassembler::idle_remove(std::size_t index) {
    Entry& entry = entries_[index];
    if (entry.previous == kNone) idle_head_ = entry.next;
    else entries_[entry.previous].next = entry.next;
    if (entry.next == kNone) idle_tail_ = entry.previous;
    else entries_[entry.next].previous = entry.previous;
    entry.previous = kNone;
    entry.next = kNone;
    entry.listed = false;
}

std::size_t Reassembler::acquire(TrafficKind traffic, ChannelId channel) {
    const std::uint64_t hash = hasher_(static_cast<std::uint8_t>(traffic), channel, 0);
    std::uint64_t probes = 0;
    const std::size_t found = index_.find(
        hash, [&](std::size_t i) { return entries_[i].traffic == traffic && entries_[i].channel == channel; }, probes);
    if (found != kNone) {
        if (entries_[found].listed) idle_remove(found);
        return found;
    }
    std::size_t index = free_head_;
    if (index != kNone) {
        free_head_ = entries_[index].next;
    } else {
        index = idle_head_;
        if (index == kNone) return kNone;
        idle_remove(index);
        index_.erase(entries_[index].hash, index);
        ++stats_.recycled;
    }
    Entry& entry = entries_[index];
    entry.traffic = traffic;
    entry.channel = channel;
    entry.hash = hash;
    entry.open = false;
    entry.listed = false;
    entry.has_done = false;
    entry.streamed = false;
    entry.done = 0;
    entry.id = 0;
    entry.attempt = 0;
    entry.offset = 0;
    entry.size = 0;
    entry.piece_bytes = 0;
    entry.pieces.clear();
    entry.previous = kNone;
    entry.next = kNone;
    index_.insert(hash, index);
    return index;
}

void Reassembler::release_pieces(Entry& entry) {
    held_bytes_ -= entry.piece_bytes;
    entry.piece_bytes = 0;
    entry.pieces.clear();
}

void Reassembler::close_record(Entry& entry) {
    release_pieces(entry);
    entry.open = false;
}

void Reassembler::abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink) {
    const RecordId id = entry.id;
    close_record(entry);
    ++stats_.aborted;
    sink.aborted(entry.traffic, entry.record_channel, id, reason);
}

void Reassembler::open_record(Entry& entry, const RecordFragment& fragment) {
    entry.open = true;
    entry.streamed = false;
    entry.record_channel = fragment.channel;
    entry.id = fragment.id;
    entry.attempt = fragment.attempt;
    entry.offset = 0;
    entry.size = fragment.record_size;
    release_pieces(entry);
}

void Reassembler::store(Entry& entry, const RecordFragment& fragment, std::uint64_t bytes) {
    if (entry.streamed) return;
    const std::uint64_t cost = bytes + kPieceOverhead;
    if (entry.piece_bytes + cost <= limits_.bytes_per_channel && held_bytes_ + cost <= limits_.bytes_total) {
        entry.pieces.push_back(fragment.payload);
        entry.piece_bytes += cost;
        held_bytes_ += cost;
        return;
    }
    release_pieces(entry);
    entry.streamed = true;
    ++stats_.streamed;
}

void Reassembler::append(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink) {
    const std::uint64_t bytes = fragment.payload ? fragment.payload->size() : 0;
    if (fragment.record_size != entry.size || bytes > entry.size - entry.offset) {
        abort_record(entry, AbortReason::Overrun, sink);
        return;
    }
    if (bytes) store(entry, fragment, bytes);
    sink.chunk(fragment);
    entry.offset += bytes;
    if (entry.offset == entry.size) {
        sink.completed(fragment, std::span<const BufferHandle>(entry.pieces), entry.streamed);
        ++stats_.completed;
        entry.has_done = true;
        entry.done = entry.id;
        close_record(entry);
    } else if (fragment.last) {
        abort_record(entry, AbortReason::Gap, sink);
    }
}

void Reassembler::process(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink) {
    if (entry.has_done && fragment.id <= entry.done) {
        ++stats_.duplicates;
        return;
    }
    if (entry.open && fragment.id < entry.id) {
        ++stats_.stale;
        return;
    }
    if (entry.open && fragment.id > entry.id) abort_record(entry, AbortReason::Replaced, sink);
    if (!entry.open) {
        if (fragment.record_offset != 0) {
            ++stats_.orphans;
            return;
        }
        open_record(entry, fragment);
        append(entry, fragment, sink);
        return;
    }
    if (fragment.attempt < entry.attempt) {
        ++stats_.stale;
        return;
    }
    entry.attempt = fragment.attempt;
    if (fragment.record_offset > entry.offset) {
        abort_record(entry, AbortReason::Gap, sink);
        return;
    }
    const std::uint64_t skip = entry.offset - fragment.record_offset;
    const std::uint64_t bytes = fragment.payload ? fragment.payload->size() : 0;
    if (skip > 0 && skip >= bytes) {
        ++stats_.duplicates;
        return;
    }
    if (skip == 0) {
        append(entry, fragment, sink);
        return;
    }
    RecordFragment trimmed = fragment;
    trimmed.payload = std::make_shared<const Buffer>(fragment.payload->owner(), fragment.payload->bytes().subspan(static_cast<std::size_t>(skip)));
    trimmed.record_offset = entry.offset;
    trimmed.first = false;
    append(entry, trimmed, sink);
}

void Reassembler::accept(const RecordFragment& fragment, ReassemblySink& sink) {
    const std::size_t index = acquire(fragment.traffic, fragment.traffic == TrafficKind::Event ? 0 : fragment.channel);
    if (index == kNone) {
        ++stats_.refused;
        if (fragment.record_offset == 0) sink.aborted(fragment.traffic, fragment.channel, fragment.id, AbortReason::NoRoom);
        return;
    }
    Entry& entry = entries_[index];
    process(entry, fragment, sink);
    if (!entry.open) idle_append(index);
}

} // namespace dv::net
