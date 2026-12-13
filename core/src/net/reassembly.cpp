#include "davinci/net/reassembly.hpp"

#include <algorithm>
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

Reassembler::Reassembler(ReassemblyLimits limits)
    : limits_(validated(limits)), window_(std::max(kMinReports, 2 * limits.channels)), entries_(limits.channels) {
    initialize();
}

void Reassembler::initialize() {
    events_.traffic = TrafficKind::Event;
    held_bytes_ = 0;
    used_ = 0;
}

void Reassembler::clear(ReassemblySink& sink, AbortReason reason) {
    for (Entry& entry : entries_)
        if (entry.open) abort_record(entry, reason, sink);
    if (events_.open) abort_record(events_, reason, sink);
    entries_.assign(limits_.channels, Entry{});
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

Reassembler::Reported* Reassembler::find_report(LinkEpoch epoch, RecordId id) {
    for (Reported& seen : reports_)
        if (seen.id == id && seen.epoch == epoch) return &seen;
    return nullptr;
}

void Reassembler::report(ReassemblySink& sink, TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason, LinkEpoch epoch,
                         std::uint64_t opening) {
    if (Reported* seen = find_report(epoch, id)) {
        if (seen->at >= opening) {
            ++stats_.repeats;
            return;
        }
        seen->at = openings_;
    } else if (reports_.size() < window_) {
        reports_.push_back(Reported{epoch, id, openings_});
    } else {
        reports_[reports_next_] = Reported{epoch, id, openings_};
        reports_next_ = (reports_next_ + 1) % window_;
    }
    ++stats_.aborted;
    sink.aborted(traffic, channel, id, reason);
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

void Reassembler::abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink) {
    const RecordId id = entry.id;
    close_record(entry);
    report(sink, entry.traffic, entry.record_channel, id, reason, epoch_, entry.opening);
}

void Reassembler::begin_instance(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink) {
    if (entry.open) abort_record(entry, AbortReason::Replaced, sink);
    if (entry.instance == 0) ++used_;
    entry.instance = fragment.channel_instance;
    entry.traffic = fragment.traffic;
    entry.has_done = false;
    entry.done = 0;
    entry.high = 0;
}

void Reassembler::open_record(Entry& entry, const RecordFragment& fragment) {
    entry.open = true;
    entry.streamed = false;
    entry.traffic = fragment.traffic;
    entry.record_channel = fragment.channel;
    entry.id = fragment.id;
    entry.opening = ++openings_;
    entry.high = std::max(entry.high, fragment.id);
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
    entry.high = std::max(entry.high, fragment.id);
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
            const std::uint64_t opening = entry.id == fragment.id ? entry.opening : 0;
            report(sink, fragment.traffic, fragment.channel, fragment.id, AbortReason::Orphan, epoch_, opening);
            return;
        }
        if (fragment.id < entry.high) {
            ++stats_.stale;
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

void Reassembler::start_epoch(LinkEpoch epoch, ReassemblySink& sink) {
    if (epoch_ != 0) {
        clear(sink, AbortReason::Epoch);
        ++stats_.epoch_resets;
    }
    epoch_ = epoch;
}

void Reassembler::begin_link(LinkEpoch epoch, ReassemblySink& sink) {
    if (epoch != 0 && epoch != epoch_) start_epoch(epoch, sink);
}

void Reassembler::accept(const RecordFragment& fragment, ReassemblySink& sink) {
    if (fragment.epoch == 0 || fragment.epoch < epoch_) {
        ++stats_.stale_epoch;
        report(sink, fragment.traffic, fragment.channel, fragment.id, AbortReason::StaleEpoch, fragment.epoch, 0);
        return;
    }
    if (fragment.epoch != epoch_) start_epoch(fragment.epoch, sink);
    Entry* entry = &events_;
    if (fragment.traffic != TrafficKind::Event) {
        if (fragment.channel_slot >= entries_.size()) {
            ++stats_.refused;
            if (!fragment.voided) report(sink, fragment.traffic, fragment.channel, fragment.id, AbortReason::NoRoom, epoch_, 0);
            return;
        }
        entry = &entries_[fragment.channel_slot];
        if (fragment.channel_instance < entry->instance) {
            ++stats_.stale;
            if (!fragment.voided) report(sink, fragment.traffic, fragment.channel, fragment.id, AbortReason::StaleInstance, epoch_, 0);
            return;
        }
        if (fragment.channel_instance > entry->instance) begin_instance(*entry, fragment, sink);
    }
    if (fragment.voided) void_record(*entry, fragment, sink);
    else process(*entry, fragment, sink);
}

} // namespace dv::net
