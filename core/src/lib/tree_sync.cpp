#include "davinci/lib/tree_sync.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/net/sources.hpp"
#include "davinci/payloads.hpp"
#include "davinci/step_reads.hpp"

namespace dv::sync {

namespace {

constexpr uint32_t kSessionMagic = 0x4456533B;
constexpr size_t kReadChunk = size_t(64) << 10;
constexpr uint8_t kStepWeight = 4, kLiveWeight = 2, kPayloadWeight = 1;
// What a payload record opens with: its hash, the base it extends and how many of the base's bytes it keeps.
struct PayloadHeader {
    Hash128 payload, base;
    uint64_t from = 0;
};
constexpr size_t kPayloadHeader = sizeof(PayloadHeader);
// A machine that has had no record for so long, though the main node sends one with every step, has a silent line.
constexpr std::chrono::milliseconds kSilent{50};
// For each entity of a piece of a full board, how many a step looks at for the nearest.
constexpr size_t kLookedAt = 24;
// How many entities a step hashes for the first check after a join.
constexpr size_t kHashedInAStep = 4000;
// How much of what is wanted a step looks through for what is late.
constexpr size_t kWantedInAStep = 2000;
// How many entities that wait for their payloads the cursor lists; of more it says that any may.
constexpr size_t kListedHeld = 1000;
// Payloads to send that are read from the files at the same time.
constexpr size_t kReadAhead = 64;
// How many small payloads a step takes in, or one record that holds more: the frame after an iPad's step has to prepare them.
constexpr size_t kTakenByIpad = 64, kTakenByMain = 1000;
// A payload of more bytes is put together and checked beside the steps; one of so many takes a step about 0.2 ms.
constexpr size_t kCheckedInStep = size_t(256) << 10;
// Steps not yet handed to the link are merged once this many wait.
constexpr size_t kUnsentMerge = 64;
// How many values of a component wait for their payloads, so that each shows however fast it changes; one more replaces the newest.
constexpr size_t kHeldValues = 8;
// Step numbers a machine reserves in its session file at a time; it reserves the next block once half is used.
constexpr uint64_t kStepBlock = uint64_t(1) << 16;
constexpr size_t kMainSlots = sizeof(MainChanges::types) / sizeof(MainChanges::types[0]);
constexpr size_t kHeldRanges = sizeof(SyncCursor::held_first) / sizeof(SyncCursor::held_first[0]);

bool is_change(Msg k) { return k == Msg::Create || k == Msg::Destroy || k == Msg::Parent || k == Msg::Set || k == Msg::Remove; }

bool holds_several(net::ChannelId channel) { return channel == kBoardPayloads || channel == kNewPayloads; }

// Empty when there are fewer bytes than one.
PayloadHeader header_of(std::span<const std::byte> record) {
    PayloadHeader head;
    if (record.size() >= kPayloadHeader) std::memcpy(&head, record.data(), kPayloadHeader);
    return head;
}

// Makes one version of two, the second of which extends the first; false when it keeps more than there is.
bool join_versions(std::vector<std::byte>& record, std::span<const std::byte> later) {
    PayloadHeader head = header_of(later);
    const uint64_t from = header_of(record).from;
    if (head.from > from + record.size() - kPayloadHeader) return false;
    record.resize(kPayloadHeader + (head.from > from ? head.from - from : 0));
    record.insert(record.end(), later.begin() + kPayloadHeader, later.end());
    head = {head.payload, header_of(record).base, std::min(head.from, from)};
    std::memcpy(record.data(), &head, kPayloadHeader);
    return true;
}

uint64_t random64() {
    std::random_device rd;
    return ((uint64_t(rd()) << 32) ^ rd()) | 1;
}

size_t depth(const World& w, Id id) {
    size_t d = 0;
    for (Id up = w.parent(id); up; up = w.parent(up)) ++d;
    return d;
}

bool read_all(const std::string& path, std::vector<std::byte>& out) {
    reads_file(path.c_str());
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::vector<std::byte> buf(kReadChunk);
    ssize_t n;
    while ((n = ::read(fd, buf.data(), buf.size())) > 0) out.insert(out.end(), buf.begin(), buf.begin() + n);
    ::close(fd);
    return n == 0;
}

// 0, or the error that stopped the write.
int write_atomic(const std::string& path, const std::vector<std::byte>& data) {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return errno;
    const std::byte* p = data.data();
    size_t n = data.size();
    int err = 0;
    while (n && !err) {
        ssize_t put = ::write(fd, p, n);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) err = put < 0 ? errno : EIO;
        else {
            p += put;
            n -= size_t(put);
        }
    }
    if (!err && ::fsync(fd) != 0) err = errno;
    ::close(fd);
    if (!err && ::rename(tmp.c_str(), path.c_str()) != 0) err = errno;
    return err;
}

net::RecordSourceHandle resident(std::shared_ptr<const std::vector<std::byte>> bytes) {
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    return std::make_shared<net::ResidentSource>(std::make_shared<const net::Buffer>(std::move(bytes), view));
}

// A record that holds its token until its last byte has left for the network.
class LeavingSource final : public net::RecordSource {
public:
    LeavingSource(net::RecordSourceHandle bytes, std::shared_ptr<const void> leaving) : source_(std::move(bytes)), leaving_(std::move(leaving)) {}

    uint64_t size() const noexcept override { return source_->size(); }
    uint64_t retained_bytes(size_t window) const noexcept override { return source_->retained_bytes(window); }

    net::BufferHandle read_chunk(uint64_t offset, size_t max_bytes) const override {
        net::BufferHandle chunk = source_->read_chunk(offset, max_bytes);
        if (chunk && offset + chunk->size() == size()) leaving_.reset();
        return chunk;
    }

private:
    net::RecordSourceHandle source_;
    mutable std::shared_ptr<const void> leaving_;
};

// A payload record: its header, then the stored bytes past the base, viewed in place.
class PayloadSource final : public net::RecordSource {
public:
    PayloadSource(const std::array<std::byte, kPayloadHeader>& header, std::shared_ptr<const PayloadBytes> data, size_t from)
        : header_(header), data_(std::move(data)), from_(from) {}

    uint64_t size() const noexcept override { return kPayloadHeader + data_->size() - from_; }

    net::BufferHandle read_chunk(uint64_t offset, size_t max_bytes) const override {
        if (offset >= size() || !max_bytes) return {};
        const size_t amount = size_t(std::min<uint64_t>(size() - offset, max_bytes));
        if (offset >= kPayloadHeader) {
            const size_t at = from_ + size_t(offset - kPayloadHeader);
            return std::make_shared<const net::Buffer>(data_, std::span<const std::byte>(data_->data() + at, amount));
        }
        auto bytes = std::make_shared<std::vector<std::byte>>(amount);
        const size_t head = std::min<size_t>(amount, kPayloadHeader - size_t(offset));
        std::memcpy(bytes->data(), header_.data() + offset, head);
        if (amount > head) std::memcpy(bytes->data() + head, data_->data() + from_, amount - head);
        const std::span<const std::byte> view(bytes->data(), bytes->size());
        return std::make_shared<const net::Buffer>(std::move(bytes), view);
    }

private:
    std::array<std::byte, kPayloadHeader> header_;
    std::shared_ptr<const PayloadBytes> data_;
    size_t from_;
};

// Calls f(whole frame) for each frame of a body.
template <class F> void each_whole(std::span<const std::byte> b, F&& f) {
    size_t off = 0;
    while (b.size() - off >= kHeaderBytes) {
        const uint32_t len = frame_length(b.data() + off);
        if (!len || b.size() - off - kLengthBytes < len) break;
        f(b.subspan(off, kLengthBytes + len));
        off += kLengthBytes + len;
    }
}

Reader body_of(std::span<const std::byte> whole) { return Reader(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes); }

// The component a change sets or removes, by wire type; none for one that is about its entity.
TypeId component_in(std::span<const std::byte> change) {
    const Msg kind = frame_kind(change.data());
    if (kind != Msg::Set && kind != Msg::Remove) return kNoType;
    Reader r = body_of(change);
    r.id();
    return r.u32();
}

} // namespace

// The widest gaps stay between the ranges, so the closest join.
void set_held(SyncCursor& cursor, std::vector<uint64_t> counters) {
    cursor = {cursor.run, cursor.step};
    if (counters.empty()) return;
    std::sort(counters.begin(), counters.end());
    auto gap = [&](size_t i) { return counters[i] - counters[i - 1]; };
    std::vector<size_t> starts;
    for (size_t i = 1; i < counters.size(); ++i)
        if (gap(i) > 1) starts.push_back(i);
    if (starts.size() >= kHeldRanges) {
        std::nth_element(starts.begin(), starts.begin() + (kHeldRanges - 1), starts.end(), [&](size_t a, size_t b) { return gap(a) > gap(b); });
        starts.resize(kHeldRanges - 1);
        std::sort(starts.begin(), starts.end());
    }
    size_t range = 0;
    cursor.held_first[0] = counters.front();
    for (size_t i : starts) {
        cursor.held_last[range++] = counters[i - 1];
        cursor.held_first[range] = counters[i];
    }
    cursor.held_last[range] = counters.back();
}

bool is_held(const SyncCursor& cursor, uint64_t counter) {
    for (size_t i = 0; i < kHeldRanges; ++i)
        if (cursor.held_first[i] <= counter && counter <= cursor.held_last[i]) return true;
    return false;
}

// Writes the session file off the step thread, a newer state replacing one not yet written; tells the world which step the file covers, and the sync which step numbers it reserves.
struct TreeSync::Disk {
    std::string path;
    World& world;
    std::mutex m;
    std::condition_variable work, idle;
    std::vector<std::byte> next;
    bool has_next = false, busy = false, stop = false;
    int error = 0;
    // The step the newest state covers through, and the step it was taken at.
    uint64_t covers = 0, next_at = 0, next_reserved = 0;
    // Step numbers below this are reserved in the file on disk.
    std::atomic<uint64_t> usable{0};
    std::thread thread;

    Disk(std::string p, World& w, uint64_t step, uint64_t reserved) : path(std::move(p)), world(w), covers(step), usable(reserved) {
        world.set_session_step(step);
        thread = std::thread([this] { loop(); });
    }
    ~Disk() {
        {
            std::lock_guard<std::mutex> g(m);
            stop = true;
            work.notify_all();
        }
        thread.join();
        world.set_session_step(~uint64_t(0));
    }
    void post(std::vector<std::byte> bytes, uint64_t step, uint64_t reserved) {
        std::lock_guard<std::mutex> g(m);
        next = std::move(bytes);
        has_next = true;
        next_at = covers = step;
        next_reserved = reserved;
        work.notify_all();
    }
    // Nothing changed by this step: the state on disk, or the one on its way there, covers it too.
    void clean(uint64_t step) {
        std::lock_guard<std::mutex> g(m);
        covers = step;
        if (!has_next && !busy) world.set_session_step(step);
    }
    // The last write's error; 0 once one succeeds.
    int failure() {
        std::lock_guard<std::mutex> g(m);
        return error;
    }
    void flush() {
        std::unique_lock<std::mutex> g(m);
        idle.wait(g, [&] { return !has_next && !busy; });
    }
    void loop() {
        std::unique_lock<std::mutex> g(m);
        while (true) {
            work.wait(g, [&] { return has_next || stop; });
            if (!has_next) return;
            std::vector<std::byte> bytes = std::move(next);
            const uint64_t reserved = next_reserved;
            has_next = false;
            busy = true;
            g.unlock();
            int err = write_atomic(path, bytes);
            g.lock();
            busy = false;
            error = err;
            if (!err) usable.store(reserved, std::memory_order_release);
            world.set_session_step(has_next ? next_at - 1 : covers);
            idle.notify_all();
        }
    }
};

TreeSync::TreeSync(World& w, net::Links& links, SyncConfig config) : w_(w), s_(w.store()), links_(links), config_(std::move(config)) {
    // The numbers begin again with each step. publish() leaves them at 0, so any left here say the last step was not sent: the comparison looks at every bucket for it.
    const auto begin = [this, begun = std::make_shared<uint64_t>(~uint64_t(0))] {
        const uint64_t now = w_.step_number();
        if (std::exchange(*begun, now) == now) return;
        if (stamped_changes_ || stamped_ops_)
            for (auto& [m, p] : peers_) p->sums.mark_all();
        stamped_changes_ = stamped_ops_ = 0;
    };
    if (config_.main) {
        run_ = random64();
        began_ = w_.step_number();
        first_next_.assign(s_.next_counters.begin(), s_.next_counters.end());
        library_system(w_, "dv.sync.stamp", [this, begin](World&) {
            begin();
            stamp_main();
        });
        share_ = std::make_unique<share::Share>(w_, config_.piece / 2);
        library_system(w_, "dv.share", [this](World&) { share_->run(); });
        tree_systems::open(w_);
    } else {
        systems_ = std::make_unique<tree_systems::Follower>(w_, config_.run_code);
        w_.follow_registry(true);
        s_.wire_mapped = true;
        main_ = std::make_unique<Peer>();
        session_ = random64();
        // Step numbers start at 1, so the main node's read mark of 0 covers none.
        seq_offset_ = 1;
        if (const Id machine = links_.machine()) know_machine(machine);
        restore();
    }
    each_element(s_, [&](Id id) { index_.add(id); });
    w_.payloads().ask_peers = [this](Hash128 h) { want(h); };
    w_.payloads().ask_near_peers = [this](Hash128 h) { near_wants_.emplace_back(h, true); };
    w_.payloads().cancel_near_peers = [this](Hash128 h) { near_wants_.emplace_back(h, false); };
    if (!config_.main) w_.payloads().may_discard_image = [this](Hash128 h) {
        const auto* found = main_ ? main_->has.find(h) : nullptr;
        if (std::getenv("DV_TRACE_PHOTO")) std::fprintf(stderr, "TRACE MAY dev=%u step=%llu joined=%d ipad=%d outbox=%zu peer_has=%d peer_expired=%d peer_saved=%llu hash=%llu/%llu\n",
            unsigned(w_.device()), (unsigned long long)w_.step_number(), main_ && main_->joined, w_.has<IPad>(links_.machine()), outbox_.size(),
            found != nullptr, found && found->expired(), (unsigned long long)(main_ ? main_->saved : 0), (unsigned long long)h.hi, (unsigned long long)h.lo);
        return main_ && main_->joined && w_.has<IPad>(links_.machine()) && outbox_.empty() && found && found->expired();
    };
    links_.handle(net::TrafficKind::State, [this](net::Arrival&& a) { inbox_.push_back(std::move(a)); });
    library_system(w_, "dv.sync", [this, begin](World&) {
        begin();
        step();
    });
    library_system(w_, "dv.sync.send", [this](World&) { publish(); });
}

TreeSync::~TreeSync() {
    for (const char* name : {"dv.sync", "dv.sync.stamp", "dv.share", "dv.sync.send"}) w_.remove_system(name);
    links_.handle(net::TrafficKind::State, {});
    w_.payloads().ask_peers = nullptr;
    w_.payloads().ask_near_peers = w_.payloads().cancel_near_peers = nullptr;
    w_.payloads().may_discard_image = nullptr;
    flush_storage();
}

bool TreeSync::joined() const { return main_ && main_->joined; }

bool TreeSync::joined(Id machine) const {
    const auto found = peers_.find(machine.v);
    return found != peers_.end() && found->second->joined;
}

uint64_t TreeSync::main_step() const { return main_ ? main_->applied : 0; }

std::vector<Id> TreeSync::hidden_ids() const {
    std::vector<Id> out;
    for (const auto& [v, h] : hidden_) out.push_back(Id(v));
    std::sort(out.begin(), out.end(), [](Id a, Id b) { return a.v < b.v; });
    return out;
}

std::string TreeSync::describe() const {
    std::string out;
    auto line = [&](const Peer& p) {
        char buf[416];
        std::snprintf(buf, sizeof(buf),
                      "%s%llx on link %llu epoch %llu: %s%s, applied %llu, read %llu, saved %llu, sent through %llu, %zu records and %zu payloads waiting, %zu answers",
                      out.empty() ? "" : "; ", (unsigned long long)p.machine.v, (unsigned long long)p.link, (unsigned long long)(p.epoch & 0xFFFF),
                      p.joined ? "joined" : "not joined", p.welcomed ? ", welcomed" : "", (unsigned long long)p.applied, (unsigned long long)p.read,
                      (unsigned long long)p.saved, (unsigned long long)p.sent_through, p.unsent.size(), p.payloads.size(), p.answers.size());
        out += buf;
    };
    if (main_) line(*main_);
    for (const auto& [m, p] : peers_) line(*p);
    const std::string steps = outbox_.empty() ? std::string() : " (steps " + std::to_string(outbox_.front().step) + " to " + std::to_string(outbox_.back().step) + ")";
    return out + "; " + std::to_string(inbox_.size()) + " arrivals waiting, outbox " + std::to_string(outbox_.size()) + steps + ", " + std::to_string(kept_.size()) +
           " kept, " + std::to_string(hidden_.size()) + " hidden, run " + std::to_string(run_ & 0xFFFF) + ", session " + std::to_string(session_ & 0xFFFF) + ", next step " + std::to_string(seq()) + ", reserved " +
           std::to_string(reserved_) + ", " + std::to_string(repairs_) + " repairs";
}

std::string TreeSync::describe(Id id) {
    std::string out = s_.alive(id) ? "alive" : "not alive";
    if (const auto own = own_.find(id.v); own != own_.end()) {
        out += ", own change: place at " + std::to_string(own->second.structure);
        for (const auto& [wire, at] : own->second.values) out += ", type " + std::to_string(wire) + " at " + std::to_string(at);
    }
    if (const auto hid = hidden_.find(id.v); hid != hidden_.end()) out += ", hidden under " + std::to_string(hid->second.parent.v);
    if (const auto kept = kept_.find(id.v); kept != kept_.end())
        out += std::string(", kept: ") + (kept->second.gone ? "gone" : kept->second.place ? "a place" : "no place") + ", " + std::to_string(kept->second.values.size()) + " values";
    if (config_.main && s_.alive(id))
        out += ", main-node changes: place at " + std::to_string(place_step(id)) + ", any at " + std::to_string(any_step(id));
    if (const auto wt = waiting_.find(id.v); wt != waiting_.end())
        out += ", held for " + std::to_string(wt->second.missing.size()) + " payloads with " + std::to_string(wt->second.frames.size()) + " changes";
    const uint32_t b = bucket_of(id);
    auto peer = [&](Peer& p) {
        const uint64_t fresh = bucket_hash(index_, w_, b, scratch_, [&](Id e) { return in_tree(p, e); });
        out += "; for " + std::to_string(p.machine.v) + (in_tree(p, id) ? ": in its tree" : ": not in its tree") + (p.held.has(id) ? ", held" : ", not held") +
               ", bucket " + std::to_string(b) + (p.sums.dirty[b] ? " dirty" : " clean") + (p.sums.sums[b] == fresh ? ", sum current" : ", sum stale") +
               ", summary at " + std::to_string(p.summary_at);
    };
    if (main_) peer(*main_);
    for (auto& [m, p] : peers_) peer(*p);
    return out;
}

