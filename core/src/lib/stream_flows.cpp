#include "stream_flows.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <random>
#include <span>

#include "davinci/bytes.hpp"

namespace dv::streams {

namespace {

// How far a taker may fall behind before it loses what waits for it.
constexpr size_t kMostRecords = 32;
constexpr size_t kMostBytes = size_t(4) << 20;
// One that has taken nothing for this long, though something waits for it, takes nothing any more.
constexpr auto kStopped = std::chrono::seconds(1);
// How many of a stream's records may wait in the network itself, so that it never runs out between two looks at the stream.
constexpr size_t kMostUnsent = 4;
// How many small records wait for the step that finds their link.
constexpr size_t kMostEarly = 64;
// A step's changes have four times this share of a link.
constexpr net::ChannelWeight kShare = 1;

enum : uint8_t { kBegins = 1, kNeeded = 2, kNewestOnly = 4, kAsks = 8 };

// What goes before a record's own bytes. One that asks for a beginning is only this, with the newest number its sender saw.
struct Head {
    uint8_t flags = 0;
    uint32_t run = 0;
    uint64_t number = 0;
    uint64_t time = 0;
};
constexpr size_t kHeadBytes = 21;

std::vector<std::byte> written(const Head& head) {
    Writer out;
    out.u8(head.flags);
    out.u32(head.run);
    out.u64(head.number);
    out.u64(head.time);
    return std::move(out.buf());
}

std::optional<Head> head_of(std::span<const std::byte> bytes) {
    Reader in(bytes.data(), bytes.size());
    Head head;
    head.flags = in.u8();
    head.run = in.u32();
    head.number = in.u64();
    head.time = in.u64();
    return in.failed() ? std::nullopt : std::optional(head);
}

// A record that does not begin needs the one that did.
bool others_need(const Record& record) { return record.needed || record.begins; }

uint32_t new_run() {
    std::random_device device;
    return std::max<uint32_t>(device(), 1);
}

} // namespace

// The record's own bytes stay in the producer's buffer; only the first packet's worth is copied, to go behind the head.
class Sent final : public net::RecordSource {
public:
    Sent(const Head& head, net::BufferHandle body, size_t most_retained, std::shared_ptr<Held> held, std::shared_ptr<std::atomic<uint64_t>> copied)
        : head_(written(head)), body_(std::move(body)), most_retained_(most_retained), held_(std::move(held)), copied_(std::move(copied)) {
        ++held_->records;
        ++held_->unsent;
        held_->bytes += retained_bytes(0);
    }
    ~Sent() override {
        --held_->records;
        if (!begun_) --held_->unsent;
        held_->bytes -= retained_bytes(0);
    }

    uint64_t size() const noexcept override { return kHeadBytes + body(); }
    // What a channel may hold bounds how many records wait there, not how large one may be.
    uint64_t retained_bytes(size_t) const noexcept override { return std::min<uint64_t>(size(), most_retained_); }
    // Whether the network has taken the first of it.
    bool begun() const { return begun_; }

    net::BufferHandle read_chunk(uint64_t offset, size_t max_bytes) const override {
        if (!begun_.exchange(true)) --held_->unsent;
        const size_t amount = size_t(std::min<uint64_t>(size() - offset, max_bytes));
        if (offset >= kHeadBytes) return std::make_shared<const net::Buffer>(body_, body_->bytes().subspan(size_t(offset) - kHeadBytes, amount));
        auto bytes = std::make_shared<std::vector<std::byte>>(amount);
        const size_t head = std::min(amount, kHeadBytes - size_t(offset));
        std::memcpy(bytes->data(), head_.data() + offset, head);
        if (amount > head) std::memcpy(bytes->data() + head, body_->bytes().data(), amount - head);
        *copied_ += amount - head;
        const std::span<const std::byte> view(bytes->data(), bytes->size());
        return std::make_shared<const net::Buffer>(std::move(bytes), view);
    }

private:
    size_t body() const { return body_ ? body_->size() : 0; }

