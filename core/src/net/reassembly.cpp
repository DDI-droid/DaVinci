#include "davinci/net/reassembly.hpp"

#include <memory>
#include <utility>

namespace dv::net {

namespace {

const ReassemblyLimits& validated(const ReassemblyLimits& limits) {
    DV_CHECK(check_reassembly_limits(limits) == ReassemblyProblem::None, "invalid reassembly limits");
    return limits;
}

} // namespace

ReassemblyProblem check_reassembly_limits(const ReassemblyLimits& limits) {
    constexpr std::size_t kMaxChannels = std::size_t(1) << 24;
    if (limits.channels == 0 || limits.channels > kMaxChannels) return ReassemblyProblem::Channels;
    if (limits.bytes_per_channel > limits.bytes_total) return ReassemblyProblem::Bytes;
    return ReassemblyProblem::None;
}

Reassembler::Reassembler(ReassemblyLimits limits)
    : limits_(validated(limits)), hasher_(limits.hash_seed), entries_(limits.channels), index_(limits.channels) {
    initialize();
}

void Reassembler::initialize() {
    for (std::size_t i = 0; i < entries_.size(); ++i) entries_[i].next = i + 1 < entries_.size() ? i + 1 : kNone;
    free_head_ = entries_.empty() ? kNone : 0;
    head_.fill(kNone);
    tail_.fill(kNone);
    events_.traffic = TrafficKind::Event;
    held_bytes_ = 0;
}

void Reassembler::clear(ReassemblySink& sink, AbortReason reason) {
    for (Entry& entry : entries_)
        if (entry.open) abort_record(entry, reason, sink);
    if (events_.open) abort_record(events_, reason, sink);
    entries_.assign(limits_.channels, Entry{});
    index_ = KeyIndex(limits_.channels);
    events_ = Entry{};
    initialize();
}

void Reassembler::reset(ReassemblySink& sink) {
    clear(sink, AbortReason::Reset);
    epoch_ = 0;
}

std::size_t Reassembler::piece_capacity() const {
    std::size_t capacity = events_.pieces.capacity();
    for (const Entry& entry : entries_) capacity += entry.pieces.capacity();
    return capacity;
}

void Reassembler::list_append(List which, std::size_t index) {
    Entry& entry = entries_[index];
    const std::size_t slot = static_cast<std::size_t>(which);
    entry.previous = tail_[slot];
    entry.next = kNone;
    if (tail_[slot] == kNone) head_[slot] = index;
    else entries_[tail_[slot]].next = index;
    tail_[slot] = index;
    entry.list = which;
}

void Reassembler::list_remove(std::size_t index) {
    Entry& entry = entries_[index];
    const std::size_t slot = static_cast<std::size_t>(entry.list);
    if (entry.previous == kNone) head_[slot] = entry.next;
    else entries_[entry.previous].next = entry.next;
    if (entry.next == kNone) tail_[slot] = entry.previous;
    else entries_[entry.next].previous = entry.previous;
    entry.previous = kNone;
    entry.next = kNone;
    entry.list = List::None;
}

std::size_t Reassembler::find_entry(TrafficKind traffic, ChannelId channel) {
    const std::uint64_t hash = hasher_(static_cast<std::uint8_t>(traffic), channel, 0);
    std::uint64_t probes = 0;
    return index_.find(
        hash, [&](std::size_t i) { return entries_[i].traffic == traffic && entries_[i].channel == channel; }, probes);
}

std::size_t Reassembler::acquire(TrafficKind traffic, ChannelId channel, ReassemblySink& sink) {
    const std::size_t found = find_entry(traffic, channel);
    if (found != kNone) {
        if (entries_[found].list != List::None) list_remove(found);
        return found;
    }
    std::size_t index = free_head_;
    if (index != kNone) {
        free_head_ = entries_[index].next;
    } else {
        const bool idle = head_[static_cast<std::size_t>(List::Idle)] != kNone;
        index = head_[static_cast<std::size_t>(idle ? List::Idle : List::Open)];
        list_remove(index);
        if (idle) {
            ++stats_.recycled;
        } else {
            ++stats_.evicted;
            abort_record(entries_[index], AbortReason::Evicted, sink);
        }
        index_.erase(entries_[index].hash, index);
    }
    const std::uint64_t hash = hasher_(static_cast<std::uint8_t>(traffic), channel, 0);
    Entry& entry = entries_[index];
    entry.traffic = traffic;
    entry.channel = channel;
    entry.record_channel = channel;
    entry.hash = hash;
    entry.list = List::None;
    entry.open = false;
    entry.has_done = false;
    entry.has_aborted = false;
    entry.streamed = false;
    entry.done = 0;
    entry.aborted_id = 0;
    entry.id = 0;
    entry.attempt = 0;
    entry.offset = 0;
    entry.size = 0;
    entry.piece_bytes = 0;
    std::vector<BufferHandle>().swap(entry.pieces);
    entry.previous = kNone;
    entry.next = kNone;
    std::uint64_t probes = 0;
    index_.insert(hash, index, probes);
    return index;
}

void Reassembler::release_pieces(Entry& entry) {
    held_bytes_ -= entry.piece_bytes;
    entry.piece_bytes = 0;
    std::vector<BufferHandle>().swap(entry.pieces);
}

void Reassembler::close_record(Entry& entry) {
    release_pieces(entry);
    entry.open = false;
}

void Reassembler::note_abort(Entry& entry, ChannelId channel, RecordId id, AbortReason reason, ReassemblySink& sink) {
    entry.has_aborted = true;
    entry.aborted_id = id;
    ++stats_.aborted;
    sink.aborted(entry.traffic, channel, id, reason);
}

void Reassembler::abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink) {
    const RecordId id = entry.id;
    close_record(entry);
    note_abort(entry, entry.record_channel, id, reason, sink);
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

void Reassembler::void_record(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink) {
    ++stats_.voids;
    if (entry.open && entry.id <= fragment.id) abort_record(entry, AbortReason::Voided, sink);
    if (!entry.has_done || entry.done < fragment.id) {
        entry.has_done = true;
        entry.done = fragment.id;
    }
    entry.has_aborted = true;
    entry.aborted_id = fragment.id;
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
            if (!entry.has_aborted || entry.aborted_id != fragment.id)
                note_abort(entry, fragment.channel, fragment.id, AbortReason::Orphan, sink);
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
    if (fragment.epoch != epoch_) {
        if (fragment.epoch < epoch_) {
            ++stats_.stale_epoch;
            return;
        }
        if (epoch_ != 0) {
            clear(sink, AbortReason::Epoch);
            ++stats_.epoch_resets;
        }
        epoch_ = fragment.epoch;
    }
    std::size_t index = kNone;
    Entry* entry = &events_;
    if (fragment.traffic != TrafficKind::Event) {
        index = fragment.voided ? find_entry(fragment.traffic, fragment.channel) : acquire(fragment.traffic, fragment.channel, sink);
        if (index == kNone) {
            ++stats_.voids;
            return;
        }
        entry = &entries_[index];
        if (entry->list != List::None) list_remove(index);
    }
    if (fragment.voided) void_record(*entry, fragment, sink);
    else process(*entry, fragment, sink);
    if (index != kNone) list_append(entry->open ? List::Open : List::Idle, index);
}

} // namespace dv::net