void TreeSync::want(Hash128 h) {
    if (h) wants_.push_back(h);
}

// Whether a value naming h goes in only with its bytes, and they are not here: on a machine the pushed fields, on the main node every one.
bool TreeSync::lacks(Hash128 h, Delivery d) {
    return (config_.main || d == Delivery::Pushed) && !w_.payloads().held(h, w_.step_number());
}

void TreeSync::flush_storage() {
    if (!disk_) return;
    persist_dirty_ = true;
    persist(w_.step_number());
    disk_->flush();
}

Author TreeSync::author_of(const Peer& p) const { return config_.main ? Author{p.machine.device(), kSyncAgent} : Author{kNodeDevice, kSyncAgent}; }

bool TreeSync::in_tree(const Peer& p, Id id) const { return p.machine && s_.alive(id) && machines::machine_of(w_, id) == p.machine; }

const LiveSync* TreeSync::live_policy(Id id) { return s_.alive(id) ? w_.get<LiveSync>(id) : nullptr; }

// Whether LiveSync on the entity asks its machine for a component that crosses only then.
bool TreeSync::asked(Id id, TypeId t) {
    const LiveSync* ls = s_.type(t).flags & kTypeAskedSync ? live_policy(id) : nullptr;
    return ls && live_type(s_, lists_.get(w_, ls->types), t);
}

// What is asked for goes one way: what the main node does to its copy is nothing the machine hears of.
bool TreeSync::sends(Id id, TypeId t) { return t < s_.type_count() && (synced(s_, t) || (!config_.main && asked(id, t))); }

uint64_t TreeSync::gap(const Peer& p) {
    const SyncRate* rate = p.machine && s_.alive(p.machine) ? w_.get<SyncRate>(p.machine) : nullptr;
    if (!rate || !(rate->hz > 0)) return 1;
    const float sps = own_steps_per_second(w_, config_.timing.steps_per_second);
    return std::max<uint64_t>(1, uint64_t(std::lround(sps / rate->hz)));
}

uint64_t TreeSync::own_place(Id id) const {
    const auto found = own_.find(id.v);
    return found == own_.end() ? 0 : found->second.structure;
}

// Whether what arrives can go under it: what stood under something the machine just deleted is there until the step's observers delete it, and counts as gone.
bool TreeSync::takes_children(Id id) const { return s_.alive(id) && (!own_place(id) || in_tree(*main_, id)); }

uint64_t TreeSync::own_value(Id id, TypeId wire) const {
    const auto found = own_.find(id.v);
    if (found == own_.end()) return 0;
    for (const auto& [t, at] : found->second.values)
        if (t == wire) return at;
    return 0;
}

// The last main-node step whose changes are all in this machine's tree: one whose changes wait here for their payloads is not.
uint64_t TreeSync::seen() const {
    const uint64_t applied = main_ ? main_->applied : 0;
    while (!first_held_.empty()) {
        const auto [step, v] = first_held_.top();
        const auto held = waiting_.find(v);
        const bool gone = held == waiting_.end() || held->second.frames.empty();
        if (!gone && held->second.frames.front().step == step) return std::min(applied, step ? step - 1 : 0);
        first_held_.pop();
        if (!gone) first_held_.emplace(held->second.frames.front().step, v);
    }
    return applied;
}

// Ids are never reused: an absent one the main node had before, and did not hold back, is an entity it deleted.
bool TreeSync::seen_deleted(const Peer& p, Id id) const {
    if (!id.counter() || s_.alive(id) || waiting_.count(id.v)) return false;
    return changes_.was_deleted(id) || (id.device() < first_next_.size() && id.counter() < first_next_[id.device()] && !is_held(p.resumed, id.counter()));
}

uint64_t TreeSync::place_step(Id id) const {
    const MainChanges* m = s_.alive(id) ? w_.get<MainChanges>(id) : nullptr;
    return m ? m->place : 0;
}

uint64_t TreeSync::value_step(Id id, TypeId t) const {
    const MainChanges* m = s_.alive(id) ? w_.get<MainChanges>(id) : nullptr;
    if (!m) return 0;
    for (size_t i = 0; i < kMainSlots; ++i)
        if (m->steps[i] && m->types[i] == t) return m->steps[i];
    return m->rest;
}

uint64_t TreeSync::any_step(Id id) const {
    const MainChanges* m = s_.alive(id) ? w_.get<MainChanges>(id) : nullptr;
    if (!m) return 0;
    uint64_t at = std::max(m->place, m->rest);
    for (uint64_t s : m->steps) at = std::max(at, s);
    return at;
}

// What arrived is applied before this step's systems run, as the other side's author.
void TreeSync::step() {
    if (config_.main || looked_ - main_->came < kSilent) ++clock_;
    looked_ = std::chrono::steady_clock::now();
    own_author_ = w_.author();
    w_.collect(own_author_);
    // Changes made since the last step were made with what the tree held then, before a delete among them ends a wait.
    if (!config_.main) step_seen_ = seen();
    forget_waits(w_.step_ops());
    if (config_.main) {
        share_changes();
        stamp_main();
        find_peers();
    } else {
        if (!main_->machine)
            if (const Id machine = links_.machine()) know_machine(machine);
        // What this world's code changed goes out as one step, read from the tree as the code left it, before the main node's next frames apply.
        cut(w_.step_changes(), w_.step_ops());
        join_main();
    }
    put_checked();
    std::deque<net::Arrival> arrived = std::move(inbox_);
    inbox_.clear();
    for (net::Arrival& a : arrived) {
        Peer* p = peer_of(a.link);
        if (!p) {
            if (config_.main && links_.epoch(a.link)) inbox_.push_back(std::move(a));
            continue;
        }
        const Author was = w_.author();
        w_.set_author(author_of(*p));
        arrive(*p, a);
        w_.collect(author_of(*p));
        w_.set_author(was);
        share_changes();
    }
    if (types_changed_) {
        types_changed_ = false;
        w_.rebind_types();
    }
    const std::vector<Peer*> peers = joined_peers();
    const auto waits = [](const Peer* p) { return !p->new_to_take.empty() || !p->board_to_take.empty(); };
    const size_t waiting = std::max<size_t>(1, size_t(std::ranges::count_if(peers, waits)));
    for (Peer* p : peers) take_in(*p, config_.main ? kTakenByMain / waiting : kTakenByIpad);
    // Nobody is asked for what may be among the rest.
    if (config_.main && std::ranges::any_of(peers, waits))
        for (Peer* p : peers) p->heard = clock_;
    release_waiting();
    if (systems_) systems_->follow(main_->machine);
    for (const auto& [h, on] : std::exchange(near_wants_, {})) {
        const auto found = wanted_.find(h);
        if (on && found == wanted_.end()) wanted(h, 0).near = true;
        else if (found != wanted_.end() && found->second.near) found->second.near_cancelled = !on;
    }
    for (Hash128 h : std::exchange(wants_, {})) {
        Want& w = wanted(h, 0);
        w.read = true;
        w.near = false;
    }
    ask_for_late();
}

// A payload that isn't here: named in that step by what brings it, or with 0 to be asked for now.
TreeSync::Want& TreeSync::wanted(Hash128 h, uint64_t at) {
    const auto [want, fresh] = wanted_.try_emplace(h, Want{at, config_.timing.pull_wait});
    if (fresh && !at) ask_now_.push_back(h);
    return want->second;
}

// What waited for the payload no longer does.
void TreeSync::came(Hash128 h) {
    const auto want = wanted_.extract(h);
    if (want.empty()) return;
    for (uint64_t v : want.mapped().holds) {
        const auto held = waiting_.find(v);
        if (held == waiting_.end()) continue;
        if (std::erase(held->second.missing, h)) count_missing(v, held->second);
    }
}

// Whether a value or a held change names it.
bool TreeSync::needed(Hash128 h, const Want& want) const {
    return w_.payloads().refs(h) || std::ranges::any_of(want.holds, [&](uint64_t v) {
        const auto held = waiting_.find(v);
        return held != waiting_.end() && std::ranges::count(held->second.missing, h);
    });
}

// Payloads that nothing brings are asked for at once, and those that are late, ever more slowly; of very many each step looks at some.
void TreeSync::ask_for_late() {
    const uint64_t now = clock_;
    const std::vector<Peer*> peers = joined_peers();
    const auto look_at = [&](auto found) {
        const Hash128 h = found->first;
        Want& want = found->second;
        // It isn't late while others still come from there, unless they were named after it.
        const auto late = [&](const Peer* p) {
            const uint64_t since = want.at < (want.board ? p->passed_board : p->passed_new) ? want.at : std::max(want.at, p->heard);
            return !want.at || now - since >= want.wait;
        };
        if (w_.payloads().get(h)) return came(h);
        if (want.near && want.near_cancelled && !want.read && want.holds.empty()) return (void)wanted_.erase(found);
        if (w_.payloads().being_read(h) || std::none_of(peers.begin(), peers.end(), late)) return;
        // The world counts what a value names only once this step is over.
        if (want.at && !want.read && !needed(h, want)) return (void)wanted_.erase(found);
        for (Peer* p : peers)
            if (late(p)) ask(*p, h, want.at ? Hash128{} : w_.payloads().previous(h));
        want.at = now;
        want.wait *= 2;
    };
    for (Hash128 h : std::exchange(ask_now_, {}))
        if (const auto found = wanted_.find(h); found != wanted_.end()) look_at(found);
    auto next = wanted_.upper_bound(looked_at_);
    for (size_t n = std::min(wanted_.size(), kWantedInAStep); n && !wanted_.empty(); --n) {
        if (next == wanted_.end()) next = wanted_.begin();
        const auto want = next++;
        looked_at_ = want->first;
        look_at(want);
    }
    release_waiting();
    // All in one record, so they never hold up a step.
    for (Peer* p : peers)
        if (p->asks.w.size()) {
            queue(*p, p->asks);
            drain(*p);
        }
}

std::vector<TreeSync::Peer*> TreeSync::joined_peers() {
    std::vector<Peer*> out;
    if (main_ && main_->joined) out.push_back(main_.get());
    for (auto& [m, p] : peers_)
        if (p->joined) out.push_back(p.get());
    return out;
}

// The main node's peers are the machines its own element has an end to, each on that end's link.
void TreeSync::find_peers() {
    std::unordered_set<uint64_t> seen;
    if (s_.alive(kMainMachine)) {
        std::vector<std::pair<Id, Id>> ends;
        for (Handle kid : w_.kids(kMainMachine))
            if (const Connection* c = w_.get<Connection>(kid); c && c->peer && s_.alive(c->peer)) ends.emplace_back(kid.id, c->peer);
        for (const auto& [end, machine] : ends) {
            std::unique_ptr<Peer>& slot = peers_[machine.v];
            if (!slot) {
                slot = std::make_unique<Peer>();
                slot->machine = machine;
                if (const SyncCursor* cursor = w_.get<SyncCursor>(machine)) {
                    slot->resumed = *cursor;
                    slot->session = cursor->run;
                    slot->applied = slot->read = slot->saved = cursor->step;
                }
            }
            Peer& p = *slot;
            const net::LinkId link = links_.link_of(end);
            const net::LinkEpoch epoch = link ? links_.epoch(link) : 0;
            // Nothing goes on a link until it is known which app is there, as one that started again gets everything anew.
            p.link = epoch ? link : 0;
            if (epoch && epoch != p.epoch) {
                p.epoch = epoch;
                p.joined = false;
                p.unsent.clear();
            }
            seen.insert(machine.v);
        }
    }
    std::erase_if(peers_, [&](const auto& e) { return !seen.count(e.first); });
}

// A machine learns its element from its network, or from the main node's welcome: its cursor says where it left off, and the main node holds its tree.
void TreeSync::know_machine(Id machine) {
    Peer& p = *main_;
    p.machine = machine;
    if (const SyncCursor* cursor = !run_ && s_.alive(machine) ? w_.get<SyncCursor>(machine) : nullptr) {
        run_ = cursor->run;
        p.applied = cursor->step;
    }
    each_element(s_, [&](Id id) {
        if (in_tree(p, id)) p.held.set(id, true);
    });
}

// A machine joins on its first connection and again whenever the main node's end started anew; a short drop changes nothing.
void TreeSync::join_main() {
    Peer& p = *main_;
    const net::LinkId link = links_.main_link();
    const net::LinkEpoch epoch = link ? links_.epoch(link) : 0;
    if (!epoch || (link == p.link && epoch == p.epoch)) return;
    p.link = link;
    p.epoch = epoch;
    p.joined = p.welcomed = p.in_step = false;
    p.in = {};
    p.unsent.clear();
    p.payloads.clear();
    p.asks.w.clear();
    p.heard = p.passed_new = p.passed_board = 0;
    p.new_to_take.clear();
    p.board_to_take.clear();
    p.growing.clear();
    p.offered.clear();
    p.has.clear();
    p.chains.clear();
    p.live.clear();
    p.join = random64();
    other_board_ = 0;
    FrameWriter f;
    f.begin(Msg::Join);
    f.w.u64(config_.board);
    // With part of a board it hasn't what it could catch up from.
    f.w.u64(coming_ ? 0 : run_);
    f.w.u64(p.applied);
    f.w.u64(session_);
    f.w.u64(p.join);
    f.end();
    queue(p, f);
    drain(p);
}

TreeSync::Peer* TreeSync::peer_of(net::LinkId link) {
    if (!link) return nullptr;
    if (main_) return main_->link == link ? main_.get() : nullptr;
    for (auto& [m, p] : peers_)
        if (p->link == link) return p.get();
    return nullptr;
}

TreeSync::Peer* TreeSync::peer_by_machine(uint64_t machine) {
    if (main_) return main_.get();
    const auto found = peers_.find(machine);
    return found == peers_.end() ? nullptr : found->second.get();
}

void TreeSync::arrive(Peer& p, net::Arrival& a) {
    p.came = std::chrono::steady_clock::now();
    if (a.channel & kPayloadChannels) {
        ++payload_records_;
        if (!holds_several(a.channel) && !lacking_base(a)) on_payload(p, a, a.bytes);
        else (a.channel == kBoardPayloads ? p.board_to_take : p.new_to_take).push_back(std::move(a));
        return;
    }
    const std::vector<std::byte>& b = a.bytes;
    const bool more = p.in_step;
    size_t off = 0;
    while (b.size() - off >= kHeaderBytes) {
        const uint32_t len = frame_length(b.data() + off);
        if (!len || b.size() - off - kLengthBytes < len) break;
        Reader r(b.data() + off + kHeaderBytes, len - kKindBytes);
        frame(p, frame_kind(b.data() + off), r, std::span<const std::byte>(b.data() + off, kLengthBytes + len));
        off += kLengthBytes + len;
    }
    if (off != b.size()) refuse(p, "a damaged record");
    // A step of several records takes most of the line, so nothing is late while it comes.
    if (more || p.in_step) p.heard = clock_;
    // Together, as a record each would fill the channel, and no step goes until all of them have.
    if (p.check.w.size()) queue(p, p.check);
    // From the first piece of a board on the machine works with what it has.
    if (coming_ && coming_->began && !p.joined) {
        start(p);
        replay_outbox(p.mark);
        show_hidden();
    }
}

// What the other side should never send is reported, and not taken.
void TreeSync::refuse(const Peer& p, const std::string& what) {
    if (config_.main) w_.report("sync: machine %u sent %s; not taken", unsigned(p.machine.device()), what.c_str());
    else w_.report("sync: the main node sent %s; not taken", what.c_str());
}

namespace {

// How far the main node had read a machine's steps, overall and per element.
void read_mark(Reader& r, uint64_t& read, std::unordered_map<uint64_t, uint64_t>& through) {
    read = r.u64();
    const uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        const Id id = r.id();
        through[id.v] = r.u64();
    }
}

} // namespace

void TreeSync::frame(Peer& p, Msg kind, Reader& r, std::span<const std::byte> whole) {
    // Until its welcome a machine takes nothing else: the main node may have another board open, or the link still carry an earlier run's.
    if (!config_.main && !p.welcomed && kind != Msg::Welcome) return;
    const bool from_main = kind == Msg::Welcome || kind == Msg::TypeDef || kind == Msg::Joined || kind == Msg::Summary || kind == Msg::GroupHashes ||
                           kind == Msg::BucketData || kind == Msg::State;
    const bool from_machine = kind == Msg::Join || kind == Msg::WantGroup || kind == Msg::WantBuckets || kind == Msg::Applied || kind == Msg::PayloadGone;
    if (config_.main ? from_main : from_machine) return refuse(p, "a frame of a kind it never sends");
    // The hash check belongs to one join: what the link still carried from an earlier run of either side is not taken.
    const bool check = kind == Msg::Summary || kind == Msg::WantGroup || kind == Msg::GroupHashes || kind == Msg::WantBuckets || kind == Msg::BucketData;
    if (check && !p.joined) return;
    switch (kind) {
    case Msg::Join: on_join(p, r); break;
    case Msg::Welcome: on_welcome(p, r); break;
    case Msg::TypeDef: on_typedef(r); break;
    case Msg::Begin:
        p.in = {};
        p.in.step = r.u64();
        p.in.applied = r.u64();
        p.in.saved = r.u64();
        p.in_step = !r.failed();
        break;
    case Msg::End:
        if (p.in_step) {
            if (config_.main) read_step(p, p.in);
            else apply_step(p, p.in);
        }
        p.in_step = false;
        p.in = {};
        break;
    case Msg::State:
        if (p.in_step) {
            p.in.frames.insert(p.in.frames.end(), whole.begin(), whole.end());
            return;
        }
        if (!p.joined) return;
        take_mark(r, p.mark);
        break;
    case Msg::Applied:
        if (!p.in_step) return refuse(p, "a change outside a step");
        p.in.frames.insert(p.in.frames.end(), whole.begin(), whole.end());
        return;
    case Msg::Joined: on_joined(p, r); break;
    case Msg::Live: apply_live(p, r); break;
    case Msg::Summary: on_summary(p, r); break;
    case Msg::WantGroup: on_want_group(p, r); break;
    case Msg::GroupHashes: on_group_hashes(p, r); break;
    case Msg::WantBuckets: on_want_buckets(p, r); break;
    case Msg::BucketData: on_bucket_data(p, r); break;
    case Msg::PayloadWant: {
        const Hash128 h{r.u64(), r.u64()};
        const Hash128 base{r.u64(), r.u64()};
        if (r.failed() || !h) break;
        if (base) p.has.try_emplace(base);
        if (p.has[h].expired()) push(p, h, base, Turn::Asked);
        break;
    }
    case Msg::PayloadGone: {
        const Hash128 h{r.u64(), r.u64()};
        if (!r.failed() && h) on_payload_gone(p, h);
        break;
    }
    default:
        if (!is_change(kind)) return refuse(p, "a frame of a kind it never sends");
        if (!p.in_step) return refuse(p, "a change outside a step");
        p.in.frames.insert(p.in.frames.end(), whole.begin(), whole.end());
        return;
    }
    if (r.failed()) refuse(p, "a frame that does not read whole");
}

