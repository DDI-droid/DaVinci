#include "davinci/lib/tree_sync.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <thread>

#include "davinci/lib/machines.hpp"
#include "davinci/net/sources.hpp"
#include "davinci/payloads.hpp"

namespace dv::sync {

namespace {

constexpr uint32_t kSessionMagic = 0x44565339;
constexpr size_t kReadChunk = size_t(64) << 10;
constexpr uint8_t kStepWeight = 4, kLiveWeight = 2, kPayloadWeight = 1;
// A payload record opens with its hash, the base it extends and how many of the base's bytes it keeps.
constexpr size_t kPayloadHeader = 5 * sizeof(uint64_t);
// Steps not yet handed to the link are merged once this many wait.
constexpr size_t kUnsentMerge = 64;

bool is_change(Msg k) { return k == Msg::Create || k == Msg::Destroy || k == Msg::Parent || k == Msg::Set || k == Msg::Remove; }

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

// A payload record: its header, then the stored bytes past the base, viewed in place.
class PayloadSource final : public net::RecordSource {
public:
    PayloadSource(const std::array<std::byte, kPayloadHeader>& header, std::shared_ptr<const std::vector<std::byte>> data, size_t from)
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
    std::shared_ptr<const std::vector<std::byte>> data_;
    size_t from_;
};

} // namespace

// Writes the session file off the step thread, a newer state replacing one not yet written; tells the world which step the file covers.
struct TreeSync::Disk {
    std::string path;
    World& world;
    std::mutex m;
    std::condition_variable work, idle;
    std::vector<std::byte> next;
    bool has_next = false, busy = false, stop = false;
    int error = 0;
    // The step the newest state covers through, and the step it was taken at.
    uint64_t covers = 0, next_at = 0;
    std::thread thread;