    std::vector<std::byte> head_;
    net::BufferHandle body_;
    size_t most_retained_;
    std::shared_ptr<Held> held_;
    std::shared_ptr<std::atomic<uint64_t>> copied_;
    mutable std::atomic<bool> begun_{false};
};

bool Waiting::room() const { return records_.size() < kMostRecords && bytes_ < kMostBytes; }

void Waiting::drop_front() {
    bytes_ -= records_.front().bytes->size();
    records_.pop_front();
    ++dropped_;
}

void Waiting::drop_back() {
    bytes_ -= records_.back().bytes->size();
    records_.pop_back();
    ++dropped_;
}

void Waiting::add(const Record& record, bool newest_only) {
    if (newest_only) {
        while (!empty() && (record.begins || !others_need(records_.back()))) drop_back();
    }
    if (!room()) start_over();
    if (needs_beginning_ && !record.begins) {
        ++dropped_;
        return;
    }
    needs_beginning_ = false;
    if (empty()) took_at_ = std::chrono::steady_clock::now();
    records_.push_back(record);
    bytes_ += record.bytes->size();
}

bool Waiting::goes_on() const { return !needs_beginning_ && (empty() || std::chrono::steady_clock::now() - took_at_ < kStopped); }

Record Waiting::take() {
    Record record = std::move(records_.front());
    records_.pop_front();
    bytes_ -= record.bytes->size();
    took_at_ = std::chrono::steady_clock::now();
    return record;
}

void Waiting::skip() {
    const auto last = std::find_if(records_.rbegin(), records_.rend(), [](const Record& r) { return r.begins; });
    if (last == records_.rend()) return;
    for (auto before = std::distance(last, records_.rend()) - 1; before > 0; --before) drop_front();
}

bool Waiting::has_beginning() const { return std::ranges::any_of(records_, &Record::begins); }

void Waiting::start_over() {
    while (!empty()) drop_front();
    needs_beginning_ = true;
}

Flows::Flows(net::Links& links) : links_(&links), packet_bytes_(links.limits().max_send_unit_bytes) {}

void Flows::wake() {
    pending_ = true;
    if (links_) links_->wake();
}

template <class F> void Flows::each_inbox(Id stream, F&& f) {
    for (const std::weak_ptr<Inbox>& known : inboxes_)
        if (const std::shared_ptr<Inbox> inbox = known.lock(); inbox && inbox->stream == stream) f(*inbox);
}

// The machines and the consumers here that take the stream's records, those of its relays too.
template <class F> void Flows::each_taker(Id stream, F&& f) {
    const auto found = flows_.find(stream);
    if (found == flows_.end()) return;
    for (Path& path : found->second.paths) f(path);
    each_inbox(stream, f);
    for (Id relay : found->second.relays) each_taker(relay, f);
}

bool Flows::has(net::LinkId link) const { return std::ranges::find(open_, link) != open_.end(); }

// A stream keeps its records and numbers as long as it is wired here; an end keeps what waits for it, also while its machine is away, unless its link is another one.
void Flows::wire(const Wiring& wiring) {
    const std::lock_guard lock(mutex_);
    std::erase_if(flows_, [&](const auto& flow) {
        return flow.second.made_here && std::ranges::find(wiring.sources, flow.first, &Wiring::Source::stream) == wiring.sources.end();
    });
    for (auto& [id, flow] : flows_) flow.relays.clear();
    for (const Wiring::Source& source : wiring.sources) {
        Flow& flow = flows_[source.stream];
        if (!flow.made_here) {
            flow = {};
            flow.made_here = true;
            flow.run = new_run();
        }
        flow.newest_only = source.newest_only;
        std::vector<Path> paths;
        for (const Wiring::End& end : source.ends) {
            const auto old = std::ranges::find(flow.paths, end.id, &Path::end);
            Path path;
            if (old != flow.paths.end() && (!old->link || !end.link || old->link == end.link)) path = std::move(*old);
            path.end = end.id;
            path.away = !end.link;
            if (end.link) path.link = end.link;
            paths.push_back(std::move(path));
        }
        flow.paths = std::move(paths);
    }
    for (const Wiring::Source& source : wiring.sources)
        if (source.passes_on) flows_[source.passes_on].relays.push_back(source.stream);

    sinks_.clear();
    std::unordered_map<Id, net::LinkId, IdHash> from;
    for (const Wiring::Sink& sink : wiring.sinks) {
        sinks_[sink.sink] = sink.stream;
        flows_[sink.stream];
        if (sink.from) from[sink.stream] = sink.from;
    }
    for (auto& [id, flow] : flows_) {
        const auto found = from.find(id);
        const net::LinkId link = found == from.end() || flow.made_here ? 0 : found->second;
        if (link != flow.from) flow.asked = false;
        flow.from = link;
    }
    std::erase_if(inboxes_, [](const auto& inbox) { return inbox.expired(); });
    for (const std::weak_ptr<Inbox>& known : inboxes_) {
        const std::shared_ptr<Inbox> inbox = known.lock();
        if (!inbox) continue;
        const auto found = sinks_.find(inbox->sink);
        const Id stream = found == sinks_.end() ? Id{} : found->second;
        if (stream != inbox->stream) inbox->waiting.start_over();
        inbox->stream = stream;
    }
    open_ = wiring.links;
    for (const Early& early : std::exchange(early_, {})) {
        if (has(early.link)) whole(early.link, early.stream, early.bytes);
        else early_.push_back(early);
    }
    wake();
}

void Flows::close() {
    const std::lock_guard lock(mutex_);
    links_ = nullptr;
}

std::vector<std::pair<Id, StreamState>> Flows::states(double seconds) {
    const std::lock_guard lock(mutex_);
    std::vector<std::pair<Id, StreamState>> states;
    std::map<Id, Tally> reported;
    const auto report = [&](Id id, Tally now, uint64_t dropped) {
        const auto was = reported_.find(id);
        const Tally before = was == reported_.end() ? Tally{} : was->second;
        const auto a_second = [&](uint64_t from, uint64_t to) { return float(double(to - std::min(from, to)) / seconds); };
        states.emplace_back(id, StreamState{a_second(before.records, now.records), a_second(before.bytes, now.bytes), now.dropped + dropped, now.newest});
        reported[id] = now;
    };
    for (const auto& [id, flow] : flows_)
        for (const Path& path : flow.paths) report(path.end, path.tally, path.waiting.dropped());
    for (const auto& shows : sinks_) {
        uint64_t dropped = 0;
        each_inbox(shows.second, [&](const Inbox& inbox) { dropped += inbox.sink == shows.first ? inbox.waiting.dropped() : 0; });
        report(shows.first, flows_[shows.second].tally, dropped);
    }
    reported_.swap(reported);
    // A stream that no sink here names any more is forgotten once nothing comes of it.
    for (auto known = flows_.begin(); known != flows_.end();) {
        const bool lively = std::exchange(known->second.lively, false);
        const bool named = std::ranges::any_of(sinks_, [&](const auto& shows) { return shows.second == known->first; });
        known = known->second.made_here || named || lively ? std::next(known) : flows_.erase(known);
    }
    return states;
}

// An Ordered stream goes at the pace of its fastest taker: while any is full it waits until another has taken all it had. Those that don't go on decide only when no other does, and one that is away never makes another lose any.
bool Flows::room(Id stream) {
    const auto found = flows_.find(stream);
    if (found == flows_.end() || found->second.newest_only) return true;
    bool full = false, goes_on = false, took_all = false, waits = false;
    each_taker(stream, [&](const auto& taker) {
        full |= !taker.room();
        goes_on |= taker.goes_on();
        took_all |= taker.goes_on() && taker.waiting.empty();
        waits |= taker.open() && taker.room();
    });
    return !full || took_all || (waits && !goes_on);
}

bool Flows::wants_beginning(Id stream) {
    bool wants = false;
    each_taker(stream, [&](const auto& taker) { wants |= taker.wants_beginning(); });
    return wants;
}

// Gives the record to everything on this machine that takes the stream's records; they all share its buffer.
void Flows::pass(Id id, Flow& flow, const Record& record) {
    ++flow.tally.records;
    flow.tally.bytes += record.bytes->size();
    flow.tally.newest = record.number;
    for (Path& path : flow.paths) {
        if (record.begins) {
            path.beginning = record.number;
            path.asked = false;
        }
        path.waiting.add(record, flow.newest_only);
    }
    each_inbox(id, [&](Inbox& inbox) {
        const bool kept_up = inbox.waiting.room();
        inbox.waiting.add(record, flow.newest_only);
        inbox.away |= !kept_up && inbox.waiting.empty();
        inbox.came.notify_one();
    });
    for (Id id_of_relay : flow.relays) {
        Flow& relay = flows_[id_of_relay];
        Record passed = record;
        passed.number = ++relay.newest;
        pass(id_of_relay, relay, passed);
    }
}

bool Flows::put(Id stream, Record record) {
    const std::lock_guard lock(mutex_);
    const auto found = flows_.find(stream);
    if (!links_ || found == flows_.end() || !found->second.made_here) return true;
    Flow& flow = found->second;
    if (!room(stream)) return false;
    if (!record.bytes) record.bytes = std::make_shared<const net::Buffer>(nullptr, std::span<const std::byte>());
    record.number = ++flow.newest;
    pass(stream, flow, record);
    wake();
    return true;
}

bool Flows::ready(Id stream) {
    const std::lock_guard lock(mutex_);
    bool free = false;
    each_taker(stream, [&](const auto& taker) { free |= taker.free(); });
    return free && room(stream);
}

bool Flows::beginning_wanted(Id stream) {
    const std::lock_guard lock(mutex_);
    return wants_beginning(stream);
}

std::shared_ptr<Inbox> Flows::open(Id sink) {
    const auto inbox = std::make_shared<Inbox>();
    inbox->sink = sink;
    const std::lock_guard lock(mutex_);
    if (const auto found = sinks_.find(sink); found != sinks_.end()) inbox->stream = found->second;
    inboxes_.push_back(inbox);
    wake();
    return inbox;
}

std::optional<Record> Flows::take(Inbox& inbox, std::chrono::microseconds wait, bool newest) {
    std::unique_lock lock(mutex_);
    const auto there = [&] {
        if (inbox.waiting.empty() && std::exchange(inbox.away, false)) wake(); // It can take a beginning again.
        return !inbox.waiting.empty();
    };
    if (inbox.waiting.needs_beginning() && std::exchange(held_, false)) wake(); // The one that had no room may have stopped by now.
    if (!there() && wait.count() > 0) inbox.came.wait_for(lock, wait, there);
    if (newest) inbox.waiting.skip();
    if (inbox.waiting.empty()) return std::nullopt;
    Record record = inbox.waiting.take();
    if (std::exchange(held_, false)) wake();
    return record;
}

void Flows::begin_again(Inbox& inbox) {
    const std::lock_guard lock(mutex_);
    inbox.waiting.start_over();
    inbox.away = false;
    wake();
}

void Flows::feed() {
    if (!pending_.exchange(false)) return;
    const std::lock_guard lock(mutex_);
    if (!links_) return;
    bool left = false;
    for (auto& [id, flow] : flows_) {
        for (Path& path : flow.paths) left |= !send(id, flow, path);
        if (!flow.from || flow.asked || !wants_beginning(id)) continue;
        flow.asked = ask(id, flow);
        left |= !flow.asked;
    }
    if (left) pending_ = true;
}

// Room for another record of the stream on its link. All streams together hold at most three quarters of what a link can, and each at most as much as they leave free of that, so neither state nor another stream waits for one whose consumer takes nothing.
bool Flows::fits(const Path& path) const {
    size_t records = links_->limits().data.records_per_link * 3 / 4;
    size_t bytes = links_->limits().data.bytes_per_link * 3 / 4;
    for (const auto& known : flows_)
        for (const Path& other : known.second.paths) {
            if (other.link != path.link) continue;
            records -= std::min<size_t>(records, other.held->records);
            bytes -= std::min<size_t>(bytes, other.held->bytes);
        }
    return path.held->unsent < kMostUnsent && path.held->records < records && path.held->bytes < bytes;
}

// Gives the network what it has room for; false while records wait, or a beginning would have to. Of the large records of a stream that wants the newest only one waits there, whose place a newer one can take; one on its way always arrives.
bool Flows::send(Id id, Flow& flow, Path& path) {
    if (!path.link || path.away) return true;
    if (path.down) path.down = links_->stack().send(path.link, {}).code != net::SendCode::Accepted;
    if (path.down) return false;
    while (!path.waiting.empty()) {
        const Record& next = path.waiting.front();
        const bool small = kHeadBytes + next.bytes->size() <= packet_bytes_;
        const std::shared_ptr<const Sent> last = path.large.sent.lock();
        const bool one_waits = last && !last->begun();
        // A small one goes as a datagram, which may overtake others, so only if it needs none and none needs it.
        const bool latest = flow.newest_only && (!small || (next.begins && !next.needed));
        const bool replaces = one_waits && latest && (next.begins || !path.large.needed);
        // One that needs the large one that waits stays behind it, as that one's place may go to a newer one.
        if (one_waits && !replaces && (!small || (path.large.needed && !next.begins))) return false;
        if (!replaces && !fits(path)) return false;

        Given given;
        given.key = replaces ? path.large.key : small ? 0 : next.number;
        given.bytes = next.bytes->size();
        given.needed = others_need(next);
        const uint8_t flags = uint8_t((next.begins ? kBegins : 0) | (next.needed ? kNeeded : 0) | (flow.newest_only ? kNewestOnly : 0));
        const auto sent = std::make_shared<const Sent>(Head{flags, flow.run, next.number, next.time}, next.bytes, links_->limits().data.bytes_per_channel, path.held, copied_);
        given.sent = sent;
        if (next.begins) path.beginning_sent = sent;
        net::Record record;
        record.traffic = net::TrafficKind::Stream;
        record.delivery = latest ? net::DeliveryRule::LatestOnly : net::DeliveryRule::Ordered;
        record.channel = id.v;
        record.key = latest ? given.key : 0;
        record.weight = kShare;
        record.source = sent;
        const std::shared_ptr<const Sent> last_small = path.small.sent.lock();
        const bool small_unsent = latest && small && !replaces && last_small && !last_small->begun() && path.small.key == given.key;
        const net::SendResult result = links_->stack().send(path.link, std::span<const net::Record>(&record, 1));
        path.down = result.code == net::SendCode::LinkDown || result.code == net::SendCode::UnknownLink;
        if (result.code != net::SendCode::Accepted) return false;

        if (replaces || small_unsent) {
            const Given& unsent = replaces ? path.large : path.small;
            --path.tally.records;
            path.tally.bytes -= unsent.bytes;
            ++path.tally.dropped;
        }
        ++path.tally.records;
        path.tally.bytes += given.bytes;
        path.tally.newest = next.number;
        if (latest) (small ? path.small : path.large) = std::move(given);
        path.waiting.take();
        if (std::exchange(held_, false)) wake(); // A relay has room again.
    }
    return !path.waiting.needs_beginning() || path.free();
}

bool Flows::ask(Id id, const Flow& flow) {
    net::Record record;
    record.traffic = net::TrafficKind::Stream;
    record.delivery = net::DeliveryRule::LatestOnly;
    record.channel = id.v;
    record.source = std::make_shared<const Sent>(Head{kAsks, flow.run, flow.newest, 0}, nullptr, packet_bytes_, std::make_shared<Held>(), copied_);
    return links_->stack().send(flow.from, std::span<const net::Record>(&record, 1)).code == net::SendCode::Accepted;
}

// Asks for nothing while a beginning is on its way there: one the machine had not seen when it asked, or, if it has seen none of these records since it started, one that has not arrived.
void Flows::asked_for(Flow& flow, net::LinkId link, bool same_run, uint64_t seen) {
    for (Path& path : flow.paths) {
        if (path.link != link) continue;
        const bool coming = same_run ? path.beginning > seen : path.waiting.has_beginning() || !path.beginning_sent.expired();
        path.asked |= !coming;
    }
}

bool Flows::ready(net::LinkId link, net::ChannelId channel) {
    const std::lock_guard lock(mutex_);
    if (has(link) && room(Id(channel))) return true;
    held_ = true;
    return false;
}

void Flows::gone(net::LinkId link) {
    std::erase_if(assembling_, [&](const auto& part) { return part.first.first == link; });
    const std::lock_guard lock(mutex_);
    std::erase_if(early_, [&](const Early& early) { return early.link == link; });
}

// What arrives on a link that no step has found yet waits, a large record with its sender and a small one here; from a device the main node doesn't let in none is ever taken.
void Flows::arrived(net::LinkId link, const net::RecordFragment& fragment) {
    const Id stream(fragment.channel);
    if (fragment.standalone) {
        const std::lock_guard lock(mutex_);
        if (has(link)) whole(link, stream, fragment.payload);
        else if (early_.size() < kMostEarly) early_.push_back({link, stream, fragment.payload});
        return;
    }
    Assembly& a = assembling_[{link, fragment.channel_slot}];
    if (fragment.reset) {
        a = {};
        return;
    }
    if (fragment.record_offset == 0) {
        a = {fragment.id, fragment.record_size, std::make_shared<std::vector<std::byte>>()};
        // A header can claim any size; past this, room comes with the bytes.
        a.bytes->reserve(size_t(std::min<uint64_t>(a.size, kMostBytes)));
    }
    if (!a.bytes || a.id != fragment.id || a.bytes->size() != fragment.record_offset) return;
    if (fragment.payload) {
        const std::span<const std::byte> more = fragment.payload->bytes();
        a.bytes->insert(a.bytes->end(), more.begin(), more.end());
        *copied_ += more.size();
    }
    if (!fragment.last || a.bytes->size() != a.size) return;
    const std::span<const std::byte> view(a.bytes->data(), a.bytes->size());
    const auto record = std::make_shared<const net::Buffer>(std::move(a.bytes), view);
    a = {};
    const std::lock_guard lock(mutex_);
    whole(link, stream, record);
}

void Flows::whole(net::LinkId link, Id stream, const net::BufferHandle& bytes) {
    const std::optional<Head> head = bytes ? head_of(bytes->bytes()) : std::nullopt;
    if (!head) return;
    // Kept also for a stream that no sink here names yet, so that asking for a beginning says what has gone by.
    Flow& flow = flows_[stream];
    pending_ = true;
    if (head->flags & kAsks) return asked_for(flow, link, head->run == flow.run, head->number);
    if (flow.made_here || (flow.from && flow.from != link)) return;
    flow.lively = true;
    if (head->run != flow.run) {
        flow.run = head->run;
        flow.newest = 0;
        flow.asked = false;
        each_taker(stream, [](auto& taker) { taker.waiting.need_beginning(); });
    }
    if (head->flags & kBegins) flow.asked = false;
    if (head->number <= flow.newest) { // A newer one overtook it.
        ++flow.tally.dropped;
        return;
    }
    flow.newest = head->number;
    flow.newest_only = (head->flags & kNewestOnly) != 0;
    Record record;
    record.bytes = std::make_shared<const net::Buffer>(bytes, bytes->bytes().subspan(kHeadBytes));
    record.time = head->time;
    record.begins = (head->flags & kBegins) != 0;
    record.needed = (head->flags & kNeeded) != 0;
    record.number = head->number;
    pass(stream, flow, record);
}

} // namespace dv::streams