namespace {

void write_joined(FrameWriter& f, uint64_t step) {
    f.begin(Msg::Joined);
    f.w.u64(step);
    f.end();
}

} // namespace

// The main node answers a joining machine with its types, then what it missed since the step it names, or its whole tree piece by piece, then live.
void TreeSync::on_join(Peer& p, Reader& r) {
    const uint64_t board = r.u64(), run = r.u64(), since = r.u64(), session = r.u64(), join = r.u64();
    if (r.failed()) return;
    p.joined = p.in_step = false;
    p.in = {};
    p.unsent.clear();
    p.payloads.clear();
    p.asks.w.clear();
    p.buckets.clear();
    p.heard = p.passed_new = p.passed_board = 0;
    p.new_to_take.clear();
    p.board_to_take.clear();
    p.growing.clear();
    p.offered.clear();
    p.has.clear();
    p.chains.clear();
    p.values.clear();
    p.live.clear();
    p.structure.clear();
    p.settling.clear();
    p.board.reset();
    if (board && board != config_.board) return turn_away(p, join, board);
    if (session != p.session) {
        // A new session numbers its steps afresh: what the main node read or holds of the old one no longer orders anything.
        p.session = session;
        p.applied = p.read = p.saved = 0;
        p.applied_at.clear();
        drop_holds(p);
        p.value_steps.clear();
        // The app that opened has nothing selected.
        if (const TypeId selected = s_.find_type(Reflect<input::Selected>::name); selected != kNoType) {
            const Pool& pool = s_.pools[size_t(s_.meta[selected].pool)];
            for (Id id : std::vector<Id>(pool.owner, pool.owner + pool.count))
                if (in_tree(p, id)) s_.remove(id, selected);
        }
    }
    // A machine back without its world numbers on past every id the main node has had from it, so none is ever made twice.
    if (s_.alive(p.machine)) {
        const uint64_t next = s_.next_counter(p.machine.device());
        const NextId* had = w_.get<NextId>(p.machine);
        if (!had || had->counter < next) {
            w_.collect(author_of(p));
            w_.set(p.machine, NextId{next});
            w_.collect(own_author_);
        }
    }
    const uint64_t now = w_.step_number();
    const uint64_t at = now ? now - 1 : 0;
    const bool catching_up = run == run_ && since <= at && changes_.covers(since) && at - since <= config_.timing.catch_up_steps;
    FrameWriter f;
    f.begin(Msg::Welcome);
    f.w.u64(join);
    f.w.u64(config_.board);
    f.w.u64(run_);
    f.w.u64(at);
    f.w.u64(p.applied);
    f.w.u64(p.saved);
    f.w.id(p.machine);
    f.w.u8(catching_up ? 0 : 1);
    f.w.u64(p.read);
    f.w.u64(began_);
    f.end();
    p.types_sent = 0;
    p.registry_seen = 0;
    send_types(p, f);
    begin_step(p, f, at);
    write_state(p, f);
    // The list of what runs there goes ahead of everything that its tree names.
    const TreeSystems* systems = s_.alive(p.machine) ? w_.get<TreeSystems>(p.machine) : nullptr;
    if (systems && systems->list && p.has.try_emplace(systems->list).second) p.offered.emplace_back(systems->list, Turn::Board);
    if (catching_up) catch_up(p, f, since);
    else begin_board(p);
    write_end(p, f, at);
    if (catching_up) write_joined(f, at);
    queue(p, f);
    p.joined = true;
    p.last_send = p.summary_at = now;
    p.sums.mark_all();
    p.hashed = 0;
    drain(p);
    send_payloads(p);
    // The main node asks again, on every join, for the payloads its holds wait for.
    for (const auto& [h, want] : wanted_) ask(p, h, {});
}

// A world of another board gets only this board's id: it never joins, so no change crosses either way.
void TreeSync::turn_away(Peer& p, uint64_t join, uint64_t board) {
    w_.report("sync: machine %u's world belongs to board %llx, not to this one; it is turned away", unsigned(p.machine.device()), (unsigned long long)board);
    FrameWriter f;
    f.begin(Msg::Welcome);
    f.w.u64(join);
    f.w.u64(config_.board);
    f.end();
    queue(p, f);
    drain(p);
}

// Its whole tree goes nearest first to where the machine looks, a new one at the middle of the board, and before all what it works with from the start: itself, its parts, what is in its view, such as its tool, and the topmost thing on its board.
void TreeSync::begin_board(Peer& p) {
    p.held.clear();
    p.board = std::make_unique<Board>();
    p.board->placed = s_.find_type(Reflect<WorldPlacement>::name);
    std::vector<Id> first{p.machine};
    for (Handle kid : w_.kids(p.machine)) {
        first.push_back(kid.id);
        if (const ViewState* view = w_.get<ViewState>(kid)) {
            p.board->looks_at = view->camera;
            for (Handle in_view : w_.kids(kid)) first.push_back(in_view.id);
        }
        if (!w_.has<machines::Board>(kid)) continue;
        if (const Id top = share::topmost(w_, kid.id)) first.push_back(top);
    }
    for (Id id : first) line_up(*p.board, id);
}

// By how far it is from where the machine looks; what has no place on the board comes first.
void TreeSync::line_up(Board& b, Id id) {
    const auto* at = b.placed != kNoType ? static_cast<const WorldPlacement*>(s_.get(id, b.placed)) : nullptr;
    const Vec3d& from = b.looks_at;
    const double away = at ? std::hypot(from.x - std::clamp(from.x, at->bmin.x, at->bmax.x), from.y - std::clamp(from.y, at->bmin.y, at->bmax.y)) : -1;
    b.nearest.emplace(away, id.v);
}

// The nearest of what the machine doesn't have yet, each after what it is in.
void TreeSync::write_piece(Peer& p, FrameWriter& f) {
    Board& b = *p.board;
    const auto write_nearest = [&] {
        for (size_t sent = 0; sent < config_.piece && !b.nearest.empty(); b.nearest.pop()) {
            const Id id(b.nearest.top().second);
            if (p.held.has(id) || !in_tree(p, id)) continue;
            sent += write_above(p, id, f, Turn::Board) + 1;
            write_entity(p, id, f, Turn::Board);
        }
    };
    // What the machine works with goes at once; which of the rest are nearest is known once all have been looked at.
    if (!b.looked) write_nearest();
    for (size_t n = 0; b.looked < kBuckets && n < kLookedAt * config_.piece; ++b.looked)
        index_.each(b.looked, w_, [&](Id id) {
            ++n;
            if (!p.held.has(id) && in_tree(p, id)) line_up(b, id);
        });
    if (b.looked < kBuckets) return;
    write_state(p, f);
    write_nearest();
    if (b.nearest.empty() && !share_->filling(p.machine)) p.board.reset();
}

// The end of a main-node step, with the next piece of a board once the one before has left with what it shows.
void TreeSync::write_end(Peer& p, FrameWriter& f, uint64_t step) {
    const bool board = p.board != nullptr;
    if (board && p.board->leaving.expired() && (p.payloads.empty() || p.payloads.back().turn != Turn::Board)) write_piece(p, f);
    f.begin(Msg::End);
    f.end();
    if (board && !p.board) write_joined(f, step);
}

void TreeSync::catch_up(Peer& p, FrameWriter& f, uint64_t since) {
    std::vector<std::pair<size_t, Id>> changed;
    changes_.changed_since(since, index_, w_, [&](Id id) { changed.emplace_back(depth(w_, id), id); });
    std::sort(changed.begin(), changed.end());
    for (const auto& [d, id] : changed) {
        if (in_tree(p, id)) {
            write_entity(p, id, f);
        } else if (p.held.has(id)) {
            write_destroy(f, id);
            p.held.set(id, false);
        }
    }
    // Every delete since its step goes, not only of what it still counts as held there: one sent on a link that died is lost.
    changes_.deleted_since(since, [&](Id id) {
        write_destroy(f, id);
        p.held.set(id, false);
    });
}

// New registry entries, and entries changed since the machine last heard, such as a field's delivery.
void TreeSync::send_types(Peer& p, FrameWriter& f) {
    if (p.types_sent == s_.type_count() && p.registry_seen == s_.registry_revision) return;
    for (TypeId t = 0; t < s_.type_count(); ++t) {
        const bool fresh = t >= p.types_sent, changed = s_.type(t).revision > p.registry_seen;
        if ((!fresh && !changed) || (s_.type(t).flags & kTypeDead)) continue;
        f.begin(Msg::TypeDef);
        write_typedef(s_, t, f.w, /*source=*/false);
        f.end();
    }
    p.types_sent = s_.type_count();
    p.registry_seen = s_.registry_revision;
}

void TreeSync::begin_step(Peer& p, FrameWriter& f, uint64_t step) {
    f.begin(Msg::Begin);
    f.w.u64(step);
    f.w.u64(p.applied);
    f.w.u64(p.saved);
    f.end();
    p.told_applied = p.applied;
    p.told_saved = p.saved;
}

// What follows is the main node's state: it read the machine's steps through read, and an element holding some back only through the step before them.
void TreeSync::write_state(Peer& p, FrameWriter& f) {
    std::vector<std::pair<Id, uint64_t>> through;
    for (const auto& [id, wt] : waiting_)
        if (wt.peer == p.machine.v && !wt.frames.empty()) through.emplace_back(Id(id), wt.frames.front().from - 1);
    p.untold = false;
    f.begin(Msg::State);
    f.w.u64(p.read);
    f.w.u32(uint32_t(through.size()));
    for (const auto& [id, at] : through) {
        f.w.id(id);
        f.w.u64(at);
    }
    f.end();
}

// The answer to this machine's own join; one to a join of its earlier run, which the link still carried, is not taken. Its steps are marked with the main node's run that numbers the steps they were made with: steps of an earlier run past the save it started from never happened, so none of the machine's changes counts as having seen them.
void TreeSync::on_welcome(Peer& p, Reader& r) {
    if (r.u64() != p.join) return;
    const uint64_t board = r.u64();
    if (!r.failed() && config_.board && board != config_.board) {
        other_board_ = board;
        w_.report("sync: this machine's world belongs to board %llx, but the main node has board %llx open; it is turned away, and no change crosses either way",
                  (unsigned long long)config_.board, (unsigned long long)board);
        return;
    }
    const uint64_t run = r.u64();
    r.u64();
    const uint64_t done = r.u64(), saved = r.u64();
    const Id element = r.id();
    const bool fresh = r.u8() != 0;
    const uint64_t read = r.u64(), began = r.u64();
    if (r.failed() || !element) return;
    config_.board = board;
    const uint64_t before = began ? began - 1 : 0;
    if (run != run_) {
        p.value_steps.clear();
        waiting_.clear();
        kept_.clear();
        p.applied = std::min(p.applied, before);
        step_seen_ = std::min(step_seen_, before);
    }
    if (run != marks_run_) {
        for (OutStep& o : outbox_) {
            o.applied = std::min(o.applied, before);
            cap_applied(o.body, before);
        }
        marks_run_ = run;
        persist_dirty_ = true;
    }
    run_ = run;
    if (p.machine != element) know_machine(element);
    s_.device = element.device();
    p.welcomed = true;
    p.read = read;
    p.resend_after = done;
    rebuild_own(done);
    trim_outbox(saved);
    coming_ = fresh ? std::make_unique<Coming>() : nullptr;
    caught_up_ = !fresh;
    p.hashed = 0;
    p.summary_at = 0;
    // What was asked for before this join is asked for again, and what only a full board names comes with it.
    ask_now_.clear();
    for (auto& [h, want] : wanted_) {
        want.at = fresh && !want.read ? clock_ : 0;
        want.wait = config_.timing.pull_wait;
        want.board = fresh;
        if (!want.at) ask_now_.push_back(h);
    }
}

// A registry entry from the main node: bound here by name and layout, its wire number mapped, older values converted.
void TreeSync::on_typedef(Reader& r) {
    TypeId wire;
    TypeDesc d = read_typedef(r, wire);
    if (r.failed() || (d.flags & (kTypeNoSync | kTypeDead))) return;
    const TypeId prev = s_.find_type(d.name);
    const TypeId got = s_.register_type(d);
    if (s_.type(got).flags & kTypeNoSync) {
        w_.report("sync: type %s is local here but synced on the main node; its values are not taken", d.name.c_str());
        return;
    }
    s_.adopt_deliveries(got, d);
    if (s_.to_wire(got) != wire) persist_dirty_ = true;
    s_.map_wire(got, wire);
    if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_values(prev, got))
        w_.report("sync: values of %s could not be converted to the main node's new layout", d.name.c_str());
    types_changed_ = true;
}

// The machine's tree is live: its changes go out.
void TreeSync::start(Peer& p) {
    each_element(s_, [&](Id id) {
        if (in_tree(p, id) && !p.structure.count(id.v)) p.held.set(id, true);
    });
    if (const NextId* next = s_.alive(p.machine) ? w_.get<NextId>(p.machine) : nullptr) s_.set_next_counter(s_.device, next->counter);
    p.joined = true;
    p.last_send = 0;
    p.sent_through = std::max(p.resend_after, p.read);
    send_outbox(p);
}

// The tree is the main node's copy with the machine's own pending changes on top: what it had before and a whole board didn't bring goes unless the machine moved it since, then the machine's pending steps go back on.
void TreeSync::on_joined(Peer& p, Reader& r) {
    const uint64_t step = r.u64();
    if (r.failed() || !p.welcomed) return;
    const std::unique_ptr<Coming> board = std::move(coming_);
    if (board) {
        for (uint64_t v : board->had)
            if (own_place(Id(v)) <= p.mark.of(Id(v)) && !waiting_.count(v)) {
                if (s_.alive(Id(v)) && in_tree(p, Id(v))) keep_place(Id(v), {}, true);
                else drop_hidden(Id(v));
            }
        delete_kept();
    }
    if (!p.joined) start(p);
    if (board) {
        replay_outbox(p.mark);
        write_cursor(p);
    }
    show_hidden();
    if (s_.alive(p.machine)) w_.emit(p.machine, BoardJoined{step});
}

// A main-node step: the machine's own changes it has done drop out first, and what was kept beside them applies; then its changes, or its state, each part not under one of the machine's own pending changes.
void TreeSync::apply_step(Peer& p, StepIn& s) {
    if (!p.welcomed) return;
    prune_own(s.applied);
    apply_kept();
    Mark mark;
    mark.read = s.applied;
    each_whole(std::span<const std::byte>(s.frames), [&](std::span<const std::byte> whole) {
        Reader r = body_of(whole);
        if (frame_kind(whole.data()) == Msg::State) return take_mark(r, mark);
        apply_main(p, s.step, mark.of(r.id()), mark.state, whole);
    });
    p.mark = std::move(mark);
    p.applied = s.step;
    // A place that would have closed a loop may be free by now, before what was above it goes.
    apply_kept();
    delete_kept();
    show_hidden();
    trim_outbox(s.saved);
    w_.set_board_step(s.step);
    if (coming_) {
        std::unordered_set<uint64_t>& had = coming_->had;
        if (!std::exchange(coming_->began, true)) {
            const auto add = [&](Id id) {
                if (own_place(id) <= p.mark.of(id)) had.insert(id.v);
            };
            each_element(s_, [&](Id id) {
                if (in_tree(p, id)) add(id);
            });
            for (const auto& [v, h] : hidden_) add(Id(v));
        }
        each_batch_frame(s.frames, [&](size_t, size_t, Msg kind, Reader& fr) {
            if (kind == Msg::Create) had.erase(fr.id().v);
        });
    }
    write_cursor(p);
}

// How far this machine's world is: with part of a board from nowhere, so that it gets all of it if it opens again, and any entity it lacks may still come.
void TreeSync::write_cursor(Peer& p) {
    if (!s_.alive(p.machine)) return;
    SyncCursor cursor{coming_ ? 0 : run_, p.applied};
    if (coming_ || waiting_.size() > kListedHeld) {
        cursor.held_last[0] = ~uint64_t(0);
    } else {
        std::vector<uint64_t> held;
        for (const auto& [v, wt] : waiting_)
            if (!s_.alive(Id(v))) held.push_back(Id(v).counter());
        set_held(cursor, std::move(held));
    }
    w_.set(p.machine, cursor);
}

// The main node said how far it read this machine's changes: every one through there is decided and no longer pending, an earlier one still held or not, and what was kept beside those applies.
void TreeSync::take_mark(Reader& r, Mark& mark) {
    mark = {};
    read_mark(r, mark.read, mark.through);
    mark.state = true;
    if (r.failed()) return;
    for (auto it = own_.begin(); it != own_.end();) {
        Own& o = it->second;
        const uint64_t through = mark.of(Id(it->first));
        if (o.structure <= through) o.structure = 0;
        std::erase_if(o.values, [&](const auto& v) { return v.second <= through; });
        if (!o.structure && o.values.empty()) it = own_.erase(it);
        else ++it;
    }
    apply_kept();
}

