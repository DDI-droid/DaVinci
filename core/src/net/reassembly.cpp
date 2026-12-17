#include "davinci/net/reassembly.hpp"

#include <memory>
#include <utility>

namespace dv::net {

namespace {

const ReassemblyLimits& validated(const ReassemblyLimits& limits) {
    const ReassemblyProblem problem = check_reassembly_limits(limits);
    DV_CHECK(problem == ReassemblyProblem::None, "invalid reassembly limits: %s", reassembly_problem_name(problem));
    return limits;
}

} // namespace

ReassemblyProblem check_reassembly_limits(const ReassemblyLimits& limits) {
    if (limits.channels == 0 || limits.channels > kMaxChannelSlots) return ReassemblyProblem::Channels;
    if (limits.bytes_per_channel > limits.bytes_total) return ReassemblyProblem::Bytes;
    return ReassemblyProblem::None;
}

const char* reassembly_problem_name(ReassemblyProblem problem) {
    switch (problem) {
    case ReassemblyProblem::None: return "none";
    case ReassemblyProblem::Channels: return "channels";
    case ReassemblyProblem::Bytes: return "bytes_per_channel above bytes_total";
    }
    return "unknown";
}

Reassembler::Reassembler(ReassemblyLimits limits) : limits_(validated(limits)), entries_(limits.channels) {
    events_.traffic = TrafficKind::Event;
}

void Reassembler::clear(ReassemblySink& sink, AbortReason reason) {
    for (Entry& entry : entries_)
        if (entry.open) abort_record(entry, reason, sink);
    if (events_.open) abort_record(events_, reason, sink);
}

void Reassembler::reset(ReassemblySink& sink) {
    clear(sink, AbortReason::Closed);
    epoch_ = 0;
}

void Reassembler::begin_link(LinkEpoch epoch, ReassemblySink& sink) {
    if (epoch == 0 || epoch == epoch_) return;
    if (epoch_ != 0) {
        clear(sink, AbortReason::Epoch);
        ++stats_.epoch_resets;
    }
    epoch_ = epoch;
}

std::size_t Reassembler::piece_capacity() const {
    std::size_t capacity = events_.pieces.capacity();
    for (const Entry& entry : entries_) capacity += entry.pieces.capacity();
    return capacity;
}

void Reassembler::release_pieces(Entry& entry) {
    held_bytes_ -= entry.piece_bytes;
    entry.piece_bytes = 0;
    std::vector<BufferHandle>().swap(entry.pieces);
}

void Reassembler::close_record(Entry& entry) {
    release_pieces(entry);
    entry.open = false;
    --open_;
}

void Reassembler::abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink) {
    close_record(entry);
    ++stats_.aborted;
    sink.aborted(entry.traffic, entry.channel, entry.id, reason);
}

void Reassembler::open_record(Entry& entry, const RecordFragment& fragment) {
    entry.open = true;
    ++open_;
    entry.streamed = fragment.record_size != 0 && fragment.record_size + kPieceOverhead > limits_.bytes_per_channel; // Too large ever to be held, so none of it is held and then let go at once.
    if (entry.streamed) ++stats_.streamed;
    entry.traffic = fragment.traffic;
    entry.channel = fragment.channel;
    entry.id = fragment.id;
    entry.offset = 0;
    entry.size = fragment.record_size;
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
        close_record(entry);
    } else if (fragment.last) {
        abort_record(entry, AbortReason::Gap, sink);
    }
}

void Reassembler::accept_standalone(const RecordFragment& fragment, ReassemblySink& sink) {
    const std::uint64_t bytes = fragment.payload ? fragment.payload->size() : 0;
    if (fragment.reset || !fragment.last || fragment.record_offset != 0 || fragment.record_size != bytes) {
        ++stats_.rejected;
        return;
    }
    sink.chunk(fragment);
    const BufferHandle piece = fragment.payload;
    sink.completed(fragment, std::span<const BufferHandle>(&piece, piece ? 1 : 0), false);
    ++stats_.completed;
}

void Reassembler::accept(const RecordFragment& fragment, ReassemblySink& sink) {
    if (fragment.standalone) return accept_standalone(fragment, sink);
    Entry* entry = &events_;
    if (fragment.traffic != TrafficKind::Event) {
        if (fragment.channel_slot >= entries_.size()) {
            ++stats_.refused;
            return;
        }
        entry = &entries_[fragment.channel_slot];
    }
    if (fragment.reset) {
        ++stats_.resets;
        if (entry->open && entry->id <= fragment.id) abort_record(*entry, AbortReason::Reset, sink);
        return;
    }
    if (fragment.record_offset == 0) {
        if (entry->open) abort_record(*entry, AbortReason::Replaced, sink);
        open_record(*entry, fragment);
        append(*entry, fragment, sink);
        return;
    }
    if (!entry->open || entry->id != fragment.id || fragment.record_offset != entry->offset) {
        ++stats_.rejected;
        if (entry->open && entry->id == fragment.id) abort_record(*entry, AbortReason::Gap, sink);
        return;
    }
    append(*entry, fragment, sink);
}

} // namespace dv::net