    Disk(std::string p, World& w, uint64_t step) : path(std::move(p)), world(w), covers(step) {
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
    void post(std::vector<std::byte> bytes, uint64_t step) {
        std::lock_guard<std::mutex> g(m);
        next = std::move(bytes);
        has_next = true;
        next_at = covers = step;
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
            has_next = false;
            busy = true;
            g.unlock();
            int err = write_atomic(path, bytes);
            g.lock();
            busy = false;
            error = err;
            world.set_session_step(has_next ? next_at - 1 : covers);
            idle.notify_all();
        }
    }
};

TreeSync::TreeSync(World& w, net::Links& links, SyncConfig config) : w_(w), s_(w.store()), links_(links), config_(std::move(config)) {
    if (config_.main) {
        run_ = random64();
        run_began_ = w_.step_number();
        first_next_.assign(s_.next_counters.begin(), s_.next_counters.end());
        // A create held for its payloads as the world was saved is not in it, so neither its number nor a later one is taken for deleted.
        w_.query<const SyncCursor>().each([&](Id id, const SyncCursor& c) {
            if (c.held && id.device() < first_next_.size()) first_next_[id.device()] = std::min(first_next_[id.device()], c.held);
        });
    } else {
        w_.follow_registry(true);
        s_.wire_mapped = true;
        main_ = std::make_unique<Peer>();
        session_ = random64();
        if (const Id machine = links_.machine()) know_machine(machine);
        restore();
    }
    each_element(s_, [&](Id id) { index_.add(id); });
    // A payload not here comes from this world's own store, else from the other side.
    local_backing_ = w_.payloads().backing;
    w_.payloads().local = local_backing_;
    w_.payloads().backing = [this](Hash128 h, std::vector<std::byte>& out) {
        if (local_backing_ && local_backing_(h, out)) return true;
        want(h);
        return false;
    };
    links_.handle(net::TrafficKind::State, [this](net::Arrival&& a) { inbox_.push_back(std::move(a)); });
    w_.system_after("dv.network", "dv.sync", [this](World& world) { step(world); });
    publish_hook_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

TreeSync::~TreeSync() {
    w_.remove_system("dv.sync");
    w_.remove_hook(publish_hook_);
    links_.handle(net::TrafficKind::State, {});
    w_.payloads().backing = local_backing_;
    w_.payloads().local = local_backing_;
    flush_storage();
}

bool TreeSync::joined() const { return main_ && main_->joined; }

bool TreeSync::joined(Id machine) const {
    const auto found = peers_.find(machine.v);
    return found != peers_.end() && found->second->joined;
}

uint64_t TreeSync::main_step() const { return main_ ? main_->applied : 0; }

std::string TreeSync::describe() const {
    std::string out;
    auto line = [&](const Peer& p) {
        char buf[384];
        std::snprintf(buf, sizeof(buf), "%s%llx on link %llu epoch %llu: %s%s, applied %llu, saved %llu, sent through %llu, %zu records and %zu payloads waiting",
                      out.empty() ? "" : "; ", (unsigned long long)p.machine.v, (unsigned long long)p.link, (unsigned long long)(p.epoch & 0xFFFF),
                      p.joined ? "joined" : "not joined", p.welcomed ? ", welcomed" : "", (unsigned long long)p.applied, (unsigned long long)p.saved,
                      (unsigned long long)p.sent_through, p.unsent.size(), p.payloads.size());
        out += buf;
    };
    if (main_) line(*main_);
    for (const auto& [m, p] : peers_) line(*p);
    const std::string steps = outbox_.empty() ? std::string() : " (steps " + std::to_string(outbox_.front().step) + " to " + std::to_string(outbox_.back().step) + ")";
    return out + "; " + std::to_string(inbox_.size()) + " arrivals waiting, outbox " + std::to_string(outbox_.size()) + steps + ", run " + std::to_string(run_ & 0xFFFF) +
           ", session " + std::to_string(session_ & 0xFFFF) + ", next step " + std::to_string(seq()) + ", " + std::to_string(repairs_) + " repairs";
}

std::string TreeSync::describe(Id id) {
    std::string out = s_.alive(id) ? "alive" : "not alive";
    if (const auto own = own_.find(id.v); own != own_.end()) {
        out += ", own change: place at " + std::to_string(own->second.structure);
        for (const auto& [wire, at] : own->second.values) out += ", type " + std::to_string(wire) + " at " + std::to_string(at);
    }
    if (const auto wt = waiting_.find(id.v); wt != waiting_.end()) out += ", held for " + std::to_string(wt->second.missing.size()) + " payloads";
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

void TreeSync::flush_storage() {
    if (!disk_) return;
    persist_dirty_ = true;
    persist(w_.step_number());
    disk_->flush();
}

Author TreeSync::author_of(const Peer& p) const { return config_.main ? Author{p.machine.device(), kSyncAgent} : Author{kNodeDevice, kSyncAgent}; }

bool TreeSync::in_tree(const Peer& p, Id id) const { return p.machine && s_.alive(id) && machines::machine_of(w_, id) == p.machine; }

const LiveSync* TreeSync::live_policy(Id id) { return s_.alive(id) ? w_.get<LiveSync>(id) : nullptr; }

uint64_t TreeSync::gap(const Peer& p) {
    const SyncRate* rate = p.machine && s_.alive(p.machine) ? w_.get<SyncRate>(p.machine) : nullptr;
    if (!rate || !(rate->hz > 0)) return 1;
    const float sps = steps_per_second(w_, config_.timing.steps_per_second);
    return std::max<uint64_t>(1, uint64_t(std::lround(sps / rate->hz)));
}

bool TreeSync::own_pending(Id id, TypeId wire, uint64_t applied) const {
    const auto found = own_.find(id.v);
    if (found == own_.end()) return false;
    for (const auto& [t, at] : found->second.values)
        if (t == wire) return at > applied;
    return false;
}

bool TreeSync::own_structure(Id id, uint64_t applied) const {
    const auto found = own_.find(id.v);
    return found != own_.end() && found->second.structure > applied;
}

bool TreeSync::own_since(Id id, uint64_t applied) const {
    const auto found = own_.find(id.v);
    if (found == own_.end()) return false;
    if (found->second.structure > applied) return true;
    for (const auto& [t, at] : found->second.values)
        if (at > applied) return true;
    return false;
}

// On the main node, a machine's change it did not take: its own goes to the machine again, which takes it once the main node has applied that step.
void TreeSync::send_again(Peer& p, Id id, TypeId t) {
    if (!config_.main) return;
    if (t == kNoType) p.structure.insert(id.v);
    else p.values.mark(id, t, w_.step_number());
}

// A machine's last step whose every change is in this world: one with a change held for its payloads is not yet.
uint64_t TreeSync::whole_through(const Peer& p) const {
    uint64_t whole = p.applied;
    for (const auto& [id, wt] : waiting_)
        if (wt.peer == p.machine.v)
            for (const HeldFrame& f : wt.frames) whole = std::min(whole, f.step ? f.step - 1 : 0);
    return whole;
}

// The main node counts a machine's step saved, and its cursor passes it, only once the step is whole here (row 8).
void TreeSync::mark_applied(Peer& p) {
    const uint64_t whole = whole_through(p);
    uint64_t held = 0;
    for (const auto& [v, wt] : waiting_)
        if (wt.peer == p.machine.v && !s_.alive(Id(v)) && (!held || Id(v).counter() < held)) held = Id(v).counter();
    p.applied_at.emplace_back(w_.step_number(), whole);
    if (s_.alive(p.machine)) w_.set(p.machine, SyncCursor{p.session, whole, held});
}

// Ids are never reused, so an element this side saw deleted is never made again: on the main node one deleted within the catch-up window or before this run, on a machine one whose delete the main node has not applied.
bool TreeSync::seen_deleted(Id id, uint64_t applied) const {
    if (!id.counter() || s_.alive(id) || waiting_.count(id.v)) return false;
    if (!config_.main) return own_structure(id, applied);
    return changes_.was_deleted(id) || (id.device() < first_next_.size() && id.counter() < first_next_[id.device()]);
}

// What arrived is applied before this step's systems run, as the other side's author.
void TreeSync::step(World&) {
    own_author_ = w_.author();
    w_.collect(own_author_);
    forget_waits(w_.step_ops());
    if (config_.main) {
        note_main(w_.step_changes(), w_.step_ops());
        find_peers();
    } else {
        if (!main_->machine)
            if (const Id machine = links_.machine()) know_machine(machine);
        const std::span<const LoggedOp> ops = w_.step_ops();
        const std::span<const Change> changes = w_.step_changes();
        note_own(changes, ops);
        join_main();
        applied_before_ = main_->applied;
    }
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
    }
    if (types_changed_) {
        types_changed_ = false;
        w_.rebind_types();
    }
    release_waiting();
    const uint64_t now = w_.step_number();
    for (Hash128 h : wants_) {
        if (w_.payloads().get(h) || wanted_.count(h)) continue;
        wanted_[h] = now;
        for (Peer* p : joined_peers()) ask(*p, h, w_.payloads().previous(h));
    }
    wants_.clear();
    std::erase_if(wanted_, [&](const auto& e) { return w_.payloads().get(e.first) != nullptr; });
    for (auto& [h, at] : wanted_) {
        if (now - at < config_.timing.pull_wait) continue;
        at = now;
        for (Peer* p : joined_peers()) ask(*p, h, {});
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
                    slot->session = cursor->run;
                    slot->applied = slot->saved = cursor->step;
                }
            }
            Peer& p = *slot;
            p.link = links_.link_of(end);
            const net::LinkEpoch epoch = p.link ? links_.epoch(p.link) : 0;
            if (epoch && epoch != p.epoch) {
                p.epoch = epoch;
                p.joined = false;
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
    p.has.clear();
    p.chains.clear();
    p.live.clear();
    FrameWriter f;
    f.begin(Msg::Join);
    f.w.u64(run_);
    f.w.u64(p.applied);
    f.w.u64(session_);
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

void TreeSync::arrive(Peer& p, const net::Arrival& a) {
    if (a.channel & kPayloadChannels) return on_payload(p, a.bytes);
    const std::vector<std::byte>& b = a.bytes;
    size_t off = 0;
    while (b.size() - off >= kHeaderBytes) {
        const uint32_t len = frame_length(b.data() + off);
        if (!len || b.size() - off - kLengthBytes < len) break;
        Reader r(b.data() + off + kHeaderBytes, len - kKindBytes);
        frame(p, frame_kind(b.data() + off), r, std::span<const std::byte>(b.data() + off, kLengthBytes + len));
        off += kLengthBytes + len;
    }
    if (off != b.size()) refuse(p, "a damaged record");
}

// What the other side should never send is reported, and not taken.
void TreeSync::refuse(const Peer& p, const std::string& what) {
    if (config_.main) w_.report("sync: machine %u sent %s; not taken", unsigned(p.machine.device()), what.c_str());
    else w_.report("sync: the main node sent %s; not taken", what.c_str());
}

void TreeSync::frame(Peer& p, Msg kind, Reader& r, std::span<const std::byte> whole) {
    const bool from_main = kind == Msg::Welcome || kind == Msg::TypeDef || kind == Msg::Joined || kind == Msg::Summary || kind == Msg::GroupHashes ||
                           kind == Msg::BucketData;
    const bool from_machine = kind == Msg::Join || kind == Msg::WantGroup || kind == Msg::WantBuckets;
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
        if (p.in_step) apply_step(p, p.in);
        p.in_step = false;
        p.in = {};
        break;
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
        if (base) p.has.insert(base);
        p.has.insert(h);
        push(p, h, base);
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

// The main node answers a joining machine with its types, then what it missed since the step it names, or its whole tree, then live.
void TreeSync::on_join(Peer& p, Reader& r) {
    const uint64_t run = r.u64(), since = r.u64(), session = r.u64();
    if (r.failed()) return;
    p.joined = p.in_step = false;
    p.in = {};
    p.unsent.clear();
    p.payloads.clear();
    p.has.clear();
    p.chains.clear();
    p.live.clear();
    p.settling.clear();
    if (session != p.session) {
        p.session = session;
        p.applied = p.saved = 0;
        p.applied_at.clear();
        // A new session numbers its steps afresh, so the steps of its earlier live values no longer order its values.
        std::vector<Id> tree{p.machine};
        for (size_t i = 0; i < tree.size(); ++i) {
            value_steps_.forget(tree[i]);
            for (Handle kid : w_.kids(tree[i])) tree.push_back(kid.id);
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
    // A catch-up carries only what changed since, so what waits to go stays, such as the main node's own change it sends again after not taking a machine's.
    if (!catching_up) {
        p.values.clear();
        p.structure.clear();
    }
    FrameWriter f;
    f.begin(Msg::Welcome);
    f.w.u64(run_);
    f.w.u64(run_began_);
    f.w.u64(whole_through(p));
    f.w.u64(p.saved);
    f.w.id(p.machine);
    f.w.u8(catching_up ? 0 : 1);
    f.end();
    p.types_sent = 0;
    p.registry_seen = 0;
    send_types(p, f);
    begin_step(p, f, at, p.applied);
    if (catching_up) catch_up(p, f, since);
    else snapshot(p, f);
    f.begin(Msg::End);
    f.end();
    f.begin(Msg::Joined);
    f.w.u64(at);
    f.end();
    queue(p, f);
    p.joined = true;
    p.last_send = p.summary_at = now;
    p.sums.mark_all();
    drain(p);
    send_payloads(p);
}

void TreeSync::snapshot(Peer& p, FrameWriter& f) {
    p.held.clear();
    std::vector<Id> order{p.machine};
    for (size_t i = 0; i < order.size(); ++i)
        for (Handle kid : w_.kids(order[i])) order.push_back(kid.id);
    for (Id id : order) {
        each_component(w_, id, [&](TypeId t, const void* v, size_t) { offer(p, s_.type(t), v); });
        f.begin(Msg::Create);
        encode_element(w_, id, f.w, config_.timing.zero_run);
        f.end();
        p.held.set(id, true);
    }
}

void TreeSync::catch_up(Peer& p, FrameWriter& f, uint64_t since) {
    std::vector<std::pair<size_t, Id>> changed;
    changes_.changed_since(since, index_, w_, [&](Id id) { changed.emplace_back(depth(w_, id), id); });
    std::sort(changed.begin(), changed.end());
    for (const auto& [d, id] : changed) {
        if (in_tree(p, id)) {
            each_component(w_, id, [&](TypeId t, const void* v, size_t) { offer(p, s_.type(t), v); });
            f.begin(Msg::Create);
            encode_element(w_, id, f.w, config_.timing.zero_run);
            f.end();
            p.held.set(id, true);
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
        write_typedef(s_, t, f.w);
        f.end();
    }
    p.types_sent = s_.type_count();
    p.registry_seen = s_.registry_revision;
}

void TreeSync::begin_step(Peer& p, FrameWriter& f, uint64_t step, uint64_t applied) {
    f.begin(Msg::Begin);
    f.w.u64(step);
    f.w.u64(applied);
    f.w.u64(p.saved);
    f.end();
    p.told_applied = p.applied;
    p.told_saved = p.saved;
}

void TreeSync::on_welcome(Peer& p, Reader& r) {
    const uint64_t run = r.u64(), began = r.u64();
    const uint64_t applied = r.u64(), saved = r.u64();
    const Id element = r.id();
    const bool fresh = r.u8() != 0;
    if (r.failed() || !element) return;
    // What this machine applied of an earlier run of the main node holds none of this run's changes, so its steps made then had none of them.
    const uint64_t before = began ? began - 1 : 0;
    if (run != run_) {
        value_steps_.clear();
        p.applied = std::min(p.applied, before);
        applied_before_ = std::min(applied_before_, before);
    }
    if (run != outbox_run_) {
        for (OutStep& o : outbox_) o.applied = std::min(o.applied, before);
        outbox_run_ = run;
        persist_dirty_ = true;
    }
    run_ = run;
    if (p.machine != element) know_machine(element);
    s_.device = element.device();
    p.welcomed = true;
    p.resend_after = applied;
    prune_own(applied);
    trim_outbox(saved);
    if (fresh) snapshot_ = std::make_unique<IdSet>();
    else snapshot_.reset();
    caught_up_ = !fresh;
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
    s_.map_wire(got, wire);
    if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_values(prev, got))
        w_.report("sync: values of %s could not be converted to the main node's new layout", d.name.c_str());
    types_changed_ = true;
}

// The tree is the main node's copy: a snapshot replaces what it does not hold, except what this machine made, moved or deleted that is not yet applied there.
void TreeSync::on_joined(Peer& p, Reader& r) {
    const uint64_t step = r.u64();
    if (r.failed() || !p.welcomed) return;
    if (snapshot_) {
        std::vector<Id> stale;
        each_element(s_, [&](Id id) {
            if (in_tree(p, id) && !snapshot_->has(id) && !own_structure(id, 0) && !waiting_.count(id.v)) stale.push_back(id);
        });
        for (Id id : stale)
            if (s_.alive(id)) s_.destroy(id);
        snapshot_.reset();
    }
    each_element(s_, [&](Id id) {
        if (in_tree(p, id) && !p.structure.count(id.v)) p.held.set(id, true);
    });
    if (const NextId* next = s_.alive(p.machine) ? w_.get<NextId>(p.machine) : nullptr) s_.set_next_counter(s_.device, next->counter);
    p.joined = true;
    p.last_send = 0;
    replay_outbox(p.resend_after);
    p.sent_through = p.resend_after;
    send_outbox(p);
    if (s_.alive(p.machine)) w_.emit(p.machine, BoardJoined{step});
}

void TreeSync::apply_step(Peer& p, StepIn& s) {
    if (config_.main ? !p.joined : !p.welcomed) return;
    if (!config_.main) prune_own(s.applied);
    const std::vector<std::byte>& b = s.frames;
    size_t off = 0;
    std::vector<std::span<const std::byte>> deletes;
    while (b.size() - off >= kHeaderBytes) {
        const uint32_t len = frame_length(b.data() + off);
        if (!len || b.size() - off - kLengthBytes < len) break;
        const std::span<const std::byte> whole(b.data() + off, kLengthBytes + len);
        off += kLengthBytes + len;
        if (frame_kind(whole.data()) == Msg::Destroy) deletes.push_back(whole);
        else if (!made_again(p, s.applied, whole) && !holds_back(p, s, whole)) apply_frame(p, s.step, s.applied, whole);
    }
    apply_deletes(p, s.applied, deletes);
    p.applied = s.step;
    if (config_.main) {
        mark_applied(p);
        return;
    }
    trim_outbox(s.saved);
    w_.set_board_step(s.step);
    if (snapshot_) {
        each_batch_frame(b, [&](size_t, size_t, Msg kind, Reader& fr) {
            if (kind == Msg::Create) snapshot_->set(fr.id(), true);
        });
    }
    if (s_.alive(p.machine)) w_.set(p.machine, SyncCursor{run_, s.step, 0});
}

// The main node takes a machine's changes to its own tree only; a machine takes whatever the main node sends.
bool TreeSync::may_change(Peer& p, Msg kind, Id id, Reader r) {
    if (!config_.main) return true;
    if (!id.counter()) {
        refuse(p, "an element id with no number");
        return false;
    }
    bool ok;
    if (kind == Msg::Create) {
        Reader whole = r;
        whole.id();
        whole.id();
        const uint32_t n = whole.u32();
        for (uint32_t i = 0; i < n && !whole.failed(); ++i) {
            whole.u32();
            whole.bytes();
        }
        if (whole.failed()) {
            refuse(p, "a change that does not read whole");
            return false;
        }
        r.id();
        const Id parent = r.id();
        if (id == p.machine) ok = !parent;
        else if (!s_.alive(parent) || !in_tree(p, parent)) ok = false;
        else ok = s_.alive(id) ? in_tree(p, id) : id.device() == p.machine.device();
    } else if (!s_.alive(id)) {
        return false;
    } else if (!in_tree(p, id)) {
        ok = false;
    } else if (kind == Msg::Destroy) {
        ok = id != p.machine;
    } else if (kind == Msg::Parent) {
        r.id();
        const Id parent = r.id();
        ok = id != p.machine && s_.alive(parent) && in_tree(p, parent);
    } else {
        ok = true;
    }
    if (!ok) w_.report("sync: machine %u changed %llx outside its own tree; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
    return ok;
}

void TreeSync::apply_frame(Peer& p, uint64_t step, uint64_t applied, std::span<const std::byte> whole) {
    const Msg kind = frame_kind(whole.data());
    Reader r(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes);
    const Id id = Reader(r).id();
    if (!may_change(p, kind, id, r)) {
        // A move the main node does not take goes back as its place here, so the machine stops showing it.
        if (config_.main && kind == Msg::Parent && in_tree(p, id)) send_again(p, id, kNoType);
        return;
    }
    switch (kind) {
    case Msg::Create: {
        const bool keep_place = own_structure(id, applied);
        if (keep_place && !s_.alive(id)) return;
        std::vector<std::pair<TypeId, std::optional<std::vector<std::byte>>>> kept;
        if (const auto found = own_.find(id.v); found != own_.end() && s_.alive(id))
            for (const auto& [wire, at] : found->second.values) {
                const TypeId t = s_.from_wire(wire);
                if (at <= applied || t >= s_.type_count()) continue;
                const auto* v = static_cast<const std::byte*>(s_.get(id, t));
                kept.emplace_back(t, v ? std::optional<std::vector<std::byte>>(std::vector<std::byte>(v, v + s_.meta[t].size)) : std::nullopt);
            }
        const Id place = keep_place ? s_.parent(id) : Id{};
        apply_element(w_, r, false);
        p.held.set(id, true);
        for (const auto& [t, v] : kept) {
            if (v) s_.add(id, t, v->empty() ? nullptr : v->data());
            else s_.remove(id, t);
        }
        if (keep_place && s_.parent(id) != place) s_.set_parent(id, s_.alive(place) ? place : Id{});
        for (const auto& k : kept) send_again(p, id, k.first);
        if (keep_place) send_again(p, id, kNoType);
        return;
    }
    case Msg::Destroy:
        drop(p, id);
        return;
    case Msg::Parent: {
        r.id();
        const Id parent = r.id();
        if (r.failed() || !s_.alive(id)) return;
        if (own_structure(id, applied)) return send_again(p, id, kNoType);
        if (s_.set_parent(id, s_.alive(parent) ? parent : Id{})) return;
        // A machine's move that would close a loop here is not taken: its place and the way from its new parent up to it go back, parents first.
        for (Id up = parent; up && up != id; up = w_.parent(up)) send_again(p, up, kNoType);
        send_again(p, id, kNoType);
        return;
    }
    case Msg::Set: {
        r.id();
        const TypeId wire = r.u32();
        const TypeId t = s_.from_wire(wire);
        std::vector<std::byte> value;
        if (!s_.alive(id)) return;
        if (t >= s_.type_count()) {
            if (config_.main) refuse(p, "a value of a component not on this board");
            return;
        }
        if (!unpack_value(r, s_.meta[t].size, value)) return refuse(p, "a value that does not unpack");
        if (own_pending(id, wire, applied)) return send_again(p, id, t);
        if (!value_steps_.state(id, t, step)) return;
        put_value(id, t, value);
        return;
    }
    case Msg::Remove: {
        r.id();
        const TypeId wire = r.u32();
        const TypeId t = s_.from_wire(wire);
        if (r.failed()) return refuse(p, "a change that does not read whole");
        if (config_.main && t >= s_.type_count()) return refuse(p, "a value of a component not on this board");
        if (t >= s_.type_count() || !s_.alive(id)) return;
        if (own_pending(id, wire, applied)) return send_again(p, id, t);
        s_.remove(id, t);
        return;
    }
    default: return;
    }
}

// A step's deletes are checked against the tree as it stood before them, then applied deepest first, so a deleted subtree never leaves its own elements loose.
void TreeSync::apply_deletes(Peer& p, uint64_t applied, const std::vector<std::span<const std::byte>>& deletes) {
    // On the main node, what it changed after the machine's step stays, and so does what holds it or anything the step leaves (user 12-20: the main node wins ties); each kept names why.
    std::unordered_map<uint64_t, std::pair<Id, bool>> kept;
    if (config_.main) {
        std::unordered_set<uint64_t> deleting;
        for (std::span<const std::byte> whole : deletes) deleting.insert(Reader(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes).id().v);
        for (uint64_t v : deleting) {
            const Id top(v);
            if (!s_.alive(top) || deleting.count(w_.parent(top).v)) continue;
            std::vector<Id> below{top};
            for (size_t i = 0; i < below.size(); ++i) {
                const bool changed = own_since(below[i], applied);
                if (changed || !deleting.count(below[i].v))
                    for (Id up = below[i]; up && kept.emplace(up.v, std::pair(below[i], changed)).second && up != top; up = w_.parent(up)) {}
                for (Handle kid : w_.kids(below[i])) below.push_back(kid.id);
            }
        }
    }
    std::vector<std::pair<size_t, Id>> taken;
    for (std::span<const std::byte> whole : deletes) {
        Reader r(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes);
        const Id id = Reader(r).id();
        // One made and deleted while its payloads were awaited never shows here.
        if (const auto found = waiting_.find(id.v); !s_.alive(id) && found != waiting_.end() && found->second.peer == p.machine.v) {
            waiting_.erase(found);
            if (config_.main) changes_.deleted(id, w_.step_number());
        } else if (!may_change(p, Msg::Destroy, id, r)) {
            continue;
        } else if (const auto why = kept.find(id.v); why != kept.end()) {
            // The main node sends what it kept whole again.
            if (why->second.second)
                w_.report("sync: machine %u deleted %llx before it had the main node's change to %llx; kept", unsigned(p.machine.device()), (unsigned long long)id.v,
                          (unsigned long long)why->second.first.v);
            else
                w_.report("sync: machine %u deleted %llx, which holds %llx its step leaves; kept", unsigned(p.machine.device()), (unsigned long long)id.v,
                          (unsigned long long)why->second.first.v);
            std::vector<Id> below{id};
            for (size_t i = 0; i < below.size(); ++i) {
                p.held.set(below[i], false);
                if (const auto wt = waiting_.find(below[i].v); wt != waiting_.end()) wt->second.resend = true;
                for (Handle kid : w_.kids(below[i])) below.push_back(kid.id);
            }
            p.structure.insert(id.v);
        } else {
            taken.emplace_back(s_.alive(id) ? depth(w_, id) : 0, id);
        }
    }
    std::sort(taken.begin(), taken.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [d, id] : taken) drop(p, id);
}

// A deleted element's held changes go with it, so it stops waiting for their payloads.
void TreeSync::drop(Peer& p, Id id) {
    if (s_.alive(id)) s_.destroy(id);
    p.held.set(id, false);
    value_steps_.forget(id);
    waiting_.erase(id.v);
}

// A value in its latest layout.
void TreeSync::put_value(Id id, TypeId t, const std::vector<std::byte>& value) {
    std::vector<std::byte> buf;
    const void* data = value.data();
    const TypeId to = upgrade(s_, t, data, buf);
    if (to == kNoType) {
        w_.report("sync: a value of %s arrived in an old layout that cannot be converted; skipped", s_.type(t).name.p);
        return;
    }
    if (to != t) s_.remove(id, t);
    s_.add(id, to, s_.meta[to].size ? data : nullptr);
}

// Live values: the latest per element, from its own channel; the exact ones follow in a step once it settles.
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
        if (!unpack_value(r, s_.meta[t].size, v) || own_pending(h.id, wire, h.applied)) continue;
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
        if (value_steps_.live(h.id, t, h.step)) put_value(h.id, t, v);
}

// What waited for its payloads goes with a delete of it, so a create held there never shows later.
void TreeSync::forget_waits(std::span<const LoggedOp> ops) {
    for (const LoggedOp& o : ops)
        if (o.op.op == Op::Destroy) waiting_.erase(o.op.id.v);
}

// Deletes win: a create of an element this side saw deleted is not taken, whatever brings it, and the main node tells the machine it is deleted.
bool TreeSync::made_again(Peer& p, uint64_t applied, std::span<const std::byte> whole) {
    if (frame_kind(whole.data()) != Msg::Create) return false;
    const Id id = Reader(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes).id();
    if (!seen_deleted(id, applied)) return false;
    if (config_.main) {
        w_.report("sync: machine %u made again %llx, which was deleted; not taken", unsigned(p.machine.device()), (unsigned long long)id.v);
        p.held.set(id, true);
        p.structure.insert(id.v);
    }
    return true;
}

// An element whose change names a pushed payload not here waits for it, with every later change to it; one placed under a held element waits with it.
bool TreeSync::holds_back(Peer& p, const StepIn& s, std::span<const std::byte> whole) {
    const Msg kind = frame_kind(whole.data());
    Reader r(whole.data() + kHeaderBytes, whole.size() - kHeaderBytes);
    const Id id = Reader(r).id();
    auto found = waiting_.find(id.v);
    if (found == waiting_.end()) {
        std::vector<Hash128> missing;
        missing_in(kind, r, missing);
        Id under;
        if (kind == Msg::Create || kind == Msg::Parent) {
            Reader pr = r;
            pr.id();
            under = pr.id();
        }
        const bool after = under && !s_.alive(under) && waiting_.count(under.v);
        if (missing.empty() && !after) return false;
        Waiting& wt = waiting_[id.v];
        wt.peer = p.machine.v;
        wt.since = w_.step_number();
        if (after) wt.after = under.v;
        for (Hash128 h : missing) wanted_.emplace(h, wt.since);
        wt.missing = std::move(missing);
        found = waiting_.find(id.v);
    }
    found->second.frames.push_back({s.step, s.applied, std::vector<std::byte>(whole.begin(), whole.end())});
    return true;
}

// Payloads a frame names that the sender pushes and this world lacks: on a machine the pushed fields, on the main node every one.
void TreeSync::missing_in(Msg kind, Reader r, std::vector<Hash128>& missing) {
    auto check = [&](TypeId wire, Reader& vr) {
        const TypeId t = s_.from_wire(wire);
        if (t >= s_.type_count()) {
            vr.bytes();
            return;
        }
        std::vector<std::byte> value;
        if (!unpack_value(vr, s_.meta[t].size, value)) return;
        for_each_payload(s_.type(t), value.data(), [&](Hash128 h, Delivery d) {
            if ((config_.main || d == Delivery::Pushed) && !w_.payloads().held(h, w_.step_number())) missing.push_back(h);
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

// Held changes go once their payloads are here, or after the hold's limit without them; one held after another element goes once that one has.
void TreeSync::release_waiting() {
    if (waiting_.empty()) return;
    const uint64_t now = w_.step_number();
    if (w_.payloads().arrivals() != arrivals_seen_)
        for (auto& [id, wt] : waiting_) std::erase_if(wt.missing, [&](Hash128 h) { return w_.payloads().get(h) != nullptr; });
    arrivals_seen_ = w_.payloads().arrivals();
    for (;;) {
        std::vector<uint64_t> ready;
        for (const auto& [id, wt] : waiting_)
            if ((wt.missing.empty() || now - wt.since >= config_.timing.hold_limit) && (!wt.after || !waiting_.count(wt.after))) ready.push_back(id);
        if (ready.empty()) return;
        for (uint64_t id : ready) {
            const auto held = waiting_.find(id);
            if (held == waiting_.end()) continue;
            Waiting wt = std::move(held->second);
            waiting_.erase(held);
            Peer* p = main_ ? main_.get() : nullptr;
            if (!p) {
                const auto found = peers_.find(wt.peer);
                p = found == peers_.end() ? nullptr : found->second.get();
            }
            if (!p) continue;
            const Author was = w_.author();
            w_.set_author(author_of(*p));
            for (const HeldFrame& f : wt.frames) apply_frame(*p, f.step, f.applied, f.bytes);
            if (wt.resend && s_.alive(Id(id))) {
                p->held.set(Id(id), false);
                p->structure.insert(id);
            }
            if (config_.main) mark_applied(*p);
            w_.collect(author_of(*p));
            w_.set_author(was);
        }
    }
}

void TreeSync::on_summary(Peer& p, Reader& r) {
    p.summary_at = w_.step_number();
    p.sums.refresh([&](uint32_t b) { return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return in_tree(p, id); }); });
    FrameWriter f;
    answer_summary(r, p.sums, f);
    if (f.w.size()) queue(p, f);
}

void TreeSync::on_want_group(Peer& p, Reader& r) {
    const uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return;
    FrameWriter f;
    write_group(f, p.sums, g);
    queue(p, f);
}

void TreeSync::on_group_hashes(Peer& p, Reader& r) {
    FrameWriter f;
    answer_group(r, p.sums, f);
    if (f.w.size()) queue(p, f);
}

// Each bucket asked for, whole: the main node's copy of every element of the machine's tree in it.
void TreeSync::on_want_buckets(Peer& p, Reader& r) {
    const uint32_t n = r.u32();
    FrameWriter f;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        const uint32_t b = r.u32();
        if (r.failed() || b >= kBuckets) break;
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
        }
        f.end();
    }
    if (f.w.size()) queue(p, f);
}

// The machine makes a bucket match the main node's copy, except its own changes not yet applied there and elements held for payloads.
void TreeSync::on_bucket_data(Peer& p, Reader& r) {
    const uint32_t b = r.u32(), n = r.u32();
    if (r.failed() || b >= kBuckets) return;
    std::unordered_set<uint64_t> got;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        const Id id = Reader(r).id();
        got.insert(id.v);
        if (own_.count(id.v) || waiting_.count(id.v)) {
            skip_element(r);
            continue;
        }
        const uint64_t before = s_.alive(id) ? hash_element(w_, id, scratch_) : 0;
        Reader place = r;
        place.id();
        apply_element(w_, r, !seen_deleted(place.id(), 0));
        p.held.set(id, true);
        if (!s_.alive(id) || hash_element(w_, id, scratch_) != before) ++repairs_;
    }
    std::vector<Id> gone;
    index_.each(b, w_, [&](Id id) {
        if (!got.count(id.v) && in_tree(p, id) && !own_.count(id.v) && !waiting_.count(id.v)) gone.push_back(id);
    });
    for (Id id : gone)
        if (s_.alive(id)) {
            s_.destroy(id);
            ++repairs_;
        }
}

// A payload record: the bytes past the base this side holds, checked against their hash once whole.
void TreeSync::on_payload(Peer& p, const std::vector<std::byte>& bytes) {
    Reader r(bytes);
    const Hash128 h{r.u64(), r.u64()};
    const Hash128 base{r.u64(), r.u64()};
    const uint64_t from = r.u64();
    if (r.failed() || !h) return refuse(p, "a damaged record");
    p.has.insert(h);
    if (w_.payloads().get(h)) return;
    const std::byte* tail = bytes.data() + kPayloadHeader;
    const size_t n = bytes.size() - kPayloadHeader;
    std::vector<std::byte> data;
    if (from) {
        const std::vector<std::byte>* held = base ? w_.payloads().held(base, w_.step_number()) : nullptr;
        if (!held || held->size() < from) {
            ask(p, h, {});
            return;
        }
        data.reserve(size_t(from) + n);
        data.assign(held->begin(), held->begin() + std::ptrdiff_t(from));
    }
    data.insert(data.end(), tail, tail + n);
    payload_bytes_ += n;
    if (data.size() > config_.timing.max_payload) return;
    if (w_.payloads().put(data.data(), data.size(), w_.step_number()) != h) {
        w_.report("sync: payload %016llx%016llx arrived damaged; dropped", (unsigned long long)h.hi, (unsigned long long)h.lo);
        return;
    }
    wanted_.erase(h);
}

void TreeSync::ask(Peer& p, Hash128 h, Hash128 base) {
    if (base && !w_.payloads().get(base)) base = {};
    FrameWriter f;
    f.begin(Msg::PayloadWant);
    f.w.u64(h.lo);
    f.w.u64(h.hi);
    f.w.u64(base.lo);
    f.w.u64(base.hi);
    f.end();
    queue(p, f);
    drain(p);
}

// End of step: this step's changes go to each peer whose tree they touch, then whatever waits to go out.
void TreeSync::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    const uint64_t now = w_.step_number();
    for (const LoggedOp& o : ops)
        if (o.op.op == Op::Create) index_.add(o.op.id);
    forget_waits(ops);
    const bool sweep = config_.timing.summary_every && now % config_.timing.summary_every == 0;
    if (config_.main) {
        note_main(changes, ops);
        for (const LoggedOp& o : ops) {
            if (o.op.op == Op::Destroy) changes_.deleted(o.op.id, now);
            else changes_.changed(o.op.id, now);
        }
        for (const Change& c : changes) changes_.changed(c.id, now);
        for (auto& [m, p] : peers_) {
            if (!p->joined) continue;
            note(*p, changes, ops);
            send(*p);
            if (now - p->summary_at >= config_.timing.summary_every && p->unsent.empty()) send_summary(*p);
        }
        if (sweep) changes_.forget_before(now > config_.timing.catch_up_steps ? now - config_.timing.catch_up_steps : 0);
    } else {
        Peer& p = *main_;
        if (!p.machine)
            if (const Id machine = links_.machine()) know_machine(machine);
        note_own(changes, ops);
        note(p, changes, ops);
        send(p);
        persist(now + 1);
    }
    // A machine keeps each payload dropped since its oldest step the main node has not saved, as that step may name it.
    uint64_t keep_from = now;
    if (!config_.main && !outbox_.empty()) keep_from = std::min(now, outbox_.front().step > seq_offset_ ? outbox_.front().step - seq_offset_ : 0);
    if (sweep) w_.payloads().sweep(keep_from, config_.timing.payload_grace);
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
        if (op == Op::Create || op == Op::Destroy || op == Op::Parent) p.structure.insert(id.v);
        else if (o.op.type < s_.type_count() && synced(s_, o.op.type)) p.values.mark(id, o.op.type, now);
    }
    for (const Change& c : changes) {
        if (!in_tree(p, c.id) && !p.held.has(c.id)) continue;
        p.sums.mark(c.id);
        if (c.author == from || c.type >= s_.type_count() || !synced(s_, c.type)) continue;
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

// A machine's own changes to its tree, by wire type, kept over the main node's until it says it applied them.
void TreeSync::note_own(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Peer& p = *main_;
    if (!p.machine) return;
    const Author from = author_of(p);
    const uint64_t at = seq();
    auto own = [&](Id id) -> Own& {
        own_order_.emplace_back(at, id);
        return own_[id.v];
    };
    for (const LoggedOp& o : ops) {
        if (o.author == from) continue;
        const Id id = o.op.id;
        const Op op = o.op.op;
        if (op == Op::Create || op == Op::Destroy || op == Op::Parent) {
            if (in_tree(p, id) || p.held.has(id)) own(id).structure = at;
        } else if (in_tree(p, id) && o.op.type < s_.type_count() && synced(s_, o.op.type)) {
            own(id).value(s_.to_wire(o.op.type), at);
        }
    }
    for (const Change& c : changes)
        if (!(c.author == from) && c.type < s_.type_count() && synced(s_, c.type) && in_tree(p, c.id)) own(c.id).value(s_.to_wire(c.type), at);
}

// The main node's own changes by step: a machine's change to the same thing made before it had them is not taken (user 12-20: the main node wins ties).
void TreeSync::note_main(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    const uint64_t now = w_.step_number();
    for (const LoggedOp& o : ops) {
        const Op op = o.op.op;
        if (op == Op::Destroy) own_.erase(o.op.id.v);
        else if (o.author.agent == kSyncAgent) continue;
        else if (op == Op::Create || op == Op::Parent) own_[o.op.id.v].structure = now;
        else if (o.op.type < s_.type_count() && synced(s_, o.op.type) && s_.alive(o.op.id)) own_[o.op.id.v].value(s_.to_wire(o.op.type), now);
    }
    for (const Change& c : changes)
        if (c.author.agent != kSyncAgent && c.type < s_.type_count() && synced(s_, c.type) && s_.alive(c.id)) own_[c.id.v].value(s_.to_wire(c.type), now);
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

// Live values go at their own rate; a step goes when the link has taken the last one and the peer's rate allows.
void TreeSync::send(Peer& p) {
    const uint64_t now = w_.step_number();
    if (config_.main) {
        const uint64_t durable = w_.durable_step();
        while (!p.applied_at.empty() && p.applied_at.front().first <= durable) {
            p.saved = std::max(p.saved, p.applied_at.front().second);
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
    const float sps = steps_per_second(w_, config_.timing.steps_per_second);
    for (auto it = p.settling.begin(); it != p.settling.end();) {
        const LiveSync* ls = live_policy(Id(it->first));
        if (ls && now - it->second.first < live_gap(*ls, sps)) {
            ++it;
            continue;
        }
        for (TypeId t : it->second.second) p.values.mark(Id(it->first), t, now);
        it = p.settling.erase(it);
    }
    // A machine keeps every step in its outbox, so its session file covers each step its world saves; the rate spaces what goes out.
    if (config_.main ? p.unsent.empty() && now - p.last_send >= gap(p) : bool(p.machine)) {
        FrameWriter f;
        if (config_.main) send_types(p, f);
        if (encode_step(p, f) && config_.main) p.last_send = now;
        if (config_.main && f.w.size()) queue(p, f);
    }
    if (!p.joined) return;
    if (!config_.main && now - p.last_send >= gap(p) && send_outbox(p)) p.last_send = now;
    drain(p);
    send_payloads(p);
}

// One step's changes: structure first, parents before children, then values; a machine keeps it until the main node saved it. False when a machine had nothing to send.
bool TreeSync::encode_step(Peer& p, FrameWriter& f) {
    const size_t start = f.w.size();
    const uint64_t step = config_.main ? w_.step_number() : seq();
    const uint64_t told_applied = p.told_applied, told_saved = p.told_saved;
    begin_step(p, f, step, p.applied);
    const size_t body = f.w.size();
    std::vector<std::pair<size_t, Id>> moved;
    // Parents before children, and what leaves the peer's tree last, so an element moved out from under a deleted one has its new place first.
    for (uint64_t v : p.structure) moved.emplace_back(s_.alive(Id(v)) && in_tree(p, Id(v)) ? depth(w_, Id(v)) : SIZE_MAX, Id(v));
    std::sort(moved.begin(), moved.end());
    p.structure.clear();
    std::unordered_set<uint64_t> sent;
    for (const auto& [d, id] : moved) {
        if (in_tree(p, id)) {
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
            std::vector<Id> below{id};
            for (size_t i = 0; i < below.size(); ++i)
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
    // The main node's steps go even when empty: they carry the board step a machine's library reads, and what it applied and saved.
    if (!config_.main && f.w.size() == body) {
        f.w.buf().resize(start);
        p.told_applied = told_applied;
        p.told_saved = told_saved;
        return false;
    }
    if (!config_.main) {
        std::vector<std::byte> frames(f.w.buf().begin() + std::ptrdiff_t(body), f.w.buf().end());
        f.w.buf().resize(start);
        if (outbox_.empty()) outbox_run_ = run_;
        // Unsent steps made on the same main-node step merge once there are many; each keeps how far it had applied, which the main node judges ties by.
        const uint64_t after = std::max(p.sent_through, p.resend_after);
        size_t same = 0;
        for (auto it = outbox_.rbegin(); it != outbox_.rend() && it->step > after && it->applied == applied_before_; ++it) ++same;
        if (same + 1 >= kUnsentMerge) {
            std::vector<const std::vector<std::byte>*> bodies;
            for (size_t i = outbox_.size() - same; i < outbox_.size(); ++i) bodies.push_back(&outbox_[i].body);
            bodies.push_back(&frames);
            std::vector<std::byte> merged = merge_batches(bodies);
            outbox_.resize(outbox_.size() - same);
            outbox_.push_back({step, applied_before_, std::move(merged)});
        } else {
            outbox_.push_back({step, applied_before_, std::move(frames)});
        }
        persist_dirty_ = true;
        return true;
    }
    f.begin(Msg::End);
    f.end();
    return true;
}

void TreeSync::write_create(Peer& p, Id id, FrameWriter& f, std::unordered_set<uint64_t>& sent) {
    std::vector<Id> order{id};
    for (size_t i = 0; i < order.size(); ++i) {
        const Id e = order[i];
        each_component(w_, e, [&](TypeId t, const void* v, size_t) { offer(p, s_.type(t), v); });
        f.begin(Msg::Create);
        encode_element(w_, e, f.w, config_.timing.zero_run);
        f.end();
        p.held.set(e, true);
        sent.insert(e.v);
        for (Handle kid : w_.kids(e))
            if (!p.held.has(kid.id)) order.push_back(kid.id);
    }
}

void TreeSync::write_values(Peer& p, Id id, const std::vector<TypeId>& types, FrameWriter& f) {
    if (!p.held.has(id) || !in_tree(p, id)) return;
    for (TypeId t : types) {
        if (t >= s_.type_count() || !synced(s_, t)) continue;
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
void TreeSync::offer(Peer& p, const TypeInfo& t, const void* value) {
    for_each_payload(t, value, [&](Hash128 h, Delivery d) {
        if ((!config_.main || d == Delivery::Pushed) && p.has.insert(h).second) push(p, h, w_.payloads().previous(h));
    });
}

// A version goes on the channel of the version it extends, so it arrives after it.
void TreeSync::push(Peer& p, Hash128 h, Hash128 base) {
    net::ChannelId channel = kPayloadChannels | (h.lo >> 1);
    if (const auto found = base ? p.chains.find(base) : p.chains.end(); found != p.chains.end()) {
        channel = found->second;
        p.chains.erase(found);
    }
    p.chains[h] = channel;
    p.payloads.push_back({h, base, channel});
}

void TreeSync::send_live(Peer& p) {
    const float sps = steps_per_second(w_, config_.timing.steps_per_second);
    const uint64_t now = w_.step_number(), step = config_.main ? now : seq();
    p.live.flush(
        now, SIZE_MAX,
        [&](Id id) {
            const LiveSync* ls = live_policy(id);
            return ls ? live_gap(*ls, sps) : uint64_t(1);
        },
        [&](Id id, const std::vector<TypeId>& types) {
            const LiveSync* ls = live_policy(id);
            if (!ls || !p.held.has(id) || !in_tree(p, id)) return size_t(0);
            for (TypeId t : types)
                if (const void* v = s_.get(id, t)) offer(p, s_.type(t), v);
            FrameWriter f;
            write_live(f, LiveHeader{step, config_.main ? p.applied : applied_before_, id, 0}, w_, types, lists_.get(w_, ls->types), ls->precision,
                       config_.timing.zero_run);
            auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(f.w.buf()));
            send_record(p, kLiveChannel, net::DeliveryRule::LatestOnly, id.v, kLiveWeight, resident(std::move(bytes)));
            return size_t(0);
        });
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
        const Sent r = send_record(p, kStepChannel, net::DeliveryRule::Ordered, 0, kStepWeight, resident(p.unsent.front()));
        if (r == Sent::Wait) break;
        if (r == Sent::Refused) w_.report("sync: the network refused a step record of %zu bytes; dropped", p.unsent.front()->size());
        p.unsent.pop_front();
    }
}

void TreeSync::send_payloads(Peer& p) {
    while (!p.payloads.empty()) {
        const PayloadOut out = p.payloads.front();
        Payloads& pl = w_.payloads();
        std::shared_ptr<const std::vector<std::byte>> data = pl.share(out.hash);
        if (!data && pl.fetch(out.hash, w_.step_number())) data = pl.share(out.hash);
        if (!data || data->size() > config_.timing.max_payload) {
            p.has.erase(out.hash);
            p.payloads.pop_front();
            continue;
        }
        size_t from = 0;
        Hash128 base;
        if (out.base && p.has.count(out.base))
            if (std::shared_ptr<const std::vector<std::byte>> b = pl.share(out.base)) {
                from = prefix_of(b.get(), *data);
                if (from) base = out.base;
            }
        std::array<std::byte, kPayloadHeader> header{};
        const uint64_t fields[5] = {out.hash.lo, out.hash.hi, base.lo, base.hi, uint64_t(from)};
        std::memcpy(header.data(), fields, sizeof(fields));
        const Sent r = send_record(p, out.channel, net::DeliveryRule::Ordered, 0, kPayloadWeight, std::make_shared<PayloadSource>(header, std::move(data), from));
        if (r == Sent::Wait) break;
        if (r == Sent::Refused) p.has.erase(out.hash);
        p.payloads.pop_front();
    }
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

// The machine's steps the main node has not applied go back on its copy, so a machine that started again without its tree has them too.
void TreeSync::replay_outbox(uint64_t after) {
    // What changed here since the last step went into the outbox is in the world already, so no older step undoes it.
    const uint64_t last = outbox_.empty() ? 0 : outbox_.back().step;
    for (const OutStep& o : outbox_) {
        if (o.step <= after) continue;
        each_batch_frame(o.body, [&](size_t, size_t, Msg kind, Reader& r) {
            Reader head = r;
            const Id target = head.id();
            if (kind == Msg::Set || kind == Msg::Remove ? own_pending(target, head.u32(), last) : own_structure(target, last)) return;
            if (kind == Msg::Create) {
                if (const Id id = apply_element(w_, r, false)) main_->held.set(id, true);
                return;
            }
            const Id id = r.id();
            if (!s_.alive(id)) return;
            if (kind == Msg::Destroy) {
                s_.destroy(id);
            } else if (kind == Msg::Parent) {
                const Id parent = r.id();
                if (!r.failed()) s_.set_parent(id, s_.alive(parent) ? parent : Id{});
            } else if (kind == Msg::Set || kind == Msg::Remove) {
                const TypeId t = s_.from_wire(r.u32());
                std::vector<std::byte> value;
                if (t >= s_.type_count()) return;
                if (kind == Msg::Remove) s_.remove(id, t);
                else if (unpack_value(r, s_.meta[t].size, value)) put_value(id, t, value);
            }
        });
    }
}

// Once the link has taken the last record, the outbox's steps not yet handed to it go, those made on the same main-node step as one, merged at their latest values; false when nothing went.
bool TreeSync::send_outbox(Peer& p) {
    if (!p.joined || !p.unsent.empty()) return false;
    FrameWriter f;
    uint64_t last = 0;
    bool any = false;
    for (size_t i = 0; i < outbox_.size();) {
        if (outbox_[i].step <= p.sent_through) {
            ++i;
            continue;
        }
        const uint64_t applied = outbox_[i].applied;
        std::vector<const std::vector<std::byte>*> bodies;
        for (; i < outbox_.size() && outbox_[i].applied == applied; ++i) {
            bodies.push_back(&outbox_[i].body);
            last = outbox_[i].step;
        }
        begin_step(p, f, last, applied);
        if (bodies.size() == 1) {
            f.w.raw(bodies.front()->data(), bodies.front()->size());
        } else {
            const std::vector<std::byte> merged = merge_batches(bodies);
            f.w.raw(merged.data(), merged.size());
        }
        f.begin(Msg::End);
        f.end();
        any = true;
    }
    if (!any) return false;
    queue(p, f);
    p.sent_through = last;
    drain(p);
    return true;
}

void TreeSync::trim_outbox(uint64_t saved) {
    while (!outbox_.empty() && outbox_.front().step <= saved) {
        outbox_.pop_front();
        persist_dirty_ = true;
    }
}

// The session file: who this machine is to the main node, its next step number and the steps the main node has not saved.
void TreeSync::restore() {
    if (config_.session_file.empty()) return;
    std::vector<std::byte> bytes;
    if (read_all(config_.session_file, bytes)) {
        Reader r(bytes);
        if (r.u32() == kSessionMagic) {
            const uint64_t session = r.u64(), run = r.u64(), next = r.u64();
            const uint32_t n = r.u32();
            std::deque<OutStep> entries;
            for (uint32_t i = 0; i < n && !r.failed(); ++i) {
                const uint64_t step = r.u64(), applied = r.u64();
                const auto [p, len] = r.bytes();
                if (!r.failed()) entries.push_back({step, applied, std::vector<std::byte>(p, p + len)});
            }
            if (!r.failed()) {
                session_ = session;
                outbox_run_ = run;
                outbox_ = std::move(entries);
                // Restored steps count as sent until the main node says what it applied, so none it applied is merged into a new step and sent again.
                if (!outbox_.empty()) main_->sent_through = outbox_.back().step;
                if (next > w_.step_number()) seq_offset_ = next - w_.step_number();
                for (const OutStep& o : outbox_)
                    each_batch_frame(o.body, [&, at = o.step](size_t, size_t, Msg kind, Reader& fr) {
                        const Id id = fr.id();
                        Own& o = own_[id.v];
                        own_order_.emplace_back(at, id);
                        if (kind == Msg::Set || kind == Msg::Remove) o.values.emplace_back(fr.u32(), at);
                        else o.structure = at;
                    });
            }
        }
    }
    disk_ = std::make_unique<Disk>(config_.session_file, w_, w_.step_number());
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
    w.u64(outbox_run_);
    w.u64(seq() + 1);
    w.u32(uint32_t(outbox_.size()));
    for (const OutStep& o : outbox_) {
        w.u64(o.step);
        w.u64(o.applied);
        w.bytes(o.body.data(), o.body.size());
    }
    disk_->post(std::move(w.buf()), covers);
}

} // namespace dv::sync