// One frame from the main node; one naming a pushed payload not here waits for it, with the element's later frames, and one placed under a waiting element waits with it.
void TreeSync::apply_main(Peer& p, uint64_t step, uint64_t through, bool state, std::span<const std::byte> whole) {
    const Msg kind = frame_kind(whole.data());
    if (!is_change(kind)) return;
    Reader r = body_of(whole);
    const Id id = Reader(r).id();
    auto found = releasing_ ? waiting_.end() : waiting_.find(id.v);
    // A delete ends what waited.
    if (kind == Msg::Destroy && found != waiting_.end()) {
        waiting_.erase(found);
        found = waiting_.end();
    } else if (found == waiting_.end() && kind != Msg::Destroy && !releasing_) {
        std::vector<Hash128> missing;
        missing_in(kind, r, missing);
        Id under;
        if (kind == Msg::Create || kind == Msg::Parent) {
            Reader pr = r;
            pr.id();
            under = pr.id();
        }
        if (!missing.empty() || made_by_hold(under, p.machine.v)) {
            Waiting& wt = waiting_[id.v];
            wt.peer = p.machine.v;
            wt.since = w_.step_number();
            found = waiting_.find(id.v);
        }
    }
    if (found != waiting_.end()) return hold(found->second, step, through, state, whole);
    switch (kind) {
    case Msg::Create: take_element(p, r, step, through, state); return;
    case Msg::Destroy:
        keep_place(id, {}, true);
        return;
    case Msg::Parent: {
        r.id();
        const Id parent = r.id();
        const auto hid = hidden_.find(id.v);
        if (r.failed() || (!s_.alive(id) && hid == hidden_.end())) return;
        const bool mine = own_place(id) > through;
        drop_kept_place(id, mine);
        if (mine) {
            if (!state) keep_place(id, parent, false);
            return;
        }
        if (hid == hidden_.end()) return take_place(id, parent);
        hid->second.parent = parent;
        show(id);
        return;
    }
    case Msg::Set:
    case Msg::Remove: {
        r.id();
        const TypeId wire = r.u32();
        const TypeId t = s_.from_wire(wire);
        const bool hidden = !s_.alive(id) && hidden_.count(id.v);
        if (r.failed() || (!s_.alive(id) && !hidden) || t >= s_.type_count()) return;
        std::vector<std::byte> value;
        if (kind == Msg::Set && !unpack_value(r, s_.meta[t].size, value)) return refuse(p, "a value that does not unpack");
        if (own_value(id, wire) > through) {
            if (!state) keep_value(id, wire, kind == Msg::Set ? &value : nullptr);
            return;
        }
        if (kind == Msg::Set && !p.value_steps.state(id, t, step)) return;
        if (hidden) keep_hidden(id, wire, kind == Msg::Set ? &value : nullptr);
        else if (kind == Msg::Remove) s_.remove(id, t);
        else put_value(id, t, value);
        return;
    }
    default: return;
    }
}

// The main node's whole element: its place unless the machine moved, made or deleted it since, each component unless the machine changed it since; under a place the tree does not hold, it is kept hidden.
void TreeSync::take_element(Peer& p, Reader r, uint64_t step, uint64_t through, bool state) {
    const Id id = r.id(), parent = r.id();
    const uint32_t n = r.u32();
    if (r.failed() || !id.counter()) return;
    const bool mine = own_place(id) > through;
    drop_kept_place(id, mine);
    if (const auto hid = hidden_.find(id.v); hid != hidden_.end() && !mine) hid->second.parent = parent;
    show(id);
    if (!s_.alive(id) && !hidden_.count(id.v)) {
        if (mine) return;
        if (parent && !takes_children(parent)) hidden_[id.v].parent = parent;
        else s_.create_with_id(id, parent);
    } else if (s_.alive(id)) {
        if (!mine) take_place(id, parent);
        else if (!state) keep_place(id, parent, false);
    }
    const bool shown = s_.alive(id);
    if (shown) p.held.set(id, true);
    else hidden_[id.v].held = true;
    std::vector<TypeId> present;
    std::vector<std::byte> value;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        const TypeId wire = r.u32();
        const TypeId t = s_.from_wire(wire);
        if (t >= s_.type_count()) {
            r.bytes();
            continue;
        }
        if (!unpack_value(r, s_.meta[t].size, value)) {
            if (r.failed()) break;
            continue;
        }
        present.push_back(wire);
        if (own_value(id, wire) > through) {
            if (!state) keep_value(id, wire, &value);
            continue;
        }
        if (!p.value_steps.state(id, t, step)) continue;
        if (shown) put_value(id, t, value);
        else keep_hidden(id, wire, &value);
    }
    // What the main node's element no longer has goes, unless the machine changed it since.
    auto gone = [&](TypeId wire) {
        if (std::find(present.begin(), present.end(), wire) != present.end()) return false;
        if (own_value(id, wire) <= through) return true;
        if (!state) keep_value(id, wire, nullptr);
        return false;
    };
    if (!shown) {
        std::vector<TypeId> extra;
        for (const auto& [wire, v] : hidden_[id.v].values)
            if (gone(wire)) extra.push_back(wire);
        for (TypeId wire : extra) keep_hidden(id, wire, nullptr);
        return;
    }
    std::vector<TypeId> extra;
    each_component(w_, id, [&](TypeId t, const void*, size_t) {
        if (s_.type(t).next_version == kNoType && gone(s_.to_wire(t))) extra.push_back(t);
    });
    for (TypeId t : extra) s_.remove(id, t);
    show(id);
}

// The main node's place for an element the machine did not move: one the tree does not hold hides it, and one that would close a loop with the machine's own pending moves waits beside until those are done.
void TreeSync::take_place(Id id, Id parent) {
    if (!parent) return;
    if (!takes_children(parent)) hide(id, parent);
    else if (!s_.set_parent(id, parent)) keep_place(id, parent, false);
}

void TreeSync::destroy_tree(Id id) {
    std::vector<Id> below{id}, waits;
    for (size_t i = 0; i < below.size(); ++i)
        for (Handle kid : w_.kids(below[i])) (waiting_.count(kid.id.v) ? waits : below).push_back(kid.id);
    // One whose changes wait for payloads is hidden instead, so those changes still decide where it goes.
    for (Id kid : waits) hide(kid, s_.parent(kid));
    for (auto it = below.rbegin(); it != below.rend(); ++it) {
        main_->held.set(*it, false);
        main_->value_steps.forget(*it);
        s_.destroy(*it);
        drop_hidden_under(*it);
    }
}

// Where an entity stands, or stood when it was hidden.
Id TreeSync::place_of(Id id) const {
    const auto hid = hidden_.find(id.v);
    return hid == hidden_.end() ? s_.parent(id) : hid->second.parent;
}

// What has something under it whose place is the machine's own pending change; hidden entities can name each other round a loop.
std::unordered_set<uint64_t> TreeSync::above_own() const {
    std::unordered_set<uint64_t> above;
    for (const auto& [v, o] : own_)
        if (o.structure)
            for (Id up = place_of(Id(v)); up && above.insert(up.v).second;) up = place_of(up);
    return above;
}

void TreeSync::keep_place(Id id, Id place, bool gone) {
    Kept& k = kept_[id.v];
    k.place = gone ? std::nullopt : std::optional<Id>(place);
    k.gone = gone;
}

// The main node has the entity, somewhere: what was kept of its delete, and of its place unless the machine changed that itself, is older.
void TreeSync::drop_kept_place(Id id, bool mine) {
    const auto k = kept_.find(id.v);
    if (k == kept_.end()) return;
    k->second.gone = false;
    if (!mine) k->second.place.reset();
}

void TreeSync::keep_value(Id id, TypeId wire, const std::vector<std::byte>* value) {
    Kept& k = kept_[id.v];
    std::optional<std::vector<std::byte>> v = value ? std::optional<std::vector<std::byte>>(*value) : std::nullopt;
    for (auto& [w, had] : k.values)
        if (w == wire) {
            had = std::move(v);
            return;
        }
    k.values.emplace_back(wire, std::move(v));
}

// The main node's changes kept beside the machine's own apply once those are done or refused: places first, again while one went in that another may wait for.
void TreeSync::apply_kept() {
    for (bool again = true; again;) {
        again = false;
        for (auto& [v, k] : kept_) {
            const Id id(v);
            if (!k.place || own_place(id)) continue;
            if (const auto hid = hidden_.find(v); hid != hidden_.end() && *k.place) {
                hid->second.parent = *k.place;
                show(id);
            } else if (s_.alive(id) && *k.place && s_.parent(id) != *k.place) {
                if (!takes_children(*k.place)) hide(id, *k.place);
                else if (!s_.set_parent(id, *k.place)) continue;
            }
            k.place.reset();
            again = true;
        }
    }
    for (auto it = kept_.begin(); it != kept_.end();) {
        const Id id(it->first);
        Kept& k = it->second;
        std::erase_if(k.values, [&](const auto& v) {
            if (own_value(id, v.first)) return false;
            const TypeId t = s_.from_wire(v.first);
            if (s_.alive(id) && t < s_.type_count()) {
                if (v.second) put_value(id, t, *v.second);
                else s_.remove(id, t);
            } else if (hidden_.count(id.v)) {
                keep_hidden(id, v.first, v.second ? &*v.second : nullptr);
            }
            return true;
        });
        if (!k.place && !k.gone && k.values.empty()) it = kept_.erase(it);
        else ++it;
    }
}

// The main node's deletes, each with what is under it, last of a step, so what it moved out of a deleted entity stays; one waits while the machine's own pending changes are on it or place anything under it.
void TreeSync::delete_kept() {
    const bool any = std::any_of(kept_.begin(), kept_.end(), [](const auto& k) { return k.second.gone; });
    const std::unordered_set<uint64_t> above = any ? above_own() : std::unordered_set<uint64_t>();
    for (auto it = kept_.begin(); it != kept_.end();) {
        const Id id(it->first);
        Kept& k = it->second;
        if (k.gone && !own_place(id) && !above.count(id.v)) {
            drop_hidden(id);
            drop_hidden_under(id);
            if (s_.alive(id)) destroy_tree(id);
            k.gone = false;
        }
        if (!k.place && !k.gone && k.values.empty()) it = kept_.erase(it);
        else ++it;
    }
}

// An element of the main node's copy whose place the tree does not hold leaves the tree with what is under it, its components kept, until the place is back.
void TreeSync::hide(Id id, Id parent) {
    std::vector<Id> below{id};
    for (size_t i = 0; i < below.size(); ++i)
        for (Handle kid : w_.kids(below[i])) below.push_back(kid.id);
    for (auto it = below.rbegin(); it != below.rend(); ++it) {
        Hidden& h = hidden_[it->v];
        unpin(h);
        h.parent = *it == id ? parent : s_.parent(*it);
        h.held = main_->held.has(*it);
        each_component(w_, *it, [&](TypeId t, const void* v, size_t size) {
            const auto* bytes = static_cast<const std::byte*>(v);
            pin(s_.type(t), v, 1);
            h.values.emplace_back(s_.to_wire(t), std::vector<std::byte>(bytes, bytes + size));
        });
        main_->held.set(*it, false);
        main_->value_steps.forget(*it);
        s_.destroy(*it);
    }
}

// The entity as this machine has it, in its tree or hidden, but for what LiveSync carries, which a check may bring first; 0 when it has none.
uint64_t TreeSync::hash_kept(Id id) {
    const bool shown = s_.alive(id);
    const auto hid = hidden_.find(id.v);
    if (!shown && hid == hidden_.end()) return 0;
    const auto each = [&](auto&& f) {
        if (shown) return each_component(w_, id, f);
        for (const auto& [wire, value] : hid->second.values) f(s_.from_wire(wire), value.data(), value.size());
    };
    std::optional<LiveSync> live;
    each([&](TypeId t, const void* v, size_t) {
        if (t == w_.type<LiveSync>()) std::memcpy(&live.emplace(), v, sizeof(LiveSync));
    });
    const Id parent = shown ? s_.parent(id) : hid->second.parent;
    uint64_t sum = content_hash(&parent, sizeof(parent)).lo;
    each([&](TypeId t, const void* v, size_t size) {
        if (!live || !live_type(s_, lists_.get(w_, live->types), t)) sum += content_hash(v, size).lo * (2 * uint64_t(t) + 1);
    });
    return sum;
}

void TreeSync::keep_hidden(Id id, TypeId wire, const std::vector<std::byte>* value) {
    const auto hid = hidden_.find(id.v);
    const TypeId t = s_.from_wire(wire);
    if (hid == hidden_.end() || t >= s_.type_count()) return;
    auto& values = hid->second.values;
    for (auto at = values.begin(); at != values.end(); ++at)
        if (at->first == wire) {
            pin(s_.type(t), at->second.data(), -1);
            values.erase(at);
            break;
        }
    if (!value) return;
    pin(s_.type(t), value->data(), 1);
    values.emplace_back(wire, *value);
}

// A hidden element whose place is in the tree comes back, then what was hidden under it.
void TreeSync::show(Id id) {
    if (hidden_.empty()) return;
    if (const auto hid = hidden_.find(id.v); hid != hidden_.end()) {
        if (s_.alive(id) || (hid->second.parent && !takes_children(hid->second.parent))) return;
        Hidden h = std::move(hid->second);
        hidden_.erase(hid);
        if (s_.create_with_id(id, h.parent)) {
            main_->held.set(id, h.held);
            for (const auto& [wire, value] : h.values)
                if (const TypeId t = s_.from_wire(wire); t < s_.type_count()) put_value(id, t, value);
        }
        unpin(h);
    }
    if (!s_.alive(id)) return;
    std::vector<Id> kids;
    for (const auto& [v, h] : hidden_)
        if (h.parent == id) kids.push_back(Id(v));
    for (Id kid : kids) show(kid);
}

// Once a place is back what was hidden under it shows; once the machine's delete of it is decided and it did not come back, what was hidden under it goes.
void TreeSync::show_hidden() {
    if (hidden_.empty()) return;
    const std::unordered_set<uint64_t> above = above_own();
    std::vector<Id> ready, gone;
    for (const auto& [v, h] : hidden_) {
        if (!h.parent || takes_children(h.parent)) ready.push_back(Id(v));
        else if (!hidden_.count(h.parent.v) && !own_place(h.parent) && !waiting_.count(h.parent.v) && !above.count(v)) gone.push_back(Id(v));
    }
    for (Id id : ready) show(id);
    for (Id id : gone) drop_hidden(id);
}

// The main node deleted a hidden element: its copy goes, with what was hidden under it.
void TreeSync::drop_hidden(Id id) {
    const auto hid = hidden_.find(id.v);
    if (hid == hidden_.end()) return;
    unpin(hid->second);
    hidden_.erase(hid);
    main_->held.set(id, false);
    main_->value_steps.forget(id);
    drop_hidden_under(id);
}

void TreeSync::drop_hidden_under(Id id) {
    if (hidden_.empty()) return;
    std::vector<Id> kids;
    for (const auto& [v, h] : hidden_)
        if (h.parent == id) kids.push_back(Id(v));
    for (Id kid : kids) drop_hidden(kid);
}

// A hidden copy keeps the payloads it names, so the element comes back with its bytes.
void TreeSync::pin(const TypeInfo& t, const void* value, int delta) {
    for_each_payload(t, value, [&](Hash128 h, Delivery) {
        uint32_t& n = pins_[h];
        n = delta > 0 ? n + 1 : n ? n - 1 : 0;
        w_.payloads().pin(h, n > 0);
        if (!n) pins_.erase(h);
    });
}

void TreeSync::unpin(Hidden& h) {
    for (const auto& [wire, value] : h.values)
        if (const TypeId t = s_.from_wire(wire); t < s_.type_count()) pin(s_.type(t), value.data(), -1);
    h.values.clear();
}

// The main node: a machine's step is read once, in order; each change is taken, refused or held, and the step counts as handled.
void TreeSync::read_step(Peer& p, StepIn& s) {
    if (!p.joined || s.step <= p.read) return;
    const uint64_t now = w_.step_number();
    const uint64_t latest = now ? now - 1 : 0;
    uint64_t applied = std::min(s.applied, latest);
    // A resent step stands for every step since the last one read; a frame held from it is from the first of those at the earliest.
    hold_from_ = p.read + 1;
    std::vector<std::pair<Id, uint64_t>> deletes;
    each_whole(std::span<const std::byte>(s.frames), [&](std::span<const std::byte> whole) {
        const Msg kind = frame_kind(whole.data());
        Reader r = body_of(whole);
        // Every id of the machine's it reads, made here or not, is numbered past, so the machine back without its world never makes it again.
        if (is_change(kind))
            if (const Id id = Reader(r).id(); id.counter() && id.device() == p.machine.device()) s_.set_next_counter(id.device(), id.counter() + 1);
        if (kind != Msg::Destroy && !deletes.empty()) take_deletes(p, s.step, deletes);
        if (kind == Msg::Applied) {
            const uint64_t a = r.u64();
            if (!r.failed()) applied = std::min(a, latest);
        } else if (kind == Msg::Destroy) {
            deletes.emplace_back(r.id(), applied);
        } else {
            take(p, s.step, applied, whole);
        }
    });
    if (!deletes.empty()) take_deletes(p, s.step, deletes);
    hold_from_ = 0;
    p.read = s.step;
    update_done(p);
}

void TreeSync::judged(Peer& p, uint64_t step, uint64_t applied, Msg kind, Id id, Judged::Why why, Id place, TypeId type, Id overlap, uint64_t at) {
    if (!on_judged) return;
    Judged j;
    j.machine = p.machine;
    j.step = step;
    j.applied = applied;
    j.kind = kind;
    j.id = id;
    j.place = place;
    j.type = type;
    j.why = why;
    j.overlap = overlap;
    j.overlap_step = at;
    on_judged(j);
}

// A refused change is answered with the main node's state of its entity, and of everything under it now for a delete.
void TreeSync::answer(Peer& p, Id id, bool subtree) {
    std::vector<Id> below{id};
    for (size_t i = 0; i < below.size(); ++i) {
        p.answers.insert(below[i].v);
        if (!subtree) return;
        for (Handle kid : w_.kids(below[i])) below.push_back(kid.id);
    }
}

// One change of a machine's, judged against the main node's own: refused only where it overlaps a main-node change made after the main-node step it was made with.
void TreeSync::take(Peer& p, uint64_t step, uint64_t applied, std::span<const std::byte> whole) {
    const Msg kind = frame_kind(whole.data());
    Reader r = body_of(whole);
    const Id id = Reader(r).id();
    if (!id.counter()) return refuse(p, "an element id with no number");
    if (const auto found = waiting_.find(id.v); !releasing_ && found != waiting_.end() && found->second.peer == p.machine.v)
        return hold(found->second, step, applied, false, whole);
    switch (kind) {
    case Msg::Create: return take_create(p, step, applied, id, whole);
    case Msg::Parent: {
        r.id();
        const Id parent = r.id();
        if (r.failed()) return refuse(p, "a change that does not read whole");
        if (!s_.alive(id)) {
            judged(p, step, applied, kind, id, Judged::Why::Gone, parent);
            return answer(p, id, false);
        }
        if (!in_tree(p, id) || id == p.machine || (s_.alive(parent) && !in_tree(p, parent)))
            return (void)w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
        if (!s_.alive(parent)) {
            if (!releasing_ && made_by_hold(parent, p.machine.v)) {
                Waiting& wt = waiting_[id.v];
                wt.peer = p.machine.v;
                wt.since = w_.step_number();
                return hold(wt, step, applied, false, whole);
            }
            judged(p, step, applied, kind, id, Judged::Why::PlaceGone, parent);
            return answer(p, id, false);
        }
        return take_move(p, step, applied, id, parent);
    }
    case Msg::Set:
    case Msg::Remove: {
        r.id();
        const TypeId t = s_.from_wire(r.u32());
        if (r.failed()) return refuse(p, "a change that does not read whole");
        if (!s_.alive(id)) {
            judged(p, step, applied, kind, id, Judged::Why::Gone, {}, t);
            return answer(p, id, false);
        }
        if (!in_tree(p, id))
            return (void)w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
        if (t >= s_.type_count()) return refuse(p, "a value of a component not on this board");
        if (kind == Msg::Remove) return take_value(p, step, applied, id, t, nullptr);
        std::vector<std::byte> value;
        if (!unpack_value(r, s_.meta[t].size, value)) return refuse(p, "a value that does not unpack");
        std::vector<Hash128> missing;
        missing_in(kind, body_of(whole), missing);
        if (!missing.empty() && !releasing_) {
            Waiting& wt = waiting_[id.v];
            wt.peer = p.machine.v;
            wt.since = w_.step_number();
            return hold(wt, step, applied, false, whole);
        }
        return take_value(p, step, applied, id, t, &value);
    }
    default: return;
    }
}

void TreeSync::take_create(Peer& p, uint64_t step, uint64_t applied, Id id, std::span<const std::byte> whole) {
    Reader r = body_of(whole);
    Reader all = r;
    skip_element(all);
    if (all.failed()) return refuse(p, "a change that does not read whole");
    const Reader frame = r;
    r.id();
    const Id parent = r.id();
    const uint32_t n = r.u32();
    std::vector<Hash128> missing;
    missing_in(Msg::Create, frame, missing);
    // Frames a hold lets go are taken as they are: it waited for what they need.
    const bool after = !releasing_ && made_by_hold(parent, p.machine.v);
    if (releasing_) missing.clear();
    auto wait = [&] {
        Waiting& wt = waiting_[id.v];
        wt.peer = p.machine.v;
        wt.since = w_.step_number();
        hold(wt, step, applied, false, whole);
    };
    if (!s_.alive(id)) {
        if (id == p.machine || id.device() != p.machine.device() || (s_.alive(parent) && !in_tree(p, parent)))
            return (void)w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
        // Deletes stick: an element the main node saw deleted is not made again, and the machine is told it is deleted.
        if (seen_deleted(p, id)) {
            w_.report("sync: machine %u made again %llx, which was deleted; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
            judged(p, step, applied, Msg::Create, id, Judged::Why::MadeAgain, parent);
            return answer(p, id, false);
        }
        if (!missing.empty() || after) return wait();
        if (!s_.alive(parent)) {
            changes_.deleted(id, w_.step_number());
            judged(p, step, applied, Msg::Create, id, Judged::Why::PlaceGone, parent);
            return answer(p, id, false);
        }
        Reader make = frame;
        apply_element(w_, make, false);
        p.held.set(id, true);
        return judged(p, step, applied, Msg::Create, id, Judged::Why::Taken, parent);
    }
    // The machine's copy of an element the main node has: its place and each component are judged on their own.
    if (!in_tree(p, id) || (id == p.machine && parent) || (id != p.machine && s_.alive(parent) && !in_tree(p, parent)))
        return (void)w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
    if (!missing.empty() || after) return wait();
    if (id != p.machine && s_.parent(id) != parent) {
        if (s_.alive(parent)) take_move(p, step, applied, id, parent);
        else {
            judged(p, step, applied, Msg::Parent, id, Judged::Why::PlaceGone, parent);
            answer(p, id, false);
        }
    }
    std::vector<TypeId> present;
    std::vector<std::byte> value;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        const TypeId t = s_.from_wire(r.u32());
        if (t >= s_.type_count()) {
            r.bytes();
            refuse(p, "a value of a component not on this board");
            continue;
        }
        if (!unpack_value(r, s_.meta[t].size, value)) {
            if (!r.failed()) refuse(p, "a value that does not unpack");
            continue;
        }
        present.push_back(t);
        take_value(p, step, applied, id, t, &value);
    }
    std::vector<TypeId> extra;
    each_component(w_, id, [&](TypeId t, const void*, size_t) {
        if (std::find(present.begin(), present.end(), t) == present.end()) extra.push_back(t);
    });
    for (TypeId t : extra) take_value(p, step, applied, id, t, nullptr);
}

void TreeSync::take_move(Peer& p, uint64_t step, uint64_t applied, Id id, Id parent) {
    if (const uint64_t at = place_step(id); at > applied) {
        judged(p, step, applied, Msg::Parent, id, Judged::Why::Tie, parent, kNoType, id, at);
        return answer(p, id, false);
    }
    if (s_.parent(id) != parent && !s_.set_parent(id, parent)) {
        judged(p, step, applied, Msg::Parent, id, Judged::Why::Loop, parent);
        return answer(p, id, false);
    }
    // Made before the machine had another iPad's move of it: this one counts, and what the machine kept of the other goes.
    if (share_->brought(id, kNoType) > applied) answer(p, id, false);
    judged(p, step, applied, Msg::Parent, id, Judged::Why::Taken, parent);
}

void TreeSync::take_value(Peer& p, uint64_t step, uint64_t applied, Id id, TypeId t, const std::vector<std::byte>* value) {
    const Msg kind = value ? Msg::Set : Msg::Remove;
    if (const uint64_t at = value_step(id, t); at > applied) {
        judged(p, step, applied, kind, id, Judged::Why::Tie, {}, t, id, at);
        return answer(p, id, false);
    }
    // Made before the machine had another iPad's change to it: what it changed itself goes on top, and it is told what came of both.
    std::vector<std::byte> merged;
    bool changed = true;
    if (share_->brought(id, t) > applied) {
        answer(p, id, false);
        if (value) merged = *value;
        changed = share_->merge(id, t, applied, value ? &merged : nullptr);
        if (value) value = &merged;
    }
    if (changed && value) {
        if (p.value_steps.state(id, t, step)) put_value(id, t, *value);
    } else if (changed && (!live_policy(id) || p.value_steps.live(id, t, step))) {
        // A live value older than its removal that comes after it does not bring it back.
        s_.remove(id, t);
    }
    judged(p, step, applied, kind, id, Judged::Why::Taken, {}, t);
}

// A step's deletes of an entity and of entities under it are one delete of that entity, refused if the main node made something under it, or moved it there, after the step's main-node step and the machine did not delete that itself; taken, its whole subtree goes, deepest first.
void TreeSync::take_deletes(Peer& p, uint64_t step, std::vector<std::pair<Id, uint64_t>>& deletes) {
    std::unordered_map<uint64_t, uint64_t> asked;
    for (const auto& [id, applied] : deletes) {
        if (!id.counter()) {
            refuse(p, "an element id with no number");
            continue;
        }
        // One made and deleted while its payloads were awaited never shows here.
        if (const auto found = waiting_.find(id.v); !s_.alive(id) && found != waiting_.end() && found->second.peer == p.machine.v) {
            waiting_.erase(found);
            changes_.deleted(id, w_.step_number());
            judged(p, step, applied, Msg::Destroy, id, Judged::Why::Taken);
            continue;
        }
        if (!s_.alive(id)) {
            if (id.device() == p.machine.device() && !changes_.was_deleted(id)) changes_.deleted(id, w_.step_number());
            judged(p, step, applied, Msg::Destroy, id, Judged::Why::Taken);
            continue;
        }
        if (!in_tree(p, id) || id == p.machine) {
            w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
            continue;
        }
        asked[id.v] = applied;
    }
    deletes.clear();
    for (const auto& [v, applied] : asked) {
        bool top = true;
        for (Id up = w_.parent(Id(v)); up && top; up = w_.parent(up)) top = !asked.count(up.v);
        if (!top) continue;
        const Id id(v);
        std::vector<Id> subtree{id};
        Id overlap;
        uint64_t at = 0;
        for (size_t i = 0; i < subtree.size(); ++i) {
            if (const uint64_t s = place_step(subtree[i]); !asked.count(subtree[i].v) && s > applied && s > at) {
                at = s;
                overlap = subtree[i];
            }
            for (Handle kid : w_.kids(subtree[i])) subtree.push_back(kid.id);
        }
        std::vector<Id> members;
        for (Id e : subtree)
            if (asked.count(e.v)) members.push_back(e);
        if (overlap) {
            for (Id e : members) judged(p, step, applied, Msg::Destroy, e, Judged::Why::Tie, id, kNoType, overlap, at);
            answer(p, id, true);
            continue;
        }
        for (Id e : members) judged(p, step, applied, Msg::Destroy, e, Judged::Why::Taken, id);
        // What another iPad put under it meanwhile goes too, and the machine is told.
        for (Id e : subtree)
            if (!asked.count(e.v)) answer(p, e, false);
        for (auto it = subtree.rbegin(); it != subtree.rend(); ++it) {
            waiting_.erase(it->v);
            p.held.set(*it, false);
            p.value_steps.forget(*it);
            s_.destroy(*it);
        }
    }
}

// The answers to refused changes go in the main node's next step, after its own changes, as its state.
void TreeSync::write_answers(Peer& p, FrameWriter& f) {
    if (p.answers.empty()) return;
    write_state(p, f);
    // An answer is part of this step, so a machine catching up past a lost link gets it too.
    const uint64_t now = w_.step_number();
    std::vector<std::pair<size_t, Id>> order;
    for (uint64_t v : p.answers) {
        const Id id(v);
        if (!in_tree(p, id)) {
            write_destroy(f, id);
            p.held.set(id, false);
            if (!s_.alive(id)) changes_.deleted(id, now);
            continue;
        }
        order.emplace_back(depth(w_, id), id);
    }
    std::sort(order.begin(), order.end());
    for (const auto& [d, e] : order) {
        write_entity(p, e, f);
        changes_.changed(e, now);
    }
    p.answers.clear();
}

// A machine no longer has bytes its changes name: those changes are refused, and a held create with them never shows.
void TreeSync::on_payload_gone(Peer& p, Hash128 h) {
    if (!config_.main) return;
    auto type_of = [&](const HeldFrame& f) {
        const Msg kind = frame_kind(f.bytes.data());
        if (kind != Msg::Set && kind != Msg::Remove) return kNoType;
        Reader r = body_of(f.bytes);
        r.id();
        return s_.from_wire(r.u32());
    };
    std::vector<uint64_t> done;
    for (auto& [v, wt] : waiting_) {
        if (wt.peer != p.machine.v) continue;
        const Id id(v);
        bool create_gone = false;
        const size_t had = wt.frames.size();
        std::erase_if(wt.frames, [&](const HeldFrame& f) {
            const Msg kind = frame_kind(f.bytes.data());
            if (!names(kind, body_of(f.bytes), h)) return false;
            judged(p, f.step, f.applied, kind, id, Judged::Why::BytesGone, {}, type_of(f));
            if (kind == Msg::Create && !s_.alive(id)) create_gone = true;
            return true;
        });
        if (wt.frames.size() == had) continue;
        if (create_gone) {
            for (const HeldFrame& f : wt.frames) judged(p, f.step, f.applied, frame_kind(f.bytes.data()), id, Judged::Why::Gone, {}, type_of(f));
            wt.frames.clear();
            changes_.deleted(id, w_.step_number());
        }
        answer(p, id, false);
        count_missing(v, wt);
        if (wt.frames.empty()) done.push_back(v);
    }
    for (uint64_t v : done) waiting_.erase(v);
    update_done(p);
}

void TreeSync::drop_holds(Peer& p) {
    std::erase_if(waiting_, [&](const auto& e) { return e.second.peer == p.machine.v; });
}

// The machine's steps done: every one read, except from the first whose change is still held; saved with the forest with the ids it holds back.
void TreeSync::update_done(Peer& p) {
    p.untold = true;
    uint64_t done = p.read;
    std::vector<uint64_t> held;
    for (const auto& [v, wt] : waiting_) {
        if (wt.peer != p.machine.v || wt.frames.empty()) continue;
        done = std::min(done, wt.frames.front().from - 1);
        const Id id(v);
        if (!s_.alive(id) && id.device() == p.machine.device()) held.push_back(id.counter());
    }
    if (done != p.applied) {
        p.applied = done;
        p.applied_at.emplace_back(w_.step_number(), done);
    }
    if (!s_.alive(p.machine)) return;
    SyncCursor cursor{p.session, done};
    set_held(cursor, std::move(held));
    const SyncCursor* had = w_.get<SyncCursor>(p.machine);
    if (!had || *had != cursor) w_.set(p.machine, cursor);
}

// Each iPad's changes reach the others' trees before the next one's are judged, so of two at the same moment the last to arrive counts.
void TreeSync::share_changes() {
    if (share_) share_->keep_up();
}

// Main-node changes to the machines' trees, stamped with their step as they are made, so a machine's change made before it had them is refused; saved with the forest in that step. What a returning machine catches up on is noted here too, also of a step that isn't sent.
void TreeSync::stamp_main() { stamp(w_.step_changes(), w_.step_ops()); }

void TreeSync::stamp(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    const uint64_t now = w_.step_number();
    std::vector<std::pair<Id, TypeId>> marks;
    for (; stamped_ops_ < ops.size(); ++stamped_ops_) {
        const LoggedOp& o = ops[stamped_ops_];
        const Op op = o.op.op;
        if (op == Op::Create) index_.add(o.op.id);
        if (op == Op::Destroy) changes_.deleted(o.op.id, now);
        else changes_.changed(o.op.id, now);
        if (o.author.agent == kSyncAgent) continue;
        if (op == Op::Create || op == Op::Parent) marks.emplace_back(o.op.id, kNoType);
        else if ((op == Op::Add || op == Op::Remove) && o.op.type < s_.type_count() && synced(s_, o.op.type)) marks.emplace_back(o.op.id, o.op.type);
    }
    for (; stamped_changes_ < changes.size(); ++stamped_changes_) {
        const Change& c = changes[stamped_changes_];
        changes_.changed(c.id, now);
        if (c.author.agent != kSyncAgent && c.type < s_.type_count() && synced(s_, c.type)) marks.emplace_back(c.id, c.type);
    }
    for (const auto& [id, t] : marks) stamp_one(id, t, now);
}

void TreeSync::stamp_one(Id id, TypeId t, uint64_t now) {
    if (!s_.alive(id)) return;
    const Id root = machines::machine_of(w_, id);
    if (root == kMainMachine || !w_.has<MachineKey>(root)) return;
    MainChanges m;
    if (const MainChanges* had = w_.get<MainChanges>(id)) m = *had;
    if (t == kNoType) {
        if (m.place == now) return;
        m.place = now;
    } else {
        size_t at = kMainSlots, oldest = 0;
        for (size_t i = 0; i < kMainSlots; ++i) {
            if (m.steps[i] && m.types[i] == t) at = i;
            if (m.steps[i] < m.steps[oldest]) oldest = i;
        }
        if (at == kMainSlots) {
            at = oldest;
            m.rest = std::max(m.rest, m.steps[at]);
            m.types[at] = uint32_t(t);
        } else if (m.steps[at] == now) {
            return;
        }
        m.steps[at] = now;
    }
    w_.set(id, m);
}

// A value in its latest layout; one that crosses only while asked for is taken by the main node alone, while something asks. Bytes it names that are gone from here, as with a machine's earlier world, are asked for.
void TreeSync::put_value(Id id, TypeId t, const std::vector<std::byte>& value) {
    if (!synced(s_, t) && !(config_.main && asked(id, t))) return;
    std::vector<std::byte> buf;
    const void* data = value.data();
    const TypeId to = upgrade(s_, t, data, buf);
    if (to == kNoType) {
        w_.report("sync: a value of %s arrived in an old layout that cannot be converted; skipped", s_.type(t).name.p);
        return;
    }
    if (to != t) s_.remove(id, t);
    s_.add(id, to, s_.meta[to].size ? data : nullptr);
    for_each_payload(s_.type(to), data, [&](Hash128 h, Delivery d) {
        if (lacks(h, d)) wanted(h, 0);
    });
}

// Live values: the latest per element, from its own channel; the exact ones follow in a step once it settles. A machine's live value made before it had the main node's change to it never shows there.
void TreeSync::apply_live(Peer& p, Reader& r) {
    const LiveHeader h = read_live(r);
    if (r.failed() || !p.joined || !s_.alive(h.id) || waiting_.count(h.id.v)) return;
    if (config_.main && !in_tree(p, h.id)) return;
    std::vector<std::pair<TypeId, std::vector<std::byte>>> values;
    for (uint32_t i = 0; i < h.count && !r.failed(); ++i) {
        const TypeId wire = r.u32();
        const TypeId t = s_.from_wire(wire);
        std::vector<std::byte> v;
        if (t >= s_.type_count()) {
            r.bytes();
            continue;
        }
        if (!unpack_value(r, s_.meta[t].size, v)) continue;
        if (config_.main ? std::max(value_step(h.id, t), share_->brought(h.id, t)) > h.applied : own_value(h.id, wire) != 0) continue;
        values.emplace_back(t, std::move(v));
    }
    if (r.failed()) return;
    for (const auto& [t, v] : values) {
        bool missing = false;
        for_each_payload(s_.type(t), v.data(), [&](Hash128 hash, Delivery d) {
            if ((config_.main || d == Delivery::Pushed) && !w_.payloads().get(hash)) missing = true;
        });
        if (missing) return;
    }
    for (const auto& [t, v] : values)
        if (p.value_steps.live(h.id, t, h.step)) put_value(h.id, t, v);
    if (!config_.main) w_.raise_live_step(h.step);
}

// What waited for its payloads goes with a delete of it, so a create held there never shows later.
void TreeSync::forget_waits(std::span<const LoggedOp> ops) {
    if (waiting_.empty()) return;
    std::unordered_set<uint64_t> peers;
    for (const LoggedOp& o : ops)
        if (o.op.op == Op::Destroy)
            if (const auto found = waiting_.find(o.op.id.v); found != waiting_.end()) {
                peers.insert(found->second.peer);
                waiting_.erase(found);
            }
    if (config_.main)
        for (uint64_t m : peers)
            if (Peer* p = peer_by_machine(m)) update_done(*p);
}

// Payloads a frame names that it waits for.
void TreeSync::missing_in(Msg kind, Reader r, std::vector<Hash128>& missing, const std::vector<TypeId>* replaced) {
    auto check = [&](TypeId wire, Reader& vr) {
        const TypeId t = s_.from_wire(wire);
        if (t >= s_.type_count() || (replaced && std::find(replaced->begin(), replaced->end(), wire) != replaced->end())) {
            vr.bytes();
            return;
        }
        std::vector<std::byte> value;
        if (!unpack_value(vr, s_.meta[t].size, value)) return;
        for_each_payload(s_.type(t), value.data(), [&](Hash128 h, Delivery d) {
            if (lacks(h, d) && std::find(missing.begin(), missing.end(), h) == missing.end()) missing.push_back(h);
        });
    };
    if (kind == Msg::Set) {
        r.id();
        const TypeId wire = r.u32();
        check(wire, r);
    } else if (kind == Msg::Create) {
        r.id();
        r.id();
        const uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            const TypeId wire = r.u32();
            check(wire, r);
        }
    }
}

// Whether a frame names payload h.
bool TreeSync::names(Msg kind, Reader r, Hash128 h) {
    bool found = false;
    auto check = [&](TypeId wire, Reader& vr) {
        const TypeId t = s_.from_wire(wire);
        if (t >= s_.type_count()) {
            vr.bytes();
            return;
        }
        std::vector<std::byte> value;
        if (!unpack_value(vr, s_.meta[t].size, value)) return;
        for_each_payload(s_.type(t), value.data(), [&](Hash128 named, Delivery) { found = found || named == h; });
    };
    if (kind == Msg::Set) {
        r.id();
        const TypeId wire = r.u32();
        check(wire, r);
    } else if (kind == Msg::Create) {
        r.id();
        r.id();
        const uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            const TypeId wire = r.u32();
            check(wire, r);
        }
    }
    return found;
}

// A held entity takes each later change after the earlier.
void TreeSync::hold(Waiting& wt, uint64_t step, uint64_t applied, bool state, std::span<const std::byte> whole) {
    if (const TypeId t = component_in(whole); t != kNoType) {
        const auto same = [&](const HeldFrame& f) { return component_in(f.bytes) == t && f.state == state; };
        const auto newest = std::find_if(wt.frames.rbegin(), wt.frames.rend(), same);
        if (size_t(std::ranges::count_if(wt.frames, same)) >= kHeldValues) wt.frames.erase(std::prev(newest.base()));
    }
    wt.frames.push_back({step, hold_from_ ? hold_from_ : step, applied, state, std::vector<std::byte>(whole.begin(), whole.end())});
    const uint64_t v = body_of(whole).id().v;
    if (!config_.main && wt.frames.size() == 1) first_held_.emplace(step, v);
    count_missing(v, wt);
}

bool TreeSync::in_check(Hash128 h) const {
    return std::ranges::any_of(checks_, [&](const auto& c) { return c->payload == h; });
}

// Whether one of a hold's first n changes lacks a payload that no later one of them replaces.
bool TreeSync::lacking(const Waiting& wt, size_t n) {
    std::vector<Hash128> missing;
    std::vector<TypeId> replaced;
    while (n-- && missing.empty()) {
        const std::vector<std::byte>& change = wt.frames[n].bytes;
        missing_in(frame_kind(change.data()), body_of(change), missing, &replaced);
        replaced.push_back(component_in(change));
    }
    return !missing.empty();
}

// What a hold lacks, the pushed payloads its changes name, and how many of its changes can go without it.
void TreeSync::count_missing(uint64_t v, Waiting& wt) {
    const std::vector<Hash128> had = std::exchange(wt.missing, {});
    // A payload comes with what names it, unless the other side sent it before and this one has freed it.
    const Peer* from = peer_by_machine(wt.peer);
    for (const HeldFrame& f : wt.frames) {
        const size_t counted = wt.missing.size();
        missing_in(frame_kind(f.bytes.data()), body_of(f.bytes), wt.missing);
        for (size_t i = counted; i < wt.missing.size(); ++i) {
            const Hash128 h = wt.missing[i];
            if (std::ranges::count(had, h)) continue;
            const bool fresh = !wanted_.count(h);
            Want& want = wanted(h, from && from->has.contains(h) ? 0 : clock_);
            if (fresh) want.board = f.state && coming_;
            want.holds.push_back(v);
        }
    }
    for (wt.go = wt.frames.size(); wt.go && lacking(wt, wt.go); --wt.go) {}
    if (wt.go) ready_.insert(v);
}

// Whether an element is not here and a hold from that peer holds its create, so letting that hold go makes it.
bool TreeSync::made_by_hold(Id id, uint64_t peer) const {
    if (!id || s_.alive(id)) return false;
    const auto held = waiting_.find(id.v);
    if (held == waiting_.end() || held->second.peer != peer) return false;
    for (const HeldFrame& f : held->second.frames)
        if (frame_kind(f.bytes.data()) == Msg::Create) return true;
    return false;
}

// Whether a held frame places its element under one a hold will make.
bool TreeSync::waits_for_place(const HeldFrame& f, uint64_t peer) const {
    const Msg kind = frame_kind(f.bytes.data());
    if (kind != Msg::Create && kind != Msg::Parent) return false;
    Reader r = body_of(f.bytes);
    r.id();
    return made_by_hold(r.id(), peer);
}

// On a machine, a hold on a loop of holds whose payloads are all here, each waiting for the next to make its place; none if there is no such loop.
uint64_t TreeSync::looped_hold() const {
    for (uint64_t v : ready_) {
        std::unordered_set<uint64_t> seen{v};
        const Waiting* at = &waiting_.at(v);
        for (;;) {
            Id place;
            for (const HeldFrame& f : at->frames)
                if (waits_for_place(f, at->peer)) {
                    Reader r = body_of(f.bytes);
                    r.id();
                    place = r.id();
                    break;
                }
            const auto next = place ? waiting_.find(place.v) : waiting_.end();
            if (next == waiting_.end() || !next->second.go) break;
            if (!seen.insert(place.v).second) return place.v;
            at = &next->second;
        }
    }
    return 0;
}

// A hold lets those that can go in order, up to the first placing the entity under one a hold will make, or all of them, each component once with its latest value; whether any went.
bool TreeSync::let_go(uint64_t v, bool all, std::unordered_set<uint64_t>& touched) {
    const auto held = waiting_.find(v);
    if (held == waiting_.end() || !held->second.go) return false;
    Waiting& wt = held->second;
    size_t n = 0;
    while (n < wt.go && (all || !waits_for_place(wt.frames[n], wt.peer))) ++n;
    // The one that would have replaced a value without its payload may be among those that still wait.
    while (n && lacking(wt, n)) --n;
    if (!n) return false;
    std::vector<HeldFrame> go(std::make_move_iterator(wt.frames.begin()), std::make_move_iterator(wt.frames.begin() + std::ptrdiff_t(n)));
    wt.frames.erase(wt.frames.begin(), wt.frames.begin() + std::ptrdiff_t(n));
    const uint64_t peer = wt.peer;
    const bool ended = wt.frames.empty();
    if (ended) waiting_.erase(held);
    else count_missing(v, wt);
    Peer* p = peer_by_machine(peer);
    if (!p) return true;
    touched.insert(peer);
    const Author was = w_.author();
    w_.set_author(author_of(*p));
    releasing_ = true;
    for (auto at = go.begin(); at != go.end(); ++at) {
        const HeldFrame& f = *at;
        const TypeId t = component_in(f.bytes);
        const auto replaces = [&](const HeldFrame& later) { return component_in(later.bytes) == t && later.state == f.state; };
        if (t != kNoType && std::any_of(at + 1, go.end(), replaces)) continue;
        hold_from_ = config_.main ? f.from : 0;
        if (!config_.main) {
            apply_main(*p, f.step, f.applied, f.state, f.bytes);
        } else if (frame_kind(f.bytes.data()) == Msg::Destroy) {
            std::vector<std::pair<Id, uint64_t>> one{{body_of(f.bytes).id(), f.applied}};
            take_deletes(*p, f.step, one);
        } else {
            take(*p, f.step, f.applied, f.bytes);
        }
    }
    releasing_ = false;
    hold_from_ = 0;
    if (config_.main && ended && s_.alive(Id(v))) answer(*p, Id(v), true);
    w_.collect(author_of(*p));
    w_.set_author(was);
    share_changes();
    return true;
}

// Held changes go once their payloads are here, never without them, each once the element it is placed under is made. On a machine, holds that wait on each other round a loop go anyway: an element whose place is not in its tree is hidden until it is.
void TreeSync::release_waiting() {
    std::unordered_set<uint64_t> touched;
    while (!ready_.empty()) {
        bool moved = false;
        for (uint64_t v : std::vector<uint64_t>(ready_.begin(), ready_.end())) moved = let_go(v, false, touched) || moved;
        std::erase_if(ready_, [&](uint64_t v) {
            const auto held = waiting_.find(v);
            return held == waiting_.end() || !held->second.go;
        });
        if (moved) continue;
        const uint64_t looped = config_.main ? 0 : looped_hold();
        if (!looped || !let_go(looped, true, touched)) break;
    }
    if (config_.main)
        for (uint64_t m : touched)
            if (Peer* p = peer_by_machine(m)) update_done(*p);
}

void TreeSync::on_summary(Peer& p, Reader& r) {
    // What waits to be taken in would only be sent again.
    if (!p.new_to_take.empty() || !p.board_to_take.empty()) return;
    p.summary_at = w_.step_number();
    if (!hash_some(p)) return;
    p.sums.refresh([&](uint32_t b) { return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return in_tree(p, id); }); });
    answer_summary(r, p.sums, p.check);
}

// After a join the whole tree is hashed over several steps, for the first check; whether that is done.
bool TreeSync::hash_some(Peer& p) {
    for (size_t n = 0; p.hashed < kBuckets && n < kHashedInAStep; ++p.hashed) {
        if (!std::exchange(p.sums.dirty[p.hashed], uint8_t(0))) continue;
        p.sums.sums[p.hashed] = bucket_hash(index_, w_, p.hashed, scratch_, [&](Id id) {
            ++n;
            return in_tree(p, id);
        });
    }
    return p.hashed == kBuckets;
}

void TreeSync::on_want_group(Peer& p, Reader& r) {
    const uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return;
    write_group(p.check, p.sums, g);
}

void TreeSync::on_group_hashes(Peer& p, Reader& r) {
    answer_group(r, p.sums, p.check);
}

void TreeSync::on_want_buckets(Peer& p, Reader& r) {
    const uint32_t n = r.u32();
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t b = r.u32();
        if (r.failed() || b >= kBuckets) break;
        p.buckets.push_back(b);
    }
}

// Each bucket asked for, whole: the main node's copy of every entity of the machine's tree in it, after how far it read the machine's steps. It goes once the machine was told every change in it.
void TreeSync::send_buckets(Peer& p) {
    if (p.buckets.empty()) return;
    FrameWriter f;
    write_state(p, f);
    for (const uint32_t b : std::exchange(p.buckets, {})) {
        std::vector<Id> ids;
        index_.each(b, w_, [&](Id id) {
            if (in_tree(p, id)) ids.push_back(id);
        });
        f.begin(Msg::BucketData);
        f.w.u32(b);
        f.w.u32(uint32_t(ids.size()));
        for (Id id : ids) {
            each_component(w_, id, [&](TypeId t, const void* v, size_t) { offer(p, s_.type(t), v); });
            encode_element(w_, id, f.w, config_.timing.zero_run);
            p.held.set(id, true);
        }
        f.end();
    }
    queue(p, f);
    drain(p);
}

// The machine makes a bucket match the main node's copy, except its own changes the main node had not read and elements held for payloads.
void TreeSync::on_bucket_data(Peer& p, Reader& r) {
    const uint32_t b = r.u32(), n = r.u32();
    if (r.failed() || b >= kBuckets) return;
    std::unordered_set<uint64_t> got;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        Reader element = r;
        const Id id = Reader(r).id();
        skip_element(r);
        got.insert(id.v);
        if (waiting_.count(id.v)) continue;
        const uint64_t before = hash_kept(id);
        take_element(p, element, p.applied, p.mark.of(id), true);
        if (hash_kept(id) != before) ++repairs_;
    }
    std::vector<Id> gone;
    index_.each(b, w_, [&](Id id) {
        if (!got.count(id.v) && in_tree(p, id) && own_place(id) <= p.mark.of(id) && !waiting_.count(id.v)) gone.push_back(id);
    });
    for (Id id : gone)
        if (s_.alive(id)) {
            keep_place(id, {}, true);
            ++repairs_;
        }
    delete_kept();
}

// The version this payload extends, when that isn't here.
Hash128 TreeSync::lacking_base(const net::Arrival& a) {
    const Hash128 base = header_of(a.bytes).base;
    return base && !w_.payloads().get(base) ? base : Hash128{};
}

// So many of the payloads that came, what is new first; the rest waits for the next step.
void TreeSync::take_in(Peer& p, size_t at_most) {
    for (size_t taken = 0; taken < at_most;) {
        std::deque<net::Arrival>& from = p.new_to_take.empty() ? p.board_to_take : p.new_to_take;
        if (from.empty()) break;
        net::Arrival a = std::move(from.front());
        from.pop_front();
        const Hash128 base = holds_several(a.channel) ? Hash128{} : lacking_base(a);
        if (holds_several(a.channel)) {
            taken += on_small_payloads(p, a);
        } else if (base && waits_for(p, base, a)) {
            continue;
        } else if (base && &from == &p.new_to_take && !p.board_to_take.empty()) {
            // The board may bring it.
            p.board_to_take.push_back(std::move(a));
        } else {
            on_payload(p, a, a.bytes);
            ++taken;
        }
    }
    for (net::Arrival& a : std::exchange(p.growing, {}))
        if (w_.payloads().being_read(lacking_base(a))) p.growing.push_back(std::move(a));
        else on_payload(p, a, a.bytes);
    // Nothing that still waits here is late.
    if (!p.growing.empty()) p.heard = clock_;
}

// Whether the version waits for its base to be checked; those that come meanwhile become one with it, so it keeps up however often it changes.
bool TreeSync::waits_for(Peer& p, Hash128 base, net::Arrival& a) {
    const auto before = std::ranges::find_if(p.growing, [&](const net::Arrival& g) { return header_of(g.bytes).payload == base; });
    if (before == p.growing.end()) {
        if (!w_.payloads().being_read(base)) return false;
        p.growing.push_back(std::move(a));
    } else if (!join_versions(before->bytes, a.bytes)) {
        refuse(p, "a damaged record");
    }
    return true;
}

// How many the record holds.
size_t TreeSync::on_small_payloads(Peer& p, net::Arrival& a) {
    size_t count = 0;
    for (Reader r(a.bytes); !r.done(); ++count) {
        const auto [payload, size] = r.bytes();
        if (r.failed()) {
            refuse(p, "a damaged record");
            break;
        }
        on_payload(p, a, {payload, size});
    }
    return count;
}

// A payload: the bytes past the base this side holds, checked against their hash once whole, and a big one beside the steps.
void TreeSync::on_payload(Peer& p, net::Arrival& a, std::span<const std::byte> bytes) {
    const PayloadHeader head = header_of(bytes);
    const Hash128 h = head.payload, base = head.base;
    const uint64_t from = head.from;
    if (!h) return refuse(p, "a damaged record");
    p.has.try_emplace(h);
    Payloads& payloads = w_.payloads();
    if (payloads.get(h) || in_check(h)) return;
    const std::shared_ptr<const PayloadBytes> held = base ? payloads.share(base) : nullptr;
    if (from && (!held || held->size() < from)) {
        ask(p, h, {});
        return;
    }
    const std::span<const std::byte> tail = bytes.subspan(kPayloadHeader);
    payload_bytes_ += tail.size();
    if (over_limit(h, size_t(from) + tail.size())) return;
    // What code here fetches says nothing of what comes unasked.
    if (const auto found = wanted_.find(h); found != wanted_.end() && !found->second.read) {
        const Want& want = found->second;
        p.heard = clock_;
        // Only these come in the order they were named: one on a channel of its own overtakes them.
        uint64_t& passed = want.board ? p.passed_board : p.passed_new;
        if (holds_several(a.channel) && want.wait == config_.timing.pull_wait) passed = std::max(passed, want.at);
    }
    const auto check = std::make_shared<Check>();
    check->payload = h;
    check->bytes = payloads.new_bytes(size_t(from) + tail.size());
    if (!check->bytes) {
        w_.report("sync: there is no memory for payload %016llx%016llx; dropped", (unsigned long long)h.hi, (unsigned long long)h.lo);
        return;
    }
    auto run = [check, held, from = size_t(from), tail]() mutable -> Loader::Done {
        std::byte* const to = check->bytes->data();
        if (from) std::memcpy(to, held->data(), from);
        if (!tail.empty()) std::memcpy(to + from, tail.data(), tail.size());
        check->sound = content_hash(to, check->bytes->size()) == check->payload;
        check->done.store(true, std::memory_order_release);
        // What wasn't put is freed in a step too.
        return {[check = std::move(check)](World&) {}, 0};
    };
    // The step still reads a record of several.
    if (check->bytes->size() <= kCheckedInStep || !payloads.loader || holds_several(a.channel)) {
        run();
        return put(*check);
    }
    checks_.push_back(check);
    payloads.loader->check(h, [run = std::move(run), record = std::make_shared<const std::vector<std::byte>>(std::move(a.bytes))]() mutable { return run(); });
}

void TreeSync::put(Check& c) {
    if (!c.sound) return w_.report("sync: payload %016llx%016llx arrived damaged; dropped", (unsigned long long)c.payload.hi, (unsigned long long)c.payload.lo);
    w_.payloads().put(c.payload, std::move(c.bytes), w_.step_number());
    came(c.payload);
}

// What was checked since the last step shows before what comes now.
void TreeSync::put_checked() {
    const bool any = std::erase_if(checks_, [&](const std::shared_ptr<Check>& c) {
        const bool done = c->done.load(std::memory_order_acquire);
        if (done) put(*c);
        return done;
    });
    if (any) release_waiting();
}

void TreeSync::ask(Peer& p, Hash128 h, Hash128 base) {
    if (base && !w_.payloads().get(base)) base = {};
    ++asks_;
    p.asks.begin(Msg::PayloadWant);
    p.asks.w.u64(h.lo);
    p.asks.w.u64(h.hi);
    p.asks.w.u64(base.lo);
    p.asks.w.u64(base.hi);
    p.asks.end();
}

// Whether a step this machine kept in its session file names payload h.
bool TreeSync::restored_names(Hash128 h) {
    for (const OutStep& o : outbox_) {
        if (!o.restored) continue;
        bool found = false;
        each_whole(std::span<const std::byte>(o.body), [&](std::span<const std::byte> whole) {
            found = found || names(frame_kind(whole.data()), body_of(whole), h);
        });
        if (found) return true;
    }
    return false;
}

// End of step: this step's changes go to each peer whose tree they touch, then whatever waits to go out.
void TreeSync::publish() {
    const std::span<const Change> changes = w_.step_changes();
    const std::span<const LoggedOp> ops = w_.step_ops();
    const uint64_t now = w_.step_number();
    forget_waits(ops);
    const bool sweep = config_.timing.summary_every && now % config_.timing.summary_every == 0;
    if (config_.main) {
        stamp(changes, ops);
        stamped_changes_ = stamped_ops_ = 0;
        for (auto& [m, p] : peers_) {
            if (!p->joined) {
                // The answer to a machine turned away waits here until the stack takes it.
                drain(*p);
                continue;
            }
            note(*p, changes, ops);
            send(*p);
            // What still waits to go differs there, and would only be sent twice.
            if (p->board || !p->unsent.empty() || !p->payloads.empty() || !p->structure.empty() || !p->values.idle() || !p->answers.empty() || small_on_the_way(*p) > 1) continue;
            send_buckets(*p);
            if (now - p->summary_at >= config_.timing.summary_every && hash_some(*p)) send_summary(*p);
        }
        if (sweep) changes_.forget_before(now > config_.timing.catch_up_steps ? now - config_.timing.catch_up_steps : 0);
    } else {
        for (const LoggedOp& o : ops)
            if (o.op.op == Op::Create) index_.add(o.op.id);
        Peer& p = *main_;
        if (!p.machine)
            if (const Id machine = links_.machine()) know_machine(machine);
        // What the code changed after sync this step.
        const auto rest = changes.subspan(std::min(stamped_changes_, changes.size()));
        const auto rest_ops = ops.subspan(std::min(stamped_ops_, ops.size()));
        stamped_changes_ = stamped_ops_ = 0;
        note_own(rest, rest_ops, seq() + 1);
        note(p, rest, rest_ops);
        // Those go as a step of their own, numbered past this one's, so the session file written now covers them.
        if (p.machine) {
            FrameWriter f;
            encode_step(p, f, seq() + 1, seen());
        }
        send(p);
        if (p.summary_at) hash_some(p);
        if (disk_ && seq() + kStepBlock / 2 > reserved_) {
            reserved_ = seq() + kStepBlock;
            persist_dirty_ = true;
        }
        persist(now + 1);
    }
    if (sweep) {
        // A machine keeps every payload dropped since its oldest step the main node has not saved, so the step can still send it.
        uint64_t grace = config_.timing.payload_grace;
        for (const OutStep& o : outbox_) grace = std::max(grace, now - std::min(now, o.made) + 1);
        w_.payloads().sweep(now, grace);
    }
}

// Changes from the other side are not sent back; changes to elements of the peer's tree, or ones it holds, wait to go.
void TreeSync::note(Peer& p, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    const Author from = author_of(p);
    const uint64_t now = w_.step_number();
    // A move takes everything below the element into or out of the tree, so their buckets' sums change too.
    std::unordered_set<uint64_t> marked;
    for (const LoggedOp& o : ops) {
        const Op op = o.op.op;
        if (op != Op::Create && op != Op::Destroy && op != Op::Parent) continue;
        // What is made in another machine's tree changes none of these.
        if (op == Op::Create && !in_tree(p, o.op.id)) continue;
        std::vector<Id> below{o.op.id};
        while (!below.empty()) {
            const Id id = below.back();
            below.pop_back();
            if (!marked.insert(id.v).second) continue;
            p.sums.mark(id);
            if (s_.alive(id))
                for (Handle kid : w_.kids(id)) below.push_back(kid.id);
        }
    }
    for (const LoggedOp& o : ops) {
        const Id id = o.op.id;
        if (!in_tree(p, id) && !p.held.has(id)) continue;
        p.sums.mark(id);
        if (o.author == from) continue;
        const Op op = o.op.op;
        // An element made here is new to the other side, even one made before sync knew its machine and counted the tree as held.
        if (op == Op::Create) p.held.set(id, false);
        // What another iPad's board fills this one with goes like the rest of a board, not as something new.
        if (op == Op::Create && p.board && o.author == share::kFilling) line_up(*p.board, id);
        else if (op == Op::Create || op == Op::Destroy || op == Op::Parent) p.structure.insert(id.v);
        else if (sends(id, o.op.type)) p.values.mark(id, o.op.type, now);
    }
    for (const Change& c : changes) {
        if (!in_tree(p, c.id) && !p.held.has(c.id)) continue;
        p.sums.mark(c.id);
        if (c.author == from || !sends(c.id, c.type)) continue;
        const LiveSync* ls = live_policy(c.id);
        if (ls && live_type(s_, lists_.get(w_, ls->types), c.type)) {
            p.live.mark(c.id, c.type, now);
            auto& settle = p.settling[c.id.v];
            settle.first = now;
            if (std::find(settle.second.begin(), settle.second.end(), c.type) == settle.second.end()) settle.second.push_back(c.type);
        } else {
            p.values.mark(c.id, c.type, now);
        }
    }
}

// What stands under an entity that lost its place is deleted with it later in this step, so it counts and goes out as the machine's own delete already.
std::vector<LoggedOp> TreeSync::orphaned(std::span<const LoggedOp> ops) {
    std::vector<LoggedOp> out;
    for (const LoggedOp& o : ops) {
        if (o.op.op != Op::Parent || !s_.alive(o.op.id) || in_tree(*main_, o.op.id)) continue;
        std::vector<Id> below{o.op.id};
        for (size_t i = 0; i < below.size(); ++i)
            for (Handle kid : w_.kids(below[i])) {
                below.push_back(kid.id);
                out.push_back({{Op::Destroy, kNoType, kid.id, below[i]}, o.author});
            }
    }
    return out;
}

// A machine's step: what its code changed since the last cut, noted as its own at this step's number and read from the tree as the code left it.
void TreeSync::cut(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    const auto fresh = changes.subspan(std::min(stamped_changes_, changes.size()));
    const auto fresh_ops = ops.subspan(std::min(stamped_ops_, ops.size()));
    stamped_changes_ = changes.size();
    stamped_ops_ = ops.size();
    // Each step a machine sends has a number of its own, past one a change after sync took.
    if (seq() <= last_cut_) seq_offset_ += last_cut_ + 1 - seq();
    Peer& p = *main_;
    if (std::getenv("DV_TRACE_PHOTO") && w_.device() == 2) {
        for (const Change& c : fresh)
            if (!(c.author == author_of(p)) && sends(c.id, c.type) && in_tree(p, c.id))
                std::fprintf(stderr, "TRACE OWN CHANGE step=%llu id=%llu type=%s author=%u/%u\n", (unsigned long long)w_.step_number(), (unsigned long long)c.id.v, std::string(s_.type(c.type).name.view()).c_str(), unsigned(c.author.device), unsigned(c.author.agent));
        for (const LoggedOp& o : fresh_ops)
            if (!(o.author == author_of(p)) && (in_tree(p, o.op.id) || p.held.has(o.op.id)))
                std::fprintf(stderr, "TRACE OWN OP step=%llu id=%llu op=%d type=%u author=%u/%u\n", (unsigned long long)w_.step_number(), (unsigned long long)o.op.id.v, int(o.op.op), unsigned(o.op.type), unsigned(o.author.device), unsigned(o.author.agent));
    }
    note_own(fresh, fresh_ops, seq());
    note(p, fresh, fresh_ops);
    const std::vector<LoggedOp> below = orphaned(fresh_ops);
    note_own({}, below, seq());
    note(p, {}, below);
    if (!p.machine) return;
    FrameWriter f;
    encode_step(p, f, seq(), step_seen_);
}

// A machine's own changes to its tree, by wire type: the main node's state does not overwrite them until it has done them, and what it changed meanwhile is kept beside; a new own change drops what was kept for it.
void TreeSync::note_own(std::span<const Change> changes, std::span<const LoggedOp> ops, uint64_t at) {
    Peer& p = *main_;
    if (!p.machine) return;
    const Author from = author_of(p);
    auto own = [&](Id id) -> Own& {
        own_order_.emplace_back(at, id);
        return own_[id.v];
    };
    auto value = [&](Id id, TypeId type) {
        const TypeId wire = s_.to_wire(type);
        if (wire == kNoType) {
            if (unnumbered_.insert(type).second)
                w_.report("sync: the main node gave type %s no number; its values are not sent", std::string(s_.type(type).name.view()).c_str());
            return;
        }
        Own& o = own(id);
        if (const auto k = kept_.find(id.v); k != kept_.end()) std::erase_if(k->second.values, [&](const auto& v) { return v.first == wire; });
        for (auto& [t, step] : o.values)
            if (t == wire) {
                step = at;
                return;
            }
        o.values.emplace_back(wire, at);
    };
    for (const LoggedOp& o : ops) {
        if (o.author == from) continue;
        const Id id = o.op.id;
        const Op op = o.op.op;
        if (op == Op::Create || op == Op::Destroy || op == Op::Parent) {
            if (in_tree(p, id) || p.held.has(id)) {
                own(id).structure = at;
                if (const auto k = kept_.find(id.v); k != kept_.end()) {
                    k->second.place.reset();
                    k->second.gone = false;
                }
            }
        } else if (in_tree(p, id) && sends(id, o.op.type)) {
            value(id, o.op.type);
        }
    }
    for (const Change& c : changes)
        if (!(c.author == from) && sends(c.id, c.type) && in_tree(p, c.id)) value(c.id, c.type);
}

void TreeSync::prune_own(uint64_t applied) {
    while (!own_order_.empty() && own_order_.front().first <= applied) {
        const Id id = own_order_.front().second;
        own_order_.pop_front();
        const auto found = own_.find(id.v);
        if (found == own_.end()) continue;
        Own& o = found->second;
        if (o.structure <= applied) o.structure = 0;
        std::erase_if(o.values, [&](const auto& v) { return v.second <= applied; });
        if (!o.structure && o.values.empty()) own_.erase(found);
    }
}

// The machine's own changes the main node has not done: those in its outbox past the done mark, and those not yet in it.
void TreeSync::rebuild_own(uint64_t done) {
    const uint64_t last = outbox_.empty() ? 0 : outbox_.back().step;
    std::unordered_map<uint64_t, Own> own;
    std::deque<std::pair<uint64_t, Id>> order;
    auto add = [&](Id id, bool structure, TypeId wire, uint64_t at) {
        Own& o = own[id.v];
        order.emplace_back(at, id);
        if (structure) {
            o.structure = std::max(o.structure, at);
            return;
        }
        for (auto& [t, step] : o.values)
            if (t == wire) {
                step = std::max(step, at);
                return;
            }
        o.values.emplace_back(wire, at);
    };
    for (const OutStep& o : outbox_) {
        if (o.step <= done) continue;
        each_batch_frame(o.body, [&](size_t, size_t, Msg kind, Reader& r) {
            if (!is_change(kind)) return;
            const Id id = r.id();
            if (kind == Msg::Set || kind == Msg::Remove) return add(id, false, r.u32(), o.step);
            add(id, true, kNoType, o.step);
            if (kind != Msg::Create) return;
            r.id();
            const uint32_t n = r.u32();
            for (uint32_t i = 0; i < n && !r.failed(); ++i) {
                const TypeId wire = r.u32();
                r.bytes();
                if (!r.failed()) add(id, false, wire, o.step);
            }
        });
    }
    for (const auto& [v, o] : own_) {
        if (o.structure > last) add(Id(v), true, kNoType, o.structure);
        for (const auto& [wire, at] : o.values)
            if (at > last) add(Id(v), false, wire, at);
    }
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    own_ = std::move(own);
    own_order_ = std::move(order);
}

// Live values go at their own rate; a step goes when the link has taken the last one and the peer's rate allows.
void TreeSync::send(Peer& p) {
    const uint64_t now = w_.step_number();
    if (config_.main) {
        const uint64_t durable = w_.durable_step();
        while (!p.applied_at.empty() && p.applied_at.front().first <= durable) {
            p.saved = p.applied_at.front().second;
            p.applied_at.pop_front();
        }
    }
    if (p.joined) {
        drain(p);
        send_live(p);
    } else {
        p.live.clear();
        // A machine's join waits in its queue until the stack takes it.
        if (!config_.main) drain(p);
    }
    const float sps = own_steps_per_second(w_, config_.timing.steps_per_second);
    for (auto it = p.settling.begin(); it != p.settling.end();) {
        const LiveSync* ls = live_policy(Id(it->first));
        if (ls && now - it->second.first < live_gap(*ls, sps)) {
            ++it;
            continue;
        }
        for (TypeId t : it->second.second) p.values.mark(Id(it->first), t, now);
        it = p.settling.erase(it);
    }
    // A machine cuts its steps into its outbox as each step begins; the rate spaces what goes out.
    if (config_.main && p.unsent.empty() && (p.board || now - p.last_send >= gap(p))) {
        FrameWriter f;
        send_types(p, f);
        if (encode_step(p, f, now, 0)) p.last_send = now;
        if (f.w.size()) queue(p, f);
    }
    if (!p.joined) return;
    if (!config_.main && now - p.last_send >= gap(p) && send_outbox(p)) p.last_send = now;
    drain(p);
    send_payloads(p);
}

// One step's changes: structure first, parents before children, then values; the main node's answers to refused changes after; a machine keeps it until the main node saved it. False when a machine had nothing to send.
bool TreeSync::encode_step(Peer& p, FrameWriter& f, uint64_t step, uint64_t applied) {
    const size_t start = f.w.size();
    const uint64_t told_applied = p.told_applied, told_saved = p.told_saved;
    begin_step(p, f, step);
    const size_t body = f.w.size();
    std::vector<std::pair<size_t, Id>> moved;
    // Parents before children, and what leaves the peer's tree last, so an element moved out from under a deleted one has its new place first.
    for (uint64_t v : p.structure) moved.emplace_back(s_.alive(Id(v)) && in_tree(p, Id(v)) ? depth(w_, Id(v)) : SIZE_MAX, Id(v));
    std::sort(moved.begin(), moved.end());
    p.structure.clear();
    std::unordered_set<uint64_t> sent;
    for (const auto& [d, id] : moved) {
        if (in_tree(p, id)) {
            write_above(p, id, f);
            if (!p.held.has(id)) write_create(p, id, f, sent);
            else if (!sent.count(id.v)) {
                f.begin(Msg::Parent);
                f.w.id(id);
                f.w.id(w_.parent(id));
                f.end();
            }
        } else if (p.held.has(id)) {
            write_destroy(f, id);
            p.held.set(id, false);
            // What is under one a machine deleted goes on its own, as the main node may have it elsewhere by now.
            std::vector<Id> below{id};
            for (size_t i = 0; config_.main && i < below.size(); ++i)
                if (s_.alive(below[i]))
                    for (Handle kid : w_.kids(below[i])) {
                        p.held.set(kid.id, false);
                        below.push_back(kid.id);
                    }
        }
    }
    p.values.flush(w_.step_number(), SIZE_MAX, [](Id) { return uint64_t(0); }, [&](Id id, const std::vector<TypeId>& types) {
        if (!sent.count(id.v)) write_values(p, id, types, f);
        return size_t(0);
    });
    if (config_.main) {
        // While a change of the machine's is held the done mark stands before it, so how far the main node read the rest goes once it decided more.
        if (p.answers.empty() && p.untold && p.read != p.applied) write_state(p, f);
        // The main node's steps go even when empty: they carry the board step a machine's library reads, and what it did and saved.
        write_answers(p, f);
        write_end(p, f, step);
        return true;
    }
    if (f.w.size() == body) {
        f.w.buf().resize(start);
        p.told_applied = told_applied;
        p.told_saved = told_saved;
        return false;
    }
    OutStep out{step, applied, w_.step_number(), false, std::vector<std::byte>(f.w.buf().begin() + std::ptrdiff_t(body), f.w.buf().end())};
    last_cut_ = step;
    f.w.buf().resize(start);
    // Many steps waiting to go merge into one, each change keeping the main-node step it was made with.
    const uint64_t after = std::max(p.sent_through, p.resend_after);
    const size_t unsent = size_t(std::count_if(outbox_.begin(), outbox_.end(), [&](const OutStep& o) { return o.step > after; }));
    if (unsent + 1 >= kUnsentMerge) {
        std::vector<StepBody> bodies;
        uint64_t made = out.made;
        bool restored = false;
        for (const OutStep& o : outbox_)
            if (o.step > after) {
                bodies.push_back({o.applied, &o.body});
                made = std::min(made, o.made);
                restored = restored || o.restored;
            }
        bodies.push_back({out.applied, &out.body});
        OutStep merged{step, bodies.front().applied, made, restored, merge_batches(bodies)};
        std::erase_if(outbox_, [&](const OutStep& o) { return o.step > after; });
        outbox_.push_back(std::move(merged));
    } else {
        outbox_.push_back(std::move(out));
    }
    persist_dirty_ = true;
    return true;
}

void TreeSync::write_entity(Peer& p, Id id, FrameWriter& f, Turn turn) {
    each_component(w_, id, [&](TypeId t, const void* v, size_t) { offer(p, s_.type(t), v, turn); });
    f.begin(Msg::Create);
    encode_element(w_, id, f.w, config_.timing.zero_run);
    f.end();
    p.held.set(id, true);
}

// What the entity is in and the other side doesn't have yet, from the top; how many those were.
size_t TreeSync::write_above(Peer& p, Id id, FrameWriter& f, Turn turn) {
    std::vector<Id> above;
    for (Id up = w_.parent(id); up && !p.held.has(up); up = w_.parent(up)) above.push_back(up);
    for (Id up : above | std::views::reverse) write_entity(p, up, f, turn);
    return above.size();
}

// A new entity with what is in it.
void TreeSync::write_create(Peer& p, Id id, FrameWriter& f, std::unordered_set<uint64_t>& sent) {
    std::vector<Id> order{id};
    for (size_t i = 0; i < order.size(); ++i) {
        const Id e = order[i];
        write_entity(p, e, f);
        sent.insert(e.v);
        for (Handle kid : w_.kids(e))
            if (!p.held.has(kid.id)) order.push_back(kid.id);
    }
}

void TreeSync::write_values(Peer& p, Id id, const std::vector<TypeId>& types, FrameWriter& f) {
    if (!p.held.has(id) || !in_tree(p, id)) return;
    for (TypeId t : types) {
        if (!sends(id, t)) continue;
        const TypeId wire = s_.to_wire(t);
        if (wire == kNoType) continue;
        if (const void* v = s_.get(id, t)) {
            offer(p, s_.type(t), v);
            write_set_frame(f, id, wire, v, s_.meta[t].size, config_.timing.zero_run);
        } else {
            write_remove(f, id, wire);
        }
    }
}

// Payloads go with the step naming them: the main node pushes the pushed fields, a machine every payload it names.
void TreeSync::offer(Peer& p, const TypeInfo& t, const void* value, Turn turn) {
    for_each_payload(t, value, [&](Hash128 h, Delivery d) {
        if ((!config_.main || d == Delivery::Pushed) && p.has.try_emplace(h).second) p.offered.emplace_back(h, turn);
    });
}

void TreeSync::push(Peer& p, Hash128 h, Hash128 base, Turn turn) {
    auto leaving = std::make_shared<const char>();
    p.has[h] = leaving;
    p.payloads.insert(std::ranges::upper_bound(p.payloads, turn, {}, &PayloadOut::turn), PayloadOut{h, base, turn, std::move(leaving)});
}

// What is due goes together, once what went before has left. What has no room stays due, and goes with its newest value.
void TreeSync::send_live(Peer& p) {
    if (!p.live_leaving.expired()) return;
    const float sps = own_steps_per_second(w_, config_.timing.steps_per_second);
    const uint64_t now = w_.step_number(), step = config_.main ? now : seq();
    const uint64_t applied = config_.main ? 0 : step_seen_;
    const std::vector<Id> due = p.live.due(now, [&](Id id) {
        const LiveSync* ls = live_policy(id);
        return ls ? live_gap(*ls, sps) : uint64_t(1);
    });
    for (size_t at = 0; at < due.size();) {
        FrameWriter f;
        size_t end = at;
        for (; end < due.size() && f.w.size() < config_.timing.record_bytes; ++end) {
            const Id id = due[end];
            const LiveSync* ls = live_policy(id);
            if (!ls || !p.held.has(id) || !in_tree(p, id)) continue;
            const std::vector<TypeId>& types = *p.live.waiting(id);
            for (TypeId t : types)
                if (const void* v = s_.get(id, t)) offer(p, s_.type(t), v);
            write_live(f, LiveHeader{step, applied, id, 0}, w_, types, lists_.get(w_, ls->types), ls->precision, config_.timing.zero_run);
        }
        if (f.w.size()) {
            const auto leaving = std::make_shared<const char>();
            auto record = std::make_shared<LeavingSource>(resident(std::make_shared<const std::vector<std::byte>>(std::move(f.w.buf()))), leaving);
            // Each has a key of its own, as the next may not have every entity that is in this one.
            if (send_record(p, kLiveChannel, net::DeliveryRule::LatestOnly, ++p.live_records, kLiveWeight, std::move(record)) == Sent::Wait) return;
            p.live_leaving = leaving;
        }
        for (; at < end; ++at) p.live.take(due[at], now);
    }
}

void TreeSync::send_summary(Peer& p) {
    p.summary_at = w_.step_number();
    p.sums.refresh([&](uint32_t b) { return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return in_tree(p, id); }); });
    FrameWriter f;
    write_summary(f, p.sums);
    queue(p, f);
    drain(p);
}

// Frames go in records of whole frames, the last of a step closing it, each written once.
void TreeSync::queue(Peer& p, FrameWriter& f) {
    std::vector<std::byte>& b = f.w.buf();
    size_t start = 0, off = 0;
    std::vector<std::pair<size_t, size_t>> cuts;
    while (b.size() - off >= kHeaderBytes) {
        const size_t len = kLengthBytes + frame_length(b.data() + off);
        if (off > start && off + len - start > config_.timing.record_bytes) {
            cuts.emplace_back(start, off);
            start = off;
        }
        off += len;
    }
    if (off > start) cuts.emplace_back(start, off);
    if (cuts.size() == 1 && cuts[0].first == 0 && cuts[0].second == b.size()) {
        p.unsent.push_back(std::make_shared<const std::vector<std::byte>>(std::move(b)));
    } else {
        for (const auto& [from, to] : cuts)
            p.unsent.push_back(std::make_shared<const std::vector<std::byte>>(b.begin() + std::ptrdiff_t(from), b.begin() + std::ptrdiff_t(to)));
    }
    f.w.clear();
}

void TreeSync::drain(Peer& p) {
    while (!p.unsent.empty()) {
        const auto leaving = std::make_shared<const char>();
        const Sent r = send_record(p, kStepChannel, net::DeliveryRule::Ordered, 0, kStepWeight, std::make_shared<LeavingSource>(resident(p.unsent.front()), leaving));
        if (r == Sent::Wait) break;
        if (p.board) p.board->leaving = leaving;
        if (r == Sent::Refused) w_.report("sync: the network refused a step record of %zu bytes; dropped", p.unsent.front()->size());
        p.unsent.pop_front();
    }
}

// A payload over the size limit does not cross; each is reported once.
bool TreeSync::over_limit(Hash128 h, size_t size) {
    if (size <= config_.timing.max_payload) return false;
    if (over_limit_.insert(h).second)
        w_.report("sync: payload %016llx%016llx of %zu bytes is over the limit of %zu; dropped", (unsigned long long)h.hi, (unsigned long long)h.lo, size, config_.timing.max_payload);
    return true;
}

void TreeSync::send_payloads(Peer& p) {
    // The version a payload extends is known once the world's step has published, so it is looked up as the payload goes.
    for (const auto& [h, turn] : p.offered) push(p, h, w_.payloads().previous(h), turn);
    p.offered.clear();
    Writer record;
    std::vector<PayloadOut> small;
    // Those behind one that is still being read from the files go ahead of it, and are read meanwhile.
    for (size_t at = 0; at < std::min(p.payloads.size(), kReadAhead);) {
        const PayloadOut out = p.payloads[at];
        const auto taken = [&] { p.payloads.erase(p.payloads.begin() + std::ptrdiff_t(at)); };
        Payloads& pl = w_.payloads();
        std::shared_ptr<const PayloadBytes> data = pl.share(out.hash);
        // Bytes this side lacks too are not asked for in turn: the other side asks again.
        if (!data && pl.held(out.hash, w_.step_number())) data = pl.share(out.hash);
        if (!data && pl.being_read(out.hash)) {
            ++at;
            continue;
        }
        if (!data || over_limit(out.hash, data->size())) {
            // A machine that no longer has bytes its unsaved steps name says so, and the main node refuses what names them.
            if (!data && !config_.main && restored_names(out.hash)) say_gone(p, out.hash);
            p.has.erase(out.hash);
            taken();
            continue;
        }
        // A version goes on the channel of the version it extends, so it arrives after it; if that one leaves with others and hasn't yet, it goes whole.
        net::ChannelId channel = kPayloadChannels | (out.hash.lo >> 1);
        const bool version = out.base && p.has.contains(out.base);
        const net::ChannelId* chain = version ? p.chains.find(out.base) : nullptr;
        const bool behind = chain && !holds_several(*chain);
        if (behind) channel = *chain;
        size_t from = 0;
        Hash128 base;
        if (behind || (version && p.has[out.base].expired()))
            if (const PayloadBytes* b = pl.get(out.base)) {
                from = prefix_of(*b, *data);
                if (from) base = out.base;
            }
        const auto header = std::bit_cast<std::array<std::byte, kPayloadHeader>>(PayloadHeader{out.hash, base, from});
        const size_t size = kPayloadHeader + data->size();
        if (out.turn != Turn::Asked && !version && size <= config_.timing.record_bytes) {
            if (!small.empty() && (small.front().turn != out.turn || record.size() + size > config_.timing.record_bytes)) {
                if (!send_small(p, record, small)) return;
                continue;
            }
            record.var(size);
            record.raw(header.data(), header.size());
            record.raw(data->data(), data->size());
            small.push_back(out);
            taken();
            continue;
        }
        const Sent r = send_record(p, channel, net::DeliveryRule::Ordered, 0, kPayloadWeight,
                                   std::make_shared<LeavingSource>(std::make_shared<PayloadSource>(header, std::move(data), from), out.leaving));
        if (r == Sent::Wait) break;
        if (chain) p.chains.erase(out.base);
        if (r == Sent::Refused) p.has.erase(out.hash);
        else p.chains[out.hash] = channel;
        taken();
    }
    send_small(p, record, small);
}

// Together in one record; without room they wait for the next step. All on two channels, so the steps beside them keep most of the line.
bool TreeSync::send_small(Peer& p, Writer& record, std::vector<PayloadOut>& small) {
    if (small.empty()) return true;
    const Turn turn = small.front().turn;
    const net::ChannelId channel = turn == Turn::Board ? kBoardPayloads : kNewPayloads;
    struct Together {
        std::vector<std::byte> bytes;
        std::vector<PayloadOut> payloads;
    };
    const auto together = std::make_shared<const Together>(Together{std::exchange(record.buf(), {}), std::exchange(small, {})});
    const std::shared_ptr<const std::vector<std::byte>> bytes(together, &together->bytes);
    const Sent r = send_record(p, channel, net::DeliveryRule::Ordered, 0, kPayloadWeight, resident(bytes));
    if (r == Sent::Wait) {
        p.payloads.insert(std::ranges::lower_bound(p.payloads, turn, {}, &PayloadOut::turn), together->payloads.begin(), together->payloads.end());
        return false;
    }
    for (const PayloadOut& out : together->payloads) {
        if (r == Sent::Refused) p.has.erase(out.hash);
        else p.chains[out.hash] = channel;
    }
    p.small_sent.push_back(bytes);
    return true;
}

// The records of small payloads that the other side hasn't taken yet.
size_t TreeSync::small_on_the_way(Peer& p) const {
    std::erase_if(p.small_sent, [](const auto& sent) { return sent.expired(); });
    return p.small_sent.size();
}

void TreeSync::say_gone(Peer& p, Hash128 h) {
    FrameWriter f;
    f.begin(Msg::PayloadGone);
    f.w.u64(h.lo);
    f.w.u64(h.hi);
    f.end();
    queue(p, f);
    drain(p);
}

TreeSync::Sent TreeSync::send_record(Peer& p, net::ChannelId channel, net::DeliveryRule delivery, net::RecordKey key, uint8_t weight,
                                     net::RecordSourceHandle source) {
    if (!p.link) return Sent::Wait;
    net::Record record;
    record.traffic = net::TrafficKind::State;
    record.delivery = delivery;
    record.channel = channel;
    record.key = key;
    record.weight = weight;
    record.source = std::move(source);
    const net::SendResult sent = links_.stack().send(p.link, std::span<const net::Record>(&record, 1));
    if (sent.code == net::SendCode::Accepted && sent.accepted_records == 1) return Sent::Done;
    return sent.code == net::SendCode::InvalidRecord ? Sent::Refused : Sent::Wait;
}

// A machine that started again without its tree puts its pending steps back on the main node's copy: each change whose element the main node had not read it for, unless a newer one not yet in a step replaced it.
void TreeSync::replay_outbox(const Mark& mark) {
    if (outbox_.empty()) return;
    const uint64_t last = outbox_.back().step;
    auto pending = [&](uint64_t own, Id id) { return own > mark.of(id) && own <= last; };
    // Under a place the tree does not hold, the element goes into the hidden copy.
    auto place = [&](Id id, Id parent) {
        if (const auto hid = hidden_.find(id.v); hid != hidden_.end()) {
            hid->second.parent = parent;
            show(id);
        } else if (parent && !s_.alive(parent)) {
            if (s_.alive(id)) hide(id, parent);
            else hidden_[id.v].parent = parent;
        } else if (!s_.alive(id)) {
            s_.create_with_id(id, parent);
        } else if (s_.parent(id) != parent) {
            s_.set_parent(id, parent);
        }
    };
    auto put = [&](Id id, TypeId wire, const std::vector<std::byte>* value) {
        const TypeId t = s_.from_wire(wire);
        if (!s_.alive(id)) keep_hidden(id, wire, value);
        else if (value) put_value(id, t, *value);
        else s_.remove(id, t);
    };
    for (const OutStep& o : outbox_) {
        if (o.step <= main_->resend_after) continue;
        each_batch_frame(o.body, [&](size_t, size_t, Msg kind, Reader& r) {
            if (!is_change(kind)) return;
            Reader head = r;
            const Id id = head.id();
            if (kind == Msg::Create) {
                Reader fr = r;
                fr.id();
                const Id parent = fr.id();
                const uint32_t n = fr.u32();
                if (pending(own_place(id), id)) {
                    place(id, parent);
                    if (s_.alive(id)) main_->held.set(id, true);
                    else hidden_[id.v].held = true;
                }
                std::vector<std::byte> value;
                for (uint32_t i = 0; i < n && !fr.failed(); ++i) {
                    const TypeId wire = fr.u32();
                    const TypeId t = s_.from_wire(wire);
                    if (t >= s_.type_count()) {
                        fr.bytes();
                        continue;
                    }
                    if (unpack_value(fr, s_.meta[t].size, value) && pending(own_value(id, wire), id)) put(id, wire, &value);
                }
                return;
            }
            if (!s_.alive(id) && !hidden_.count(id.v)) return;
            if (kind == Msg::Destroy || kind == Msg::Parent) {
                if (!pending(own_place(id), id)) return;
                if (kind == Msg::Destroy) {
                    drop_hidden(id);
                    if (!s_.alive(id)) return;
                    // What the main node put under it since is hidden with it, until the delete is decided.
                    std::vector<Id> kids;
                    for (Handle kid : w_.kids(id)) kids.push_back(kid.id);
                    for (Id kid : kids) hide(kid, id);
                    s_.destroy(id);
                    return;
                }
                const Id parent = head.id();
                if (!head.failed()) place(id, parent);
                return;
            }
            const TypeId wire = head.u32();
            const TypeId t = s_.from_wire(wire);
            if (t >= s_.type_count() || !pending(own_value(id, wire), id)) return;
            std::vector<std::byte> value;
            if (kind == Msg::Remove) put(id, wire, nullptr);
            else if (unpack_value(head, s_.meta[t].size, value)) put(id, wire, &value);
        });
    }
}

// Once the link has taken the last record, the outbox's steps not yet handed to it go as one record, each change with the main-node step it was made with; only step numbers reserved on disk go out.
bool TreeSync::send_outbox(Peer& p) {
    if (!p.joined || !p.unsent.empty()) return false;
    const uint64_t usable = disk_ ? disk_->usable.load(std::memory_order_acquire) : ~uint64_t(0);
    std::vector<const OutStep*> steps;
    for (const OutStep& o : outbox_)
        if (o.step > p.sent_through) {
            if (o.step >= usable) break;
            steps.push_back(&o);
        }
    if (steps.empty()) return false;
    FrameWriter f;
    f.begin(Msg::Begin);
    f.w.u64(steps.back()->step);
    f.w.u64(steps.front()->applied);
    f.w.u64(0);
    f.end();
    for (size_t i = 0; i < steps.size(); ++i) {
        if (i) write_applied(f.w, steps[i]->applied);
        f.w.raw(steps[i]->body.data(), steps[i]->body.size());
    }
    f.begin(Msg::End);
    f.end();
    queue(p, f);
    p.sent_through = steps.back()->step;
    drain(p);
    return true;
}

void TreeSync::trim_outbox(uint64_t saved) {
    while (!outbox_.empty() && outbox_.front().step <= saved) {
        outbox_.pop_front();
        persist_dirty_ = true;
    }
}

// The session file: who this machine is to the main node, the step numbers it reserved, the main node's run its steps' marks belong to, the main node's numbers for its types, and the steps, written in them, that the main node has not saved.
void TreeSync::restore() {
    if (config_.session_file.empty()) return;
    std::vector<std::byte> bytes;
    // No session on disk comes back after a crash, so every number is free until this one's file is written.
    uint64_t usable = ~uint64_t(0);
    if (read_all(config_.session_file, bytes)) {
        Reader r(bytes);
        if (r.u32() == kSessionMagic) {
            const uint64_t session = r.u64(), reserved = r.u64(), marks_run = r.u64();
            struct Number {
                std::string name;
                uint64_t layout;
                TypeId wire;
            };
            std::vector<Number> numbers;
            for (uint32_t i = r.u32(); i-- > 0 && !r.failed();) numbers.push_back({r.str(), r.u64(), r.u32()});
            const uint32_t n = r.u32();
            std::deque<OutStep> entries;
            for (uint32_t i = 0; i < n && !r.failed(); ++i) {
                OutStep o;
                o.step = r.u64();
                o.applied = r.u64();
                o.restored = true;
                const auto [p, len] = r.bytes();
                if (r.failed()) break;
                o.body.assign(p, p + len);
                entries.push_back(std::move(o));
            }
            if (!r.failed()) {
                session_ = session;
                marks_run_ = marks_run;
                outbox_ = std::move(entries);
                // What this machine changes before it joins is numbered as the main node numbered it last.
                for (const Number& k : numbers)
                    if (const TypeId t = s_.find_type(k.name, k.layout); t != kNoType) s_.map_wire(t, k.wire);
                // Ids the saved steps name stay taken, though what they made may wait hidden, or have merged away with its delete.
                for (const OutStep& o : outbox_)
                    each_batch_frame(o.body, [&](size_t, size_t, Msg kind, Reader& fr) {
                        if (!is_change(kind)) return;
                        const Id id = fr.id();
                        if (!fr.failed() && id.counter()) s_.set_next_counter(id.device(), id.counter() + 1);
                    });
                // Restored steps count as sent until the main node says how far it read them.
                if (!outbox_.empty()) main_->sent_through = outbox_.back().step;
                // Numbering goes on past every number the file reserved, so none sent before is used again.
                if (reserved > w_.step_number()) seq_offset_ = reserved - w_.step_number();
                usable = reserved;
                rebuild_own(0);
            }
        }
    }
    reserved_ = seq() + kStepBlock;
    disk_ = std::make_unique<Disk>(config_.session_file, w_, w_.step_number(), usable);
    persist_dirty_ = true;
}

// The session state as of the step the world's save labels `covers`; unchanged, the file already written covers it too.
void TreeSync::persist(uint64_t covers) {
    if (!disk_) return;
    // A failing file is reported as it starts failing, not at every write that fails.
    const int err = disk_->failure();
    if (err && err != disk_error_) w_.report("sync: cannot write the session file %s: %s", config_.session_file.c_str(), std::strerror(err));
    disk_error_ = err;
    if (!persist_dirty_) return disk_->clean(covers);
    persist_dirty_ = false;
    Writer w;
    w.u32(kSessionMagic);
    w.u64(session_);
    w.u64(reserved_);
    w.u64(marks_run_);
    std::vector<TypeId> numbered;
    for (TypeId t = 0; t < s_.type_count(); ++t)
        if (s_.to_wire(t) != kNoType) numbered.push_back(t);
    w.u32(uint32_t(numbered.size()));
    for (TypeId t : numbered) {
        w.str(s_.type(t).name.view());
        w.u64(s_.type(t).layout_hash);
        w.u32(s_.to_wire(t));
    }
    w.u32(uint32_t(outbox_.size()));
    for (const OutStep& o : outbox_) {
        w.u64(o.step);
        w.u64(o.applied);
        w.bytes(o.body.data(), o.body.size());
    }
    disk_->post(std::move(w.buf()), covers, reserved_);
}

} // namespace dv::sync
