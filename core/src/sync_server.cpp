#include "davinci/sync_server.hpp"

#include "davinci/access.hpp"
#include "davinci/save.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>

namespace dv::sync {

namespace {

// The receiver re-checks its links this often even when nothing wakes it.
constexpr int kReceiverPollMs = 1000;
constexpr size_t kWakeDrainBytes = 64;
// Each inbox frame follows the serial of the link it came on, 0 for node code's requests.
constexpr size_t kSerialBytes = sizeof(uint64_t);
// Budget a queued frame or control message counts beyond its bytes.
constexpr size_t kSendOverhead = 1;

size_t input_batch_budget(const Timing& timing) {
    return std::max(kHeaderBytes + size_t(1), std::min(timing.input_budget, kInputBatchMax));
}

size_t input_batch_limit(const Timing& timing) { return std::max(input_batch_budget(timing), sizeof(input::Input) * 4); }

Author as(uint16_t device) { return Author{device, 0}; }

// The receiver's wake-up pipe: non-blocking and closed on exec, like every node descriptor.
void open_wake_pipe(int fds[2]) {
#if defined(__linux__)
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) fds[0] = fds[1] = -1;
#else
    if (::pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return;
    }
    for (int i = 0; i < 2; ++i) {
        fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL, 0) | O_NONBLOCK);
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    }
#endif
}

void append_inbox(std::vector<std::byte>& inbox, uint64_t serial, const std::byte* frame, size_t n) {
    size_t at = inbox.size();
    inbox.resize(at + kSerialBytes + n);
    std::memcpy(inbox.data() + at, &serial, kSerialBytes);
    std::memcpy(inbox.data() + at + kSerialBytes, frame, n);
}

// Frames a device sends inside a numbered write batch, skipped whole when replayed.
bool batched(Msg kind) {
    switch (kind) {
    case Msg::Create:
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove: return true;
    default: return false;
    }
}

Msg kind_of(const std::vector<std::byte>& frame) { return frame.size() > kLengthBytes ? frame_kind(frame.data()) : Msg(0); }

// Ids a move lists after its header, each once, in the order given.
std::vector<Id> listed_ids(const std::byte* data, size_t size) {
    std::vector<Id> ids;
    std::unordered_set<uint64_t> seen;
    for (size_t at = kMoveHeader; data && at + sizeof(uint64_t) <= size; at += sizeof(uint64_t)) {
        uint64_t v;
        std::memcpy(&v, data + at, sizeof(v));
        if (v && seen.insert(v).second) ids.push_back(Id(v));
    }
    return ids;
}

bool valid_move_body(const std::byte* data, size_t size) {
    return data && size > kMoveHeader && (size - kMoveHeader) % sizeof(uint64_t) == 0 && uint8_t(data[0]) <= uint8_t(Handover::Now);
}


uint32_t move_wait_ms(const std::byte* data) {
    uint32_t ms;
    std::memcpy(&ms, data + 1, sizeof(ms));
    return ms;
}

} // namespace

struct Server::Peer {
    struct HeldRelease {
        Id id;
        uint32_t number;
        uint64_t seq;
    };
    // Waiting in order for the frame budget: an element, a value, a hide, a frame or a join step.
    struct Send {
        enum class Kind : uint8_t { Element, Set, Hide, Frame, Snapshot, CatchUp, Joined } kind;
        Id id;
        TypeId type = kNoType;
        bool keep = false;
        uint64_t label = 0;
        std::vector<std::byte> bytes;
    };
    uint64_t serial = 0;
    std::shared_ptr<Link> link;
    Lanes lanes;
    FrameWriter& out = lanes.lane(Lane::Messages);
    Stage stage = Stage::Attached;
    bool skipping = false, counts_changed = false;
    uint64_t key = 0, epoch = 0, joined_step = 0, batch_seq = 0, batch_seal = 0, join_since = 0, snap_base = 0;
    uint64_t input_sent = 0, input_acked = 0;
    bool input_ready = false;
    std::vector<Id> batch_ids;
    uint32_t snap_next = kBuckets;
    // The Hello that runs again once its pairing is on disk.
    std::vector<std::byte> hello;
    uint16_t device = 0;
    Id viewer, device_element;
    IdSet held, anchors, queued, needed;
    std::vector<Id> anchor_list;
    std::deque<Send> sends;
    size_t types_sent = 0;
    uint64_t registry_seen = 0;
    Acked ack_sent;
    std::vector<HeldRelease> releases;
    SendQueue state_q, live_q;
    ValueSteps steps;
    BucketSums held_sums;
    std::unordered_set<Hash128, Hash128Hash> pushed;

    // From its Welcome until its link closes, failed links included until cleanup.
    bool in_session() const { return stage == Stage::Joining || stage == Stage::Live || stage == Stage::Failed; }
    bool streaming() const { return stage == Stage::Joining || stage == Stage::Live; }
    bool joining() const { return stage == Stage::Joining; }
    bool open() const { return stage != Stage::Closed; }
};

// Frames from every link in arrival order, each after its link's serial, for the next step.
struct Server::Rx {
    // Over the unapplied cap a link is read only to finish its open batch, so TCP slows the sender.
    struct Source {
        uint64_t serial = 0;
        std::shared_ptr<Link> link;
        std::vector<std::byte> partial;
        std::mutex mu;
        size_t in_inbox = 0, waiting = 0;
        bool paused = false, in_batch = false, finishing = false;
    };
    std::mutex mu;
    std::vector<std::shared_ptr<Source>> sources;
    std::vector<std::byte> inbox;
    size_t cap = 0, chunk = 0;
    int wake[2] = {-1, -1};
    std::atomic<bool> stop{false};
    std::thread thread;

    void receive(Source& s) {
        std::lock_guard<std::mutex> g(s.mu);
        size_t room = 0;
        {
            std::lock_guard<std::mutex> g2(mu);
            size_t held = s.in_inbox + s.waiting;
            if (held >= cap && !s.finishing) {
                s.paused = true;
                return;
            }
            room = held < cap ? cap - held : chunk;
        }
        s.link->recv_upto(s.partial, room);
        std::lock_guard<std::mutex> g2(mu);
        each_raw_frame(s.partial, [&](const std::byte* f, size_t n) { take(s, f, n); });
    }

    void take(Source& s, const std::byte* f, size_t n) {
        size_t before = s.in_inbox + s.waiting;
        append_inbox(inbox, s.serial, f, n);
        s.in_inbox += n;
        Msg kind = frame_kind(f);
        if (kind == Msg::WriteBegin) s.in_batch = true;
        if (kind == Msg::WriteEnd) s.in_batch = s.finishing = false;
        if (before < cap && before + n >= cap) s.finishing = s.in_batch;
    }

    // Reads each link that has a descriptor as its data arrives.
    void run() {
        std::vector<pollfd> fds;
        std::vector<std::shared_ptr<Source>> polled;
        while (!stop) {
            fds.assign(1, pollfd{wake[0], POLLIN, 0});
            polled.clear();
            {
                std::lock_guard<std::mutex> g(mu);
                for (auto& s : sources)
                    if (s->link->fd() >= 0 && s->link->up() && !s->paused) {
                        fds.push_back(pollfd{s->link->fd(), POLLIN, 0});
                        polled.push_back(s);
                    }
            }
            if (::poll(fds.data(), nfds_t(fds.size()), kReceiverPollMs) <= 0) continue;
            if (fds[0].revents) {
                char buf[kWakeDrainBytes];
                while (::read(wake[0], buf, sizeof(buf)) > 0) {
                }
            }
            for (size_t i = 0; i < polled.size(); ++i)
                if (fds[i + 1].revents) receive(*polled[i]);
        }
    }
};

Server::Server(World& w, uint64_t board_id, Timing timing) : w_(w), s_(w.store()), board_(board_id), timing_(timing), rx_(std::make_shared<Rx>()) {
    register_framework(w_);
    t_paired_ = w_.component<Paired>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_pending_ = w_.component<PendingRequest>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_held_ = w_.component<HeldPayload>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_decided_ = w_.component<HeldDecision>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_auth_ = w_.type<Authority>();
    t_over_ = w_.type<OverrideOf>();
    t_aud_ = w_.type<Audience>();
    t_live_ = w_.type<LiveSync>();
    t_place_ = w_.type<Placement>();
    std::random_device rd;
    run_ = (uint64_t(rd()) << 32) ^ rd() ^ uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    if (!run_) run_ = 1;
    rx_->cap = timing_.receive_backlog;
    rx_->chunk = timing_.chunk_bytes;
    w_.query<const Authority>().each([&](Id id, const Authority& a) { moved_[id.v] = a; });
    w_.query<const OverrideOf>().each([&](Id id, const OverrideOf& o) {
        overrides_[{o.target.v, o.viewer.v}] = id;
        override_key_[id.v] = {o.target.v, o.viewer.v};
    });
    w_.query<const HeldDecision>().each([&](Id id, const HeldDecision& d) { decisions_[{d.requester, d.req, d.digest}] = id; });
    w_.payloads();
    each_element(s_, [&](Id id) {
        index_.add(id);
        each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { note_payloads(owner_of(id), s_.type(t), v); });
    });
    restore_pending();
    hook_begin_ = w_.on_step_begin([this](World&) { step_begin(); });
    hook_publish_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
    end_saved_connections();
    open_wake_pipe(rx_->wake);
    rx_->thread = std::thread([rx = rx_.get()] { rx->run(); });
}

Server::~Server() {
    rx_->stop = true;
    wake_receiver();
    if (rx_->thread.joinable()) rx_->thread.join();
    for (auto& s : rx_->sources) s->link->on_arrival(nullptr);
    for (int fd : rx_->wake)
        if (fd >= 0) ::close(fd);
    w_.remove_hook(hook_begin_);
    w_.remove_hook(hook_publish_);
}

// Requests held when the node stopped, messaged again once each device says what it applied.
void Server::restore_pending() {
    std::vector<std::pair<Id, PendingRequest>> all;
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) { all.push_back({e, pr}); });
    for (auto& [e, pr] : all) {
        next_order_ = std::max(next_order_, pr.order + 1);
        if (pr.req & kStaleWrite) next_stale_ = std::max(next_stale_, pr.req & ~kStaleWrite);
        if (pr.requester == kNodeDevice) w_.resume_requests(pr.req + 1);
        switch (pr.stage) {
        case RequestStage::Sent:
            pr.stage = RequestStage::Waiting;
            put_pending(e, pr);
            waiting_[pr.owner][pr.order] = e;
            break;
        case RequestStage::Waiting:
            if (pr.op == ReqOp::Move) queued_moves_[pr.order] = e;
            else waiting_[pr.owner][pr.order] = e;
            break;
        case RequestStage::Moving:
            if (!track_move(e, pr)) {
                broken_moves_.push_back(e);
                targets_gone_ = true;
            }
            break;
        case RequestStage::Answered: answered_[pr.requester].push_back(e); break;
        }
    }
}

size_t Server::connected() const {
    size_t n = 0;
    for (auto& p : peers_) n += p->in_session();
    return n;
}

bool Server::send_input(uint16_t device_number, const input::Input& record) {
    if (!input::valid(record) || (record.flags & input::kPredicted) || record.kind == input::Kind::NotDelivered) return false;
    input::Input local = record;
    if (!local.origin_seq) local.origin_seq = local.seq ? local.seq : ++next_node_input_seq_;
    Peer* owner = peer_of(device_number);
    if (!paired_element(device_number) || !owner || owner->stage != Stage::Live ||
        (local.target && (!s_.alive(local.target) || owner_of(local.target) != device_number))) {
        notify_input_not_delivered(local);
        return false;
    }
    return device(device_number).input_out.try_push(local, timing_.input_backlog);
}

Id Server::viewer_of(uint16_t device) const {
    World& world = const_cast<World&>(w_);
    Id device_element;
    world.query<const Connection>().each([&](Id id, const Connection& c) {
        if (c.device == device) device_element = id;
    });
    if (!device_element) return {};
    for (Id child : world.kids(device_element)) {
        if (world.get<ViewState>(child) && authority_of(world, child).device == device) return child;
    }
    return {};
}

Id Server::paired_element(uint16_t device) const {
    Id found;
    World& world = const_cast<World&>(w_);
    world.query<const Paired>().each([&](Id id, const Paired&) {
        const Connection* connection = world.get<Connection>(id);
        if (connection && connection->device == device) found = id;
    });
    return found;
}

Paired Server::paired(uint16_t device) const {
    Id element = paired_element(device);
    const Paired* pr = element ? const_cast<World&>(w_).get<Paired>(element) : nullptr;
    return pr ? *pr : Paired{};
}

void Server::put_paired(uint16_t device, const Paired& pr) {
    if (Id element = paired_element(device)) {
        w_.set(element, pr);
        w_.collect(as(kNodeDevice));
    }
}

// The node's view of a device across its connections, starting from what was saved.
Server::Device& Server::device(uint16_t d) {
    Device& entry = devices_[d];
    if (!entry.known) {
        Paired pr = paired(d);
        entry.applied = pr.last_seq;
        entry.msgs_in = pr.msgs_in;
        entry.durable = Acked{0, pr.last_seq, pr.msgs_in};
        entry.out.resume(pr.msgs_out);
        entry.known = true;
    }
    return entry;
}

void Server::attach(std::unique_ptr<Link> link) {
    auto p = std::make_unique<Peer>();
    p->serial = ++next_serial_;
    p->link = std::shared_ptr<Link>(std::move(link));
    attach_receiver(*p);
    peers_.push_back(std::move(p));
}

// Links without a descriptor report arrivals on the sender's thread, through a weak callback.
void Server::attach_receiver(Peer& p) {
    auto src = std::make_shared<Rx::Source>();
    src->serial = p.serial;
    src->link = p.link;
    {
        std::lock_guard<std::mutex> g(rx_->mu);
        rx_->sources.push_back(src);
    }
    if (p.link->fd() >= 0) return wake_receiver();
    std::weak_ptr<Rx> rx = rx_;
    std::weak_ptr<Rx::Source> weak = src;
    p.link->on_arrival([rx, weak] {
        auto r = rx.lock();
        auto s = weak.lock();
        if (r && s) r->receive(*s);
    });
    rx_->receive(*src);
}

void Server::wake_receiver() {
    char c = 1;
    if (rx_->wake[1] >= 0) [[maybe_unused]] auto n = ::write(rx_->wake[1], &c, 1);
}

void Server::take_inbox() {
    std::vector<std::byte> inbox;
    {
        std::lock_guard<std::mutex> g(rx_->mu);
        inbox.swap(rx_->inbox);
        for (auto& s : rx_->sources) {
            s->waiting += s->in_inbox;
            s->in_inbox = 0;
        }
    }
    for (size_t off = 0; off + kSerialBytes + kLengthBytes <= inbox.size();) {
        Arrived a;
        std::memcpy(&a.serial, inbox.data() + off, kSerialBytes);
        const std::byte* frame = inbox.data() + off + kSerialBytes;
        uint32_t len = frame_length(frame);
        a.frame.assign(frame, frame + kLengthBytes + len);
        off += kSerialBytes + kLengthBytes + len;
        if (len) arrived_.push_back(std::move(a));
    }
}

// Recounts what each link has waiting and reads again the paused ones back under the cap.
void Server::settle_received() {
    std::unordered_map<uint64_t, size_t> waiting;
    for (const Arrived& a : arrived_) waiting[a.serial] += a.frame.size();
    std::vector<std::shared_ptr<Rx::Source>> resume;
    bool wake = false;
    {
        std::lock_guard<std::mutex> g(rx_->mu);
        for (auto& s : rx_->sources) {
            auto it = waiting.find(s->serial);
            s->waiting = it == waiting.end() ? 0 : it->second;
            if (!s->paused || s->in_inbox + s->waiting >= rx_->cap) continue;
            s->paused = false;
            if (s->link->fd() >= 0) wake = true;
            else resume.push_back(s);
        }
    }
    if (wake) wake_receiver();
    for (auto& s : resume) rx_->receive(*s);
}

size_t Server::unapplied() const {
    std::lock_guard<std::mutex> g(rx_->mu);
    size_t n = 0;
    for (auto& s : rx_->sources) n += s->in_inbox + s->waiting;
    return n;
}

Server::Peer* Server::peer_by_serial(uint64_t serial) {
    for (auto& p : peers_)
        if (p->serial == serial) return p.get();
    return nullptr;
}

Server::Peer* Server::peer_of(uint16_t device) {
    for (auto& p : peers_)
        if (p->in_session() && p->device == device) return p.get();
    return nullptr;
}

bool Server::away(uint16_t device) { return device != kNodeDevice && !peer_of(device); }

// All the device sent is on disk here, so a move from it completes at its last acknowledged write.
bool Server::settled(uint16_t device_number) {
    Device& d = device(device_number);
    return d.durable.batches >= d.applied;
}

void Server::advance_durable() {
    uint64_t durable = w_.durable_step();
    for (auto& [n, d] : devices_)
        while (!d.acks.empty() && d.acks.front().step <= durable) {
            d.durable = d.acks.front();
            d.acks.pop_front();
        }
}

// A peer whose link failed during publish is cleaned up here, between steps, then dropped.
void Server::drop_closed_peers() {
    for (auto& pp : peers_)
        if (pp->stage == Stage::Failed) cleanup(*pp);
    std::vector<uint64_t> gone;
    for (auto& pp : peers_)
        if (!pp->open()) {
            gone.push_back(pp->serial);
            pp->link->on_arrival(nullptr);
        }
    if (gone.empty()) return;
    {
        std::lock_guard<std::mutex> g(rx_->mu);
        auto& src = rx_->sources;
        src.erase(std::remove_if(src.begin(), src.end(), [&](auto& s) { return std::find(gone.begin(), gone.end(), s->serial) != gone.end(); }),
                  src.end());
    }
    auto from_gone = [&](const Arrived& a) { return std::find(gone.begin(), gone.end(), a.serial) != gone.end(); };
    arrived_.erase(std::remove_if(arrived_.begin(), arrived_.end(), from_gone), arrived_.end());
    peers_.erase(std::remove_if(peers_.begin(), peers_.end(), [](auto& p) { return !p->open(); }), peers_.end());
}

uint16_t Server::owner_of(Id id) const {
    auto it = moved_.find(id.v);
    return it == moved_.end() ? id.device() : it->second.device;
}

Id Server::override_for(Id id, Id viewer) const {
    auto it = overrides_.find({id.v, viewer.v});
    return it == overrides_.end() ? Id{} : it->second;
}

bool Server::allows(AudienceMode mode, Hash128 list, Id viewer) {
    if (mode == AudienceMode::Everyone) return true;
    const std::vector<uint64_t>* ids = lists_.get(w_, list);
    return listed_allows(mode, ids ? std::span<const uint64_t>(*ids) : std::span<const uint64_t>{}, viewer);
}

// The node's own records, never sent: overrides, held requests and held decisions.
bool Server::internal(Id id) const { return s_.has(id, t_pending_) || s_.has(id, t_over_) || s_.has(id, t_decided_); }

// Hidden when it or an ancestor is internal or has an audience excluding the viewer.
bool Server::visible(const Peer& p, Id id) {
    for (Id a = id; a; a = s_.parent(a)) {
        if (internal(a)) return false;
        if (auto* au = static_cast<const Audience*>(s_.get(a, t_aud_)))
            if (!allows(au->mode, au->viewers, p.viewer)) return false;
    }
    return true;
}

void Server::mark_dirty(Id id) {
    for (auto& p : peers_) p->held_sums.mark(id);
    for (auto& [d, dev] : devices_) dev.owned.mark(id);
}

uint64_t Server::bucket_sum(uint32_t b, Peer& p) {
    return bucket_hash(
        index_, w_, b, scratch_, [&](Id id) { return owner_of(id) != p.device && visible(p, id); },
        [&](Id id) { return override_for(id, p.viewer); });
}

uint64_t Server::owned_sum(uint32_t b, uint16_t device) {
    return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return owner_of(id) == device; });
}

float Server::step_rate() { return steps_per_second(w_, timing_.steps_per_second); }

void Server::step_begin() {
    drop_closed_peers();
    queue_node_requests();
    take_inbox();
    apply_arrived();
    settle_received();
    for (auto& pp : peers_)
        if (!pp->link->up() && pp->open()) cleanup(*pp);
    w_.set_author(as(kNodeDevice));
    advance_durable();
    // Hellos that waited for their pairing to reach the disk.
    for (auto& pp : peers_)
        if (pp->stage == Stage::Pairing) {
            std::vector<std::byte> hello = pp->hello;
            Reader r(hello.data(), hello.size());
            on_hello(*pp, r);
        }
    if (targets_gone_) answer_gone();
    // Moves go on as old owners go away or reach the deadline; queued ones start as their elements come free.
    advance_moves();
    start_queued_moves();
    // Requests follow elements that moved.
    std::vector<uint16_t> owners;
    owners.swap(rehomed_);
    for (uint16_t o : owners) dispatch_for(o);
}

// A request whose element is gone is answered Gone, whatever stage it waits in; so is a move any of whose elements went.
void Server::answer_gone() {
    targets_gone_ = false;
    std::vector<Id> gone;
    gone.swap(broken_moves_);
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) {
        if (pr.stage != RequestStage::Answered && !s_.alive(pr.target)) gone.push_back(e);
    });
    for (Id e : gone)
        if (const PendingRequest* pr = pending(e); pr && pr->stage != RequestStage::Answered) answer(e, Status::Gone, w_.step_number() + 1);
}

// Applies frames in arrival order, a batch once whole, and defers a link past its share.
void Server::apply_arrived() {
    size_t share = apply_share();
    std::unordered_set<uint64_t> deferred;
    std::unordered_map<uint64_t, size_t> used;
    std::vector<uint8_t> consumed(arrived_.size(), 0);
    std::deque<Arrived> rest;
    for (size_t i = 0; i < arrived_.size(); ++i) {
        if (consumed[i]) continue;
        Unit unit = unit_at(i);
        uint64_t serial = unit.serial;
        bool over = serial && used[serial] && used[serial] + unit.bytes > share;
        if (deferred.count(serial) || !unit.whole || over) {
            deferred.insert(serial);
            rest.push_back(std::move(arrived_[i]));
            continue;
        }
        used[serial] += unit.bytes;
        apply_unit(unit, consumed);
    }
    arrived_.swap(rest);
    save_counts();
}

// The step's apply budget, split evenly between the links that sent something.
size_t Server::apply_share() const {
    std::unordered_set<uint64_t> links;
    for (const Arrived& a : arrived_)
        if (a.serial) links.insert(a.serial);
    return timing_.apply_budget / std::max<size_t>(1, links.size());
}

// The frame at i, or for a WriteBegin, its link's frames through the WriteEnd, if that has arrived.
Server::Unit Server::unit_at(size_t i) const {
    Unit unit{arrived_[i].serial, {i}, arrived_[i].frame.size(), kind_of(arrived_[i].frame) != Msg::WriteBegin};
    for (size_t j = i + 1; !unit.whole && j < arrived_.size(); ++j)
        if (arrived_[j].serial == unit.serial) {
            unit.frames.push_back(j);
            unit.bytes += arrived_[j].frame.size();
            unit.whole = kind_of(arrived_[j].frame) == Msg::WriteEnd;
        }
    return unit;
}

// A unit's frames in order, from its link's peer, or from node code at serial 0.
void Server::apply_unit(const Unit& unit, std::vector<uint8_t>& consumed) {
    Peer* p = unit.serial ? peer_by_serial(unit.serial) : nullptr;
    for (size_t k : unit.frames) {
        consumed[k] = 1;
        if (p || !unit.serial) apply_frame(p, arrived_[k].frame);
    }
}

// Counts this step moved are saved with the pairing.
void Server::save_counts() {
    for (auto& pp : peers_) {
        if (!pp->counts_changed) continue;
        pp->counts_changed = false;
        Device& d = device(pp->device);
        Paired pr = paired(pp->device);
        pr.last_seq = d.applied;
        pr.msgs_in = d.msgs_in;
        put_paired(pp->device, pr);
    }
}

void Server::apply_frame(Peer* p, const std::vector<std::byte>& frame) {
    Reader r(frame.data() + kHeaderBytes, frame.size() - kHeaderBytes);
    if (!p) return route(read_request(r, kNodeDevice));
    handle(*p, kind_of(frame), r);
}

void Server::handle(Peer& p, Msg kind, Reader& r) {
    if (!p.open() || (!p.in_session() && kind != Msg::Hello)) return;
    if (p.skipping && batched(kind)) return;
    switch (kind) {
    case Msg::Hello: return on_hello(p, r);
    case Msg::WriteBegin: return on_write_begin(p, r);
    case Msg::WriteEnd: return on_write_end(p);
    case Msg::Create: return on_create(p, r);
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove: return on_state_op(p, kind, r);
    case Msg::Live: return on_live(p, r);
    case Msg::Reliable: return on_reliable(p, r);
    case Msg::Ack: return on_ack(p, r);
    case Msg::InputBatch:
        if (p.stage == Stage::Live) return on_input_batch(p, r);
        return;
    case Msg::InputAck:
        if (p.stage == Stage::Live) return on_input_ack(p, r);
        return;
    case Msg::Summary: return on_summary(p, r);
    case Msg::GroupHashes: return on_group_hashes(p, r);
    case Msg::BucketData: return on_bucket_data(p, r);
    case Msg::WantGroup: return on_want_group(p, r);
    case Msg::WantBuckets: return on_want_buckets(p, r);
    case Msg::BlobWant: return on_blob_want(p, r);
    case Msg::BlobChunk: return on_blob_chunk(p, r);
    default: return;
    }
}

Id Server::find_paired(uint64_t key) {
    Id device_element;
    w_.query<const IPad>().each([&](Id id, const IPad& ipad) {
        const Connection* connection = w_.get<Connection>(id);
        if (!connection) return;
        if (connection->device >= s_.next_device) s_.next_device = uint32_t(connection->device) + 1;
        if (ipad.id == key) device_element = id;
    });
    return device_element;
}

// A first pairing creates the node-owned device and fixed input parts, plus iPad-owned screen and view.
Id Server::pair(uint64_t key) {
    uint16_t device = uint16_t(s_.next_device++);
    w_.set_author(as(kNodeDevice));
    Id device_element = s_.create();
    w_.set(device_element, Connection{device, 0, 0, 0, w_.step_number()});
    w_.set(device_element, IPad{key});
    w_.set(device_element, Paired{});

    Id screen = s_.create(device_element);
    w_.add<OutputPort>(screen);
    w_.set(screen, Screen{});
    Id touch = s_.create(device_element);
    w_.add<InputSource>(touch);
    w_.set(touch, InputCategory{input::Source::Finger});
    w_.set(touch, InputBinding{{}, InputBindingTarget::UnderPointer});
    Id pencil = s_.create(device_element);
    w_.add<InputSource>(pencil);
    w_.set(pencil, InputCategory{input::Source::Pencil});
    w_.set(pencil, InputBinding{{}, InputBindingTarget::UnderPointer});
    w_.collect(as(kNodeDevice));

    w_.set_author(as(device));
    Id viewer = s_.create(device_element);
    w_.set(viewer, ViewState{});
    w_.collect(as(device));

    w_.set_author(as(kNodeDevice));
    w_.set(screen, ScreenView{viewer});
    w_.collect(as(kNodeDevice));
    complete_move(viewer, device);
    complete_move(screen, device);
    return device_element;
}

// What an iPad says when it connects.
struct Server::Hello {
    uint16_t protocol = 0;
    uint64_t key = 0, last_run = 0, since = 0, resume_base = 0;
    uint32_t resume_next = 0, caps = 0;
    uint64_t node_applied = 0, node_saved = 0, types_held = 0, world_seal = 0, board = 0, input_applied = 0;
};

Server::Hello Server::read_hello(Reader& r) {
    Hello h;
    h.protocol = r.u16();
    h.key = r.u64();
    h.last_run = r.u64();
    h.since = r.u64();
    h.resume_base = r.u64();
    h.resume_next = r.u32();
    h.caps = r.u32();
    h.node_applied = r.u64();
    h.node_saved = r.u64();
    h.types_held = r.u64();
    h.world_seal = r.u64();
    h.board = r.u64();
    h.input_applied = r.u64();
    return h;
}

// A Hello starts a session once the device's number is on disk, then the device catches up.
void Server::on_hello(Peer& p, Reader& r) {
    Reader frame = r;
    Hello h = read_hello(r);
    if (r.failed() || h.protocol != kProtocol || !h.key) return close_link(p);
    if (h.board && h.board != board_) return refuse(p, Refusal::OtherBoard);
    Id device_element = find_paired(h.key);
    bool fresh_pairing = !device_element;
    if (fresh_pairing) device_element = pair(h.key);
    const Connection* connection = w_.get<Connection>(device_element);
    if (!connection || !w_.get<Paired>(device_element)) return close_link(p);
    Device& d = device(connection->device);
    if (h.last_run == run_ && h.input_applied > d.input_out.last()) return close_link(p);
    close_others(p, h.key);
    p.key = h.key;
    if (fresh_pairing) d.paired_after = w_.step_number() + 1;
    p.hello.clear();
    if (d.paired_after > w_.durable_step()) return wait_for_pairing(p, frame);
    if (!start_session(p, device_element, h)) return close_link(p);
    d.input_out.welcomed(h.input_applied);
    p.input_sent = p.input_acked = h.input_applied;
    p.input_ready = false;
    open_connection(p, h.caps);
    acknowledged(p.device, h.node_saved);
    welcome(p, h, !fresh_pairing && h.last_run == run_);
    resume_traffic(p);
}

// A device's newer link replaces its older ones.
void Server::close_others(const Peer& p, uint64_t key) {
    for (auto& other : peers_)
        if (other.get() != &p && other->key == key && other->open()) close_link(*other);
}

// The Hello runs again once the new pairing is on disk.
void Server::wait_for_pairing(Peer& p, Reader frame) {
    w_.need_durable();
    size_t n = frame.left();
    const std::byte* bytes = frame.raw(n);
    p.hello.assign(bytes, bytes + n);
    p.stage = Stage::Pairing;
}

// A new session epoch, with numbering past what either side applied.
bool Server::start_session(Peer& p, Id device_element, const Hello& h) {
    const Paired* saved = w_.get<Paired>(device_element);
    const Connection* connection = w_.get<Connection>(device_element);
    if (!saved || !connection) return false;
    Id viewer = viewer_of(connection->device);
    if (!viewer) return false;
    Paired pr = *saved;
    Device& d = device(connection->device);
    pr.epoch += 1;
    d.out.resume(std::max(pr.msgs_out, h.node_applied));
    pr.msgs_out = d.out.last();
    if (h.node_saved < pr.msgs_acked) {
        pr.msgs_acked = h.node_saved;
        redeliver(connection->device);
    }
    w_.set(device_element, pr);
    p.device = connection->device;
    p.viewer = viewer;
    p.device_element = device_element;
    p.epoch = pr.epoch;
    p.joined_step = w_.step_number();
    p.stage = Stage::Joining;
    return true;
}

// The device's connection and capabilities are set, then code's on_join runs.
void Server::open_connection(Peer& p, uint32_t caps) {
    w_.set_author(as(kNodeDevice));
    w_.set(p.device_element, Connection{p.device, 1, 0, 0, w_.step_number()});
    w_.set(p.device_element, GpuFeatures{caps});
    w_.collect(as(kNodeDevice));

    if (on_join) on_join(w_, p.viewer);
    w_.flush();
    w_.collect(as(kNodeDevice));
}

// Unacknowledged messages go again, held requests and answers follow, payload asks start over.
void Server::resume_traffic(Peer& p) {
    device(p.device).out.each(
        [&](uint64_t seq, Msg kind, const std::vector<std::byte>& body) { write_reliable(p.out, p.epoch, seq, kind, body.data(), body.size()); });
    dispatch_for(p.device);
    deliver_answers(p.device);
    for (auto& [h, m] : missing_)
        if (m.device == p.device) m.asked = 0;
}

// What lost node messages asked a wiped or restored device is asked again.
void Server::redeliver(uint16_t device_number) {
    std::vector<Id> asked;
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) {
        if (pr.owner == device_number && pr.stage != RequestStage::Answered) asked.push_back(e);
    });
    for (Id e : asked) {
        forget_messages(e);
        PendingRequest pr = *pending(e);
        if (pr.stage != RequestStage::Sent) continue;
        pr.stage = RequestStage::Waiting;
        put_pending(e, pr);
        waiting_[pr.owner][pr.order] = e;
    }
    for (auto& [v, h] : handoffs_)
        if (h.asked.erase(device_number)) forget_message(device(device_number), Id(v));
}

// Welcome, new registry entries, then a catch-up, the rest of a snapshot, or a new one.
void Server::welcome(Peer& p, const Hello& h, bool same_run) {
    uint64_t since = same_run ? h.since : 0, resume_base = same_run ? h.resume_base : 0;
    p.ack_sent = device(p.device).durable;
    write_welcome(p, h.world_seal);
    p.types_sent = size_t(std::min<uint64_t>(same_run ? h.types_held : 0, s_.type_count()));
    p.registry_seen = s_.registry_revision;
    send_types(p);
    bool catch_up = since && changes_.covers(since);
    bool resume = !catch_up && resume_base && h.resume_next < kBuckets && changes_.covers(resume_base);
    // Pushed payloads newer than the device's copy cannot be there, so they go to it.
    p.joined_step = catch_up ? since : resume ? resume_base : w_.step_number();
    if (catch_up) send_catch_up(p, since);
    else if (resume) send_snapshot(p, resume_base, h.resume_next);
    else send_snapshot(p, w_.step_number() + 1, 0);
}

// Who the device is, its session, how far the node has its writes, and its copies newer than the device's world.
void Server::write_welcome(Peer& p, uint64_t world_seal) {
    Device& d = device(p.device);
    p.out.begin(Msg::Welcome);
    p.out.w.u16(p.device);
    p.out.w.u64(run_);
    p.out.w.u64(board_);
    p.out.w.u64(w_.step_number());
    p.out.w.id(p.viewer);
    p.out.w.u64(s_.next_counter(p.device));
    p.out.w.u64(p.epoch);
    p.out.w.u64(d.applied);
    p.out.w.u64(d.msgs_in);
    p.out.w.u64(d.durable.batches);
    p.out.w.u64(d.durable.msgs);
    p.out.w.u64(d.last_seal);
    std::vector<Id> newer;
    for (auto& [seal, ids] : d.after_save)
        if (seal > world_seal) newer.insert(newer.end(), ids.begin(), ids.end());
    p.out.w.u32(uint32_t(newer.size()));
    for (Id id : newer) p.out.w.id(id);
    p.out.w.u64(d.input_in.applied());
    p.out.end();
}

// New registry entries, and entries changed since the peer last heard, such as a field's delivery.
void Server::send_types(Peer& p) {
    for (TypeId t = 0; t < s_.type_count(); ++t) {
        bool fresh = t >= p.types_sent, changed = s_.type(t).revision > p.registry_seen;
        if ((!fresh && !changed) || (s_.type(t).flags & kTypeDead)) continue;
        p.out.begin(Msg::TypeDef);
        write_typedef(s_, t, p.out.w);
        p.out.end();
    }
    p.types_sent = s_.type_count();
    p.registry_seen = s_.registry_revision;
}

// A batch opens with its number, its seal, and the last seal the device's saved world holds.
void Server::on_write_begin(Peer& p, Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64(), seal = r.u64(), saved = r.u64();
    Device& d = device(p.device);
    std::erase_if(d.after_save, [&](const auto& batch) { return batch.first <= saved; });
    p.skipping = epoch != p.epoch || (seq && seq <= d.applied);
    p.batch_seq = p.skipping ? 0 : seq;
    p.batch_seal = seal;
    p.batch_ids.clear();
}

// A whole batch is applied: count it, then finish releases that waited for it.
void Server::on_write_end(Peer& p) {
    Device& d = device(p.device);
    if (!p.skipping && p.batch_seq) {
        d.applied = p.batch_seq;
        p.counts_changed = true;
        d.last_seal = std::max(d.last_seal, p.batch_seal);
        d.after_save.push_back({p.batch_seal, std::move(p.batch_ids)});
    }
    p.skipping = false;
    p.batch_seq = 0;
    std::vector<Peer::HeldRelease> held;
    held.swap(p.releases);
    for (auto& h : held) {
        auto it = moving_.find(h.id.v);
        Authority a = authority_of(w_, h.id);
        if (it == moving_.end() || a.device != p.device || a.number != h.number) continue;
        if (h.seq <= d.applied) handed_over(it->second, h.id, p.device);
        else p.releases.push_back(h);
    }
}

// A numbered message from the device's current session, applied once.
void Server::on_reliable(Peer& p, Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64();
    Msg kind = Msg(r.u8());
    Device& d = device(p.device);
    if (r.failed() || epoch != p.epoch || seq <= d.msgs_in) return;
    d.msgs_in = seq;
    p.counts_changed = true;
    switch (kind) {
    case Msg::Request: return on_request(p, r);
    case Msg::Result: return on_result(p, r);
    case Msg::Release: return on_release(p, r);
    default: return;
    }
}

void Server::on_ack(Peer& p, Reader& r) {
    r.u64();
    uint64_t upto = r.u64();
    if (!r.failed()) acknowledged(p.device, upto);
}

// A device batch is decoded before anything is delivered, then its new records apply once in sequence.
void Server::on_input_batch(Peer& p, Reader& r) {
    if (r.left() > input_batch_limit(timing_)) return close_link(p);
    std::vector<input::Input> records;
    if (!input::decode(r, records) || !r.done()) return;
    Device& d = device(p.device);
    for (const input::Input& record : records) {
        if (record.seq <= d.input_in.applied()) continue;
        if (record.origin_device != p.device || record.kind == input::Kind::NotDelivered) return close_link(p);
        if (record.seq != d.input_in.applied() + 1) break;
        if (record.target) {
            if (!s_.alive(record.target)) {
                if (!notify_input_not_delivered(record) || !d.input_in.accept(record.seq, record)) break;
                continue;
            }
            uint16_t owner = owner_of(record.target);
            if (owner != kNodeDevice) {
                Peer* target = peer_of(owner);
                if (!target || target->stage != Stage::Live) {
                    if (!notify_input_not_delivered(record) || !d.input_in.accept(record.seq, record)) break;
                    continue;
                }
                break;
            }
        }
        if (!on_input) break;
        on_input(w_, p.device, record);
        if (!d.input_in.accept(record.seq, record)) break;
    }
    queue_input_ack(p);
}

// A cumulative acknowledgement frees the node-to-device stream; an unchanged mark asks for a resend.
void Server::on_input_ack(Peer& p, Reader& r) {
    uint64_t upto = r.u64();
    if (r.failed() || !r.done() || upto < p.input_acked || upto > p.input_sent) return;
    Device& d = device(p.device);
    d.input_out.ack(upto);
    p.input_acked = upto;
    if (upto < p.input_sent) p.input_sent = upto;
    p.input_ready = true;
}

void Server::queue_input_ack(Peer& p) {
    if (p.stage != Stage::Live) return;
    FrameWriter& f = p.lanes.lane(Lane::Input);
    f.begin(Msg::InputAck);
    f.w.u64(device(p.device).input_in.applied());
    f.end();
}

bool Server::notify_input_not_delivered(const input::Input& record) {
    if (!record.source) return false;
    input::InputNotDelivered event;
    event.origin_device = record.origin_device;
    event.origin_seq = record.origin_seq ? record.origin_seq : record.seq;
    event.step = record.step;
    event.source = record.source;
    event.target = record.target;
    if (event.origin_device == kNodeDevice) {
        if (!w_.alive(event.source)) return false;
        w_.emit(event.source, event);
        return true;
    }
    if (!paired_element(event.origin_device)) return false;
    input::Input notice;
    notice.kind = input::Kind::NotDelivered;
    notice.origin_device = event.origin_device;
    notice.origin_seq = event.origin_seq;
    notice.step = event.step;
    notice.source = event.source;
    notice.target = event.target;
    return device(event.origin_device).input_out.try_push(notice, timing_.input_backlog);
}

// Node input waits until the client confirms it has received Joined on this session.
void Server::send_inputs(Peer& p) {
    if (p.stage != Stage::Live || !p.input_ready) return;
    Device& d = device(p.device);
    std::span<const input::Input> records = d.input_out.after(p.input_sent);
    if (records.empty()) return;
    size_t batch_budget = input_batch_budget(timing_);
    size_t max_records = std::max<size_t>(1, (batch_budget - kHeaderBytes) / sizeof(input::Input));
    if (records.size() > max_records) records = records.first(max_records);
    Writer body;
    size_t count = input::encode_prefix(body, records, batch_budget - kHeaderBytes);
    if (!count) {
        count = 1;
        input::encode(body, records.first(count));
    }
    FrameWriter& f = p.lanes.lane(Lane::Input);
    f.begin(Msg::InputBatch);
    f.w.raw(body.buf().data(), body.size());
    f.end();
    p.input_sent = records[count - 1].seq;
    d.input_out.sent(p.input_sent);
}

// Node messages the device applied: answers delivered are done, requests wait for replies.
void Server::acknowledged(uint16_t device_number, uint64_t upto) {
    Device& d = device(device_number);
    Paired pr = paired(device_number);
    if (upto <= pr.msgs_acked) return;
    pr.msgs_acked = upto;
    put_paired(device_number, pr);
    d.out.ack(upto);
    std::vector<Id> done;
    for (auto it = d.carries.begin(); it != d.carries.end();) {
        if (it->first > upto) {
            ++it;
            continue;
        }
        const PendingRequest* cur = pending(it->second);
        auto of = d.message_of.find(it->second.v);
        bool current = of != d.message_of.end() && of->second == it->first;
        if (cur && current && cur->stage == RequestStage::Answered) done.push_back(it->second);
        it = d.carries.erase(it);
    }
    for (Id e : done) drop_pending(e);
}

// A peer's new ids and never-saved elements may exist, but one deleted here gets its delete back.
bool Server::accept_new(Peer& p, Id id, const Reader& element) {
    if (s_.alive(id)) return owner_of(id) == p.device;
    if (!acceptable_new_id(s_, id, timing_.id_window)) return false;
    if (deleted_.has(id)) {
        queue_destroy(p, id);
        return false;
    }
    bool adopted = adopt_unsaved(p, id, element);
    return id.device() == p.device || adopted;
}

// A never-saved element comes back after a restart from its owner, with the authority it holds.
bool Server::adopt_unsaved(Peer& p, Id id, const Reader& element) {
    std::vector<std::byte> v;
    TypeId not_saved = s_.find_type(Reflect<save::NotSaved>::name);
    if (not_saved == kNoType || !encoded_component(s_, element, not_saved, v)) return false;
    if (!encoded_component(s_, element, t_auth_, v) || v.size() != sizeof(Authority)) return false;
    Authority a;
    std::memcpy(&a, v.data(), sizeof(a));
    if (a.device != p.device) return false;
    moved_[id.v] = a;
    return true;
}

void Server::on_create(Peer& p, Reader& r) {
    Reader peek = r;
    Id id = peek.id(), parent = peek.id();
    if (!accept_new(p, id, r)) {
        skip_element(r);
        return;
    }
    bool fresh = !s_.alive(id);
    if (!may_upload(p, id, parent, fresh)) {
        skip_element(r);
        Incoming q;
        q.requester = p.device;
        q.op = fresh ? ReqOp::Create : ReqOp::Set;
        q.target = id;
        q.parent = parent;
        if (fresh) deleted_.set(id, true);
        return refuse_owner_write(p, q);
    }
    if (p.batch_seq) p.batch_ids.push_back(id);
    w_.set_author(as(p.device));
    apply_element(w_, r);
    if (fresh) index_.add(id);
    p.held.set(id, true);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    hold_named_parent(p, parent);
    fix_authority(id);
    each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { note_payloads(p.device, s_.type(t), v); });
}

// Access lets a peer make its element as sent: add-child for a new one; change, and add-child on a new parent, for one held.
bool Server::may_upload(const Peer& p, Id id, Id parent, bool fresh) {
    if (fresh) return access_allows(w_, ReqOp::Create, id, kNoType, parent, p.device);
    ReqOp op = parent == s_.parent(id) ? ReqOp::Set : ReqOp::Parent;
    return access_allows(w_, op, id, kNoType, parent, p.device);
}

// A write its owner made that Access refuses is a notice to the owner, which takes the node's copy back.
void Server::refuse_owner_write(Peer& p, Incoming& q) {
    q.req = kStaleWrite | ++next_stale_;
    answer_now(q, Status::Refused);
    send_node_copy(p, q.target);
}

// The element as the node holds it, for its owner to take over its own; one the node does not hold goes.
void Server::send_node_copy(Peer& p, Id id) {
    if (!s_.alive(id)) return queue_destroy(p, id);
    FrameWriter f;
    f.begin(Msg::Revert);
    f.w.id(id);
    f.end();
    queue_frame(p, f);
    p.queued.set(id, true);
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Element, id, kNoType, false, w_.step_number() + 1, {}});
}

bool Server::read_state_op(Msg kind, Reader& r, Incoming& q, uint32_t& number, std::vector<std::byte>& value) {
    q.target = r.id();
    switch (kind) {
    case Msg::Destroy:
        q.op = ReqOp::Destroy;
        number = r.u32();
        break;
    case Msg::Parent:
        q.op = ReqOp::Parent;
        number = r.u32();
        q.parent = r.id();
        break;
    case Msg::Remove:
        q.op = ReqOp::Remove;
        q.type = r.u32();
        number = r.u32();
        break;
    default:
        q.type = r.u32();
        number = r.u32();
        if (q.type >= s_.meta.n || !unpack_value(r, s_.meta[q.type].size, value)) return false;
        q.data = value.data();
        q.size = value.size();
    }
    if (r.failed() || !s_.alive(q.target)) return false;
    return q.type == kNoType || (q.type < s_.meta.n && synced(s_, q.type) && q.type != t_auth_);
}

// An owner's write applies unless newer live values are held, and a stale one becomes a request.
void Server::on_state_op(Peer& p, Msg kind, Reader& r) {
    Incoming q;
    q.requester = p.device;
    uint32_t number = 0;
    std::vector<std::byte> value, buf;
    if (!read_state_op(kind, r, q, number, value)) return;
    TypeId sent_type = q.type;
    if (!upgrade_incoming(q, buf)) {
        w_.report("sync: a value of %s from device %u is in an old layout that cannot be converted; skipped", s_.type(sent_type).name.p, p.device);
        return;
    }
    Authority a = authority_of(w_, q.target);
    if (a.device != p.device || number < a.number) {
        if (stale_live(q.target, q.type)) return;
        q.req = kStaleWrite | ++next_stale_;
        route(q);
        return;
    }
    if (q.type != kNoType && !p.steps.state(q.target, q.type, write_step(p.batch_seq))) return;
    if (!permitted(q)) return refuse_owner_write(p, q);
    apply_owner_write(p, q, sent_type);
}

void Server::apply_owner_write(Peer& p, Incoming& q, TypeId sent_type) {
    if (p.batch_seq) p.batch_ids.push_back(q.target);
    w_.set_author(as(p.device));
    if (q.op == ReqOp::Set && q.type != sent_type) s_.remove(q.target, sent_type);
    if (q.op == ReqOp::Parent && !s_.set_parent(q.target, s_.alive(q.parent) ? q.parent : Id{})) {
        w_.report("sync: device %u's parent link for %llx would close a cycle; refused", p.device, (unsigned long long)q.target.v);
        queue_parent(p, q.target);
    } else if (q.op != ReqOp::Parent) {
        apply_request(q);
    }
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    if (q.op == ReqOp::Parent) hold_named_parent(p, q.parent);
    if (q.op == ReqOp::Set) note_payloads(p.device, s_.type(q.type), q.data);
}

// Latest values between batches, never older than what is held nor under an old authority number.
void Server::on_live(Peer& p, Reader& r) {
    LiveHeader h = read_live(r);
    if (r.failed() || h.epoch != p.epoch || !s_.alive(h.id)) return;
    Authority a = authority_of(w_, h.id);
    if (a.device != p.device || a.number != h.number) return;
    // Superseded by the owner's next batch, whose writes the node refuses with a notice.
    if (!access_allows(w_, ReqOp::Set, h.id, kNoType, {}, p.device)) return;
    std::vector<std::byte> value, buf;
    w_.set_author(as(p.device));
    for (uint32_t i = 0; i < h.count && !r.failed(); ++i) {
        TypeId t = r.u32();
        if (t >= s_.meta.n || !synced(s_, t) || t == t_auth_) {
            r.bytes();
            continue;
        }
        if (!unpack_value(r, s_.meta[t].size, value) || !p.steps.live(h.id, t, h.step)) continue;
        const void* v = value.data();
        TypeId to = upgrade(s_, t, v, buf);
        if (to == kNoType) continue;
        if (to != t) s_.remove(h.id, t);
        s_.add(h.id, to, s_.meta[to].size ? v : nullptr);
        note_payloads(p.device, s_.type(to), v);
    }
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
}

// Converts a Set in an older layout by field name to the latest, or returns false.
bool Server::upgrade_incoming(Incoming& q, std::vector<std::byte>& buf) {
    if (q.op != ReqOp::Set || q.type >= s_.meta.n || q.size != s_.meta[q.type].size) return true;
    const void* v = q.data;
    TypeId to = upgrade(s_, q.type, v, buf);
    if (to == kNoType) return false;
    q.type = to;
    q.data = static_cast<const std::byte*>(v);
    q.size = s_.meta[to].size;
    return true;
}

void Server::on_request(Peer& p, Reader& r) {
    Incoming q = read_request(r, p.device);
    if (r.failed()) return;
    std::vector<std::byte> buf;
    if (!upgrade_incoming(q, buf)) return answer_now(q, Status::Refused);
    if (q.op == ReqOp::Set && q.type < s_.meta.n && q.size == s_.meta[q.type].size) note_payloads(p.device, s_.type(q.type), q.data);
    route(q);
}

Server::Incoming Server::read_request(Reader& r, uint16_t requester) {
    Incoming q;
    q.req = r.u64();
    r.u16();
    q.requester = requester;
    q.op = ReqOp(r.u8());
    q.target = r.id();
    q.type = r.u32();
    q.parent = r.id();
    q.number = r.u32();
    q.device = r.u16();
    q.step = r.u64();
    auto [bytes, size] = r.bytes();
    q.data = bytes;
    q.size = size;
    return q;
}

// Node code's requests, framed like a device's, queue behind the frames arrived so far.
void Server::queue_node_requests() {
    std::vector<Request> reqs = w_.take_requests();
    if (reqs.empty()) return;
    FrameWriter f;
    std::vector<std::byte> entries;
    for (const Request& q : reqs) {
        f.w.clear();
        f.begin(Msg::Request);
        write_request(f.w, q, kNodeDevice, q.type);
        f.end();
        append_inbox(entries, 0, f.w.buf().data(), f.w.size());
    }
    std::lock_guard<std::mutex> g(rx_->mu);
    rx_->inbox.insert(rx_->inbox.end(), entries.begin(), entries.end());
}

// An owner's answer settles its request, or waits for one a restart lost.
void Server::on_result(Peer& p, Reader& r) {
    r.u64();
    Id e(r.u64());
    Status st = Status(r.u8());
    uint64_t step = r.u64();
    uint16_t requester = r.u16();
    uint64_t req = r.u64(), digest = r.u64();
    if (r.failed()) return;
    const PendingRequest* pr = pending(e);
    bool open = pr && (pr->stage == RequestStage::Sent || pr->stage == RequestStage::Waiting);
    if (!open || pr->owner != p.device || pr->requester != requester || pr->req != req || request_digest(incoming_of(*pr)) != digest)
        return keep_decision(p.device, requester, req, digest, st);
    answer(e, st, step);
}

void Server::keep_decision(uint16_t owner, uint16_t requester, uint64_t req, uint64_t digest, Status st) {
    if (!req || decisions_.count({requester, req, digest})) return;
    HeldDecision d{req, digest, w_.step_number(), requester, owner, st};
    Id e = s_.create();
    s_.add(e, t_decided_, &d);
    w_.collect(as(kNodeDevice));
    decisions_[{requester, req, digest}] = e;
}

// A request its owner answered before a node restart takes that answer instead of a new decision.
bool Server::use_decision(const Incoming& q) {
    if (decisions_.empty()) return false;
    auto it = decisions_.find({q.requester, q.req, request_digest(q)});
    if (it == decisions_.end()) return false;
    const auto* d = static_cast<const HeldDecision*>(s_.get(it->second, t_decided_));
    if (!d) return false;
    Status st = d->status;
    s_.destroy(it->second);
    decisions_.erase(it);
    answer_now(q, st);
    return true;
}

void Server::expire_decisions() {
    for (auto it = decisions_.begin(); it != decisions_.end();) {
        const auto* d = static_cast<const HeldDecision*>(s_.get(it->second, t_decided_));
        if (d && w_.step_number() < d->step + timing_.decision_keep) {
            ++it;
            continue;
        }
        s_.destroy(it->second);
        it = decisions_.erase(it);
    }
}

void Server::on_release(Peer& p, Reader& r) {
    Id id = r.id();
    uint32_t number = r.u32();
    uint64_t seq = r.u64();
    auto it = moving_.find(id.v);
    Authority a = authority_of(w_, id);
    if (r.failed() || it == moving_.end() || a.device != p.device || a.number != number) return;
    if (seq > device(p.device).applied) return p.releases.push_back({id, number, seq});
    handed_over(it->second, id, p.device);
}

void Server::on_summary(Peer& p, Reader& r) {
    BucketSums& owned = device(p.device).owned;
    owned.refresh([&](uint32_t b) { return owned_sum(b, p.device); });
    answer_summary(r, owned, p.out);
}

void Server::on_group_hashes(Peer& p, Reader& r) {
    BucketSums& owned = device(p.device).owned;
    owned.refresh([&](uint32_t b) { return owned_sum(b, p.device); });
    repairs_ += answer_group(r, owned, p.out);
}

// The owner's copy of a bucket range: its missing elements were deleted, moved ones are resent.
void Server::on_bucket_data(Peer& p, Reader& r) {
    uint32_t from = r.u32(), end = r.u32();
    r.u8();
    uint32_t n = r.u32();
    if (r.failed() || from >= end || end > kBuckets) return;
    std::vector<Id> got, named;
    w_.set_author(as(p.device));
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        r.u8();
        Reader peek = r;
        Id id = peek.id();
        if (!accept_new(p, id, r)) {
            skip_element(r);
            continue;
        }
        named.push_back(peek.id());
        bool fresh = !s_.alive(id);
        got.push_back(apply_element(w_, r));
        if (fresh) index_.add(id);
        p.held.set(id, true);
    }
    w_.collect(as(p.device));
    std::sort(got.begin(), got.end(), [](Id a, Id b) { return a.v < b.v; });
    std::vector<Id> stale, resend;
    for (uint32_t b = from; b < end; ++b)
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) != p.device || std::binary_search(got.begin(), got.end(), id, [](Id a, Id b) { return a.v < b.v; })) return;
            (moved_.count(id.v) ? resend : stale).push_back(id);
        });
    for (Id id : stale) s_.destroy(id);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    for (Id parent : named) hold_named_parent(p, parent);
    for (Id id : got) {
        fix_authority(id);
        each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { note_payloads(p.device, s_.type(t), v); });
    }
    for (Id id : resend) queue_element(p, id);
}

void Server::on_want_group(Peer& p, Reader& r) {
    uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return;
    p.held_sums.refresh([&](uint32_t b) { return bucket_sum(b, p); });
    write_group(p.out, p.held_sums, g);
}

void Server::on_want_buckets(Peer& p, Reader& r) {
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        uint32_t b = r.u32();
        if (b >= kBuckets) continue;
        FrameWriter f;
        write_range(p, b, b + 1, false, f);
        queue_frame(p, f);
    }
}

void Server::on_blob_want(Peer& p, Reader& r) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t offset = r.u64();
    if (!r.failed()) serve(p, h, base, offset);
}

// A finished upload goes on to everyone who asked for it or must have it pushed.
void Server::on_blob_chunk(Peer& p, Reader& r) {
    Hash128 done;
    if (!device(p.device).uploads.add(r, w_.payloads(), w_.step_number(), timing_, done)) return;
    origin_[done] = p.device;
    missing_.erase(done);
    auto it = waiters_.find(done);
    if (it == waiters_.end()) return;
    std::vector<uint64_t> serials;
    serials.swap(it->second);
    waiters_.erase(it);
    Hash128 prev = w_.payloads().previous(done);
    for (uint64_t serial : serials)
        if (Peer* q = peer_by_serial(serial); q && q->in_session()) serve(*q, done, q->pushed.count(prev) ? prev : Hash128{}, 0);
}

// Sends a payload, after a base the peer holds, or once it arrives here.
void Server::serve(Peer& p, Hash128 h, Hash128 base, uint64_t offset) {
    if (!serve_payload(p.lanes, w_.payloads(), h, base, offset, w_.step_number())) {
        auto& list = waiters_[h];
        if (std::find(list.begin(), list.end(), p.serial) == list.end()) list.push_back(p.serial);
        return;
    }
    p.pushed.insert(h);
}

// Pushed payloads made after the peer joined, here or by another device, go to it unasked.
void Server::offer_payloads(Peer& p, const TypeInfo& t, const void* value) {
    for_each_payload(t, value, [&](Hash128 h, Delivery d) {
        if (d != Delivery::Pushed || p.pushed.count(h)) return;
        if (!w_.payloads().has(h)) {
            auto m = missing_.find(h);
            if (m != missing_.end() && m->second.device != p.device) serve(p, h, {}, 0);
            return;
        }
        auto it = origin_.find(h);
        if (w_.payloads().born(h) <= p.joined_step || (it != origin_.end() && it->second == p.device)) return;
        Hash128 base = w_.payloads().previous(h);
        serve(p, h, p.pushed.count(base) ? base : Hash128{}, 0);
    });
}

// The node keeps every payload the board names, asking for one announced but late.
void Server::note_payloads(uint16_t from, const TypeInfo& t, const void* value) {
    for_each_hash_in(t, value, [&](Hash128 h) {
        if (!w_.payloads().fetch(h, w_.step_number())) missing_.try_emplace(h, Missing{from, w_.step_number(), 0});
    });
}

// A missing payload is asked of the device that announced it, then of each live device in turn.
void Server::pull_missing() {
    uint64_t now = w_.step_number();
    for (auto it = missing_.begin(); it != missing_.end();) {
        Missing& m = it->second;
        if (w_.payloads().has(it->first) || !w_.payloads().refs(it->first)) {
            it = missing_.erase(it);
            continue;
        }
        bool due = now >= m.since + timing_.pull_wait && (!m.asked || now >= m.asked + timing_.pull_wait);
        Peer* p = m.asked ? nullptr : peer_of(m.device);
        for (size_t k = 0; due && !p && k < peers_.size(); ++k) {
            Peer& q = *peers_[m.turn++ % peers_.size()];
            if (q.stage == Stage::Live) p = &q;
        }
        if (p && due) {
            ask_payload(p->out, device(p->device).uploads, w_.payloads(), it->first);
            m.asked = now;
        }
        ++it;
    }
}

// Every routed write ends applied, refused or gone: re-checked against Access here, then applied by its owner.
void Server::route(const Incoming& q) {
    if (q.op == ReqOp::Move) return on_move(q);
    if (use_decision(q)) return;
    if (!s_.alive(q.target)) return answer_now(q, Status::Gone);
    if (!valid(q) || !permitted(q)) return answer_now(q, Status::Refused);
    uint16_t owner = owner_of(q.target);
    if (owner == q.requester) return answer_now(q, Status::Refused);
    if (owner == kNodeDevice) return answer_now(q, decide_on_node(q));
    forward(q, owner);
}

bool Server::valid(const Incoming& q) const {
    if (q.op != ReqOp::Set && q.op != ReqOp::Remove && q.op != ReqOp::Event) return true;
    if (q.type >= s_.meta.n || q.type == t_auth_ || !synced(s_, q.type)) return false;
    return q.op == ReqOp::Remove || q.size == s_.meta[q.type].size;
}

// A stale value of a component the element's live sync lists is superseded, so it is dropped unreported.
bool Server::stale_live(Id id, TypeId t) {
    const LiveSync* ls = w_.get<LiveSync>(id);
    return ls && t != kNoType && live_type(s_, lists_.get(w_, ls->types), t);
}

// The node re-checks every write against Access, for the device that made it.
bool Server::permitted(const Incoming& q) { return access_allows(w_, q.op, q.target, q.type, q.parent, q.requester); }

Status Server::decide_on_node(const Incoming& q) { return apply_request(q) ? Status::Applied : Status::Refused; }

// The node applies what it owns as its own change, reaching the requester like any other.
bool Server::apply_request(const Incoming& q) {
    Author prev = w_.author();
    w_.collect(prev);
    w_.set_author(as(kNodeDevice));
    bool ok = true;
    switch (q.op) {
    case ReqOp::Set: s_.add(q.target, q.type, q.size ? q.data : nullptr); break;
    case ReqOp::Remove: s_.remove(q.target, q.type); break;
    case ReqOp::Destroy: s_.destroy(q.target); break;
    case ReqOp::Parent: ok = s_.set_parent(q.target, s_.alive(q.parent) ? q.parent : Id{}); break;
    case ReqOp::Event: w_.emit_raw(q.type, q.target, q.data, q.size, q.step); break;
    default: ok = false;
    }
    w_.collect(as(kNodeDevice));
    w_.set_author(prev);
    return ok;
}

// Held for the owner until it is reachable.
void Server::forward(const Incoming& q, uint16_t owner) {
    if (merge(q, owner)) return;
    Id e = hold(q, owner, RequestStage::Waiting);
    last_waiting_[owner] = e;
    dispatch(e);
}

// A Set replaces the requester's previous waiting Set of the same component.
bool Server::merge(const Incoming& q, uint16_t owner) {
    auto it = last_waiting_.find(owner);
    if (q.op != ReqOp::Set || !q.req || it == last_waiting_.end()) return false;
    const auto* cur = static_cast<const PendingRequest*>(s_.get(it->second, t_pending_));
    if (!cur || cur->stage != RequestStage::Waiting || cur->op != ReqOp::Set || !cur->req) return false;
    if (cur->requester != q.requester || cur->target != q.target || cur->type != q.type) return false;
    // Numbers run upward, so a device whose numbering restarted gets requests of its own.
    if (q.req <= cur->req || (q.req | cur->req) & kStaleWrite) return false;
    if (device(owner).message_of.count(it->second.v)) return false;
    PendingRequest pr = *cur;
    pr.req = q.req;
    pr.sent = q.step;
    stash(pr, q);
    put_pending(it->second, pr);
    hold_payloads(it->second, q);
    return true;
}

void Server::stash(PendingRequest& pr, const Incoming& q) { pr.value = q.size ? w_.payloads().put(q.data, q.size, w_.step_number()) : Hash128{}; }

// Each payload the value names gets a HeldPayload child, keeping it saved while the request waits.
void Server::hold_payloads(Id pending, const Incoming& q) {
    std::vector<Id> old;
    s_.children(pending, [&](Id c) { old.push_back(c); });
    for (Id c : old) s_.destroy(c);
    if (q.op != ReqOp::Set || q.type >= s_.meta.n || q.size != s_.meta[q.type].size) return;
    for_each_hash_in(s_.type(q.type), q.data, [&](Hash128 h) {
        HeldPayload held{h};
        s_.add(s_.create(pending), t_held_, &held);
    });
}

void Server::drop_pending(Id pending) {
    forget_messages(pending);
    std::vector<Id> held;
    s_.children(pending, [&](Id c) { held.push_back(c); });
    for (Id c : held) s_.destroy(c);
    s_.destroy(pending);
}

Id Server::hold(const Incoming& q, uint16_t owner, RequestStage stage) {
    PendingRequest pr;
    pr.target = q.target;
    pr.parent = q.parent;
    pr.first = pr.req = q.req;
    pr.order = next_order_++;
    pr.sent = q.step;
    stash(pr, q);
    pr.type = q.type;
    pr.number = q.number;
    pr.requester = q.requester;
    pr.owner = owner;
    pr.device = q.device;
    pr.op = q.op;
    pr.stage = stage;
    Id e = s_.create();
    put_pending(e, pr);
    hold_payloads(e, q);
    if (stage == RequestStage::Waiting && q.op != ReqOp::Move) waiting_[owner][pr.order] = e;
    return e;
}

void Server::put_pending(Id e, const PendingRequest& pr) { s_.add(e, t_pending_, &pr); }

const PendingRequest* Server::pending(Id e) const { return static_cast<const PendingRequest*>(s_.get(e, t_pending_)); }

// The request as it arrived, its value read back from the payload store.
Server::Incoming Server::incoming_of(const PendingRequest& pr) {
    Incoming q;
    q.requester = pr.requester;
    q.req = pr.req;
    q.op = pr.op;
    q.target = pr.target;
    q.parent = pr.parent;
    q.type = pr.type;
    q.number = pr.number;
    q.device = pr.device;
    q.step = pr.sent;
    if (const auto* v = pr.value ? w_.payloads().fetch(pr.value, w_.step_number()) : nullptr) {
        q.data = v->data();
        q.size = v->size();
    }
    return q;
}

// What a request asks, as its owner hears it and hashes it to know the request again.
void Server::write_request_content(Writer& w, const Incoming& q) {
    w.u8(uint8_t(q.op));
    w.id(q.target);
    w.u32(q.type);
    w.id(q.parent);
    w.u32(q.number);
    w.u16(q.device);
    w.u64(q.step);
    w.bytes(q.data, q.size);
}

uint64_t Server::request_digest(const Incoming& q) {
    scratch_.clear();
    write_request_content(scratch_, q);
    return content_hash(scratch_.buf().data(), scratch_.size()).lo;
}

// What a held request says to a device: the request to its owner, or once answered, the answer to its requester.
void Server::message(uint16_t to, Id pending_id, const PendingRequest& pr) {
    Writer body;
    if (pr.stage == RequestStage::Answered) {
        body.u64(pr.first);
        body.u64(pr.req);
        body.u8(uint8_t(pr.status));
        body.u64(pr.step);
        body.id(pr.target);
        body.u32(pr.type);
        body.u8(uint8_t(pr.op));
        return log_message(to, pending_id, Msg::Result, body);
    }
    Incoming q = incoming_of(pr);
    body.u64(pending_id.v);
    body.u16(pr.requester);
    body.u64(pr.req);
    write_request_content(body, q);
    if (Peer* p = peer_of(to); p && q.data && pr.type < s_.meta.n && q.size == s_.meta[pr.type].size) offer_payloads(*p, s_.type(pr.type), q.data);
    log_message(to, pending_id, Msg::Request, body);
}

// A numbered message for the device, logged there until acknowledged and sent at once if it is connected.
void Server::log_message(uint16_t to, Id pending_id, Msg kind, const Writer& body) {
    Device& d = device(to);
    d.out.add(kind, body.buf().data(), body.size());
    uint64_t seq = d.out.number_new();
    d.carries[seq] = pending_id;
    d.message_of[pending_id.v] = seq;
    Paired pd = paired(to);
    pd.msgs_out = seq;
    put_paired(to, pd);
    if (Peer* p = peer_of(to)) write_reliable(p->out, p->epoch, seq, kind, body.buf().data(), body.size());
}

// A held request's messages that no longer apply leave their logs.
void Server::forget_messages(Id pending_id) {
    for (auto& [d, dev] : devices_) forget_message(dev, pending_id);
}

void Server::forget_message(Device& dev, Id pending_id) {
    auto it = dev.message_of.find(pending_id.v);
    if (it == dev.message_of.end()) return;
    dev.out.cancel(it->second);
    dev.carries.erase(it->second);
    dev.message_of.erase(it);
}

// How far the device's numbered traffic reached, acknowledged once the saver has that step on disk.
void Server::record_acks(Peer& p, uint64_t label) {
    Device& d = device(p.device);
    Acked last = d.acks.empty() ? d.durable : d.acks.back();
    if (last.batches != d.applied || last.msgs != d.msgs_in) d.acks.push_back(Acked{label, d.applied, d.msgs_in});
    uint64_t durable = w_.durable_step();
    while (!d.acks.empty() && d.acks.front().step <= durable) {
        d.durable = d.acks.front();
        d.acks.pop_front();
    }
    if (d.durable.batches == p.ack_sent.batches && d.durable.msgs == p.ack_sent.msgs) return;
    p.ack_sent = d.durable;
    p.out.begin(Msg::Ack);
    p.out.w.u64(d.durable.batches);
    p.out.w.u64(d.durable.msgs);
    p.out.end();
}

// Only node code moves; a move is held whole and starts once no earlier move holds any of its elements.
void Server::on_move(const Incoming& q) {
    std::vector<Id> ids = listed_ids(q.data, q.size);
    if (q.requester != kNodeDevice || ids.empty() || !valid_move_body(q.data, q.size) || !known_device(q.device))
        return answer_now(q, Status::Refused);
    Incoming m = q;
    m.target = ids.front();
    for (Id id : ids)
        if (!s_.alive(id)) return answer_now(m, Status::Gone);
    for (Id id : ids)
        if (!access_allows(w_, ReqOp::Move, id, kNoType, {}, q.requester)) return answer_now(m, Status::Refused);
    Id e = hold(m, kNodeDevice, RequestStage::Waiting);
    queued_moves_[pending(e)->order] = e;
    start_queued_moves();
}

bool Server::known_device(uint16_t d) { return d == kNodeDevice || viewer_of(d); }

// The elements a held move lists, or its target alone.
std::vector<Id> Server::move_ids(const PendingRequest& pr) {
    Incoming q = incoming_of(pr);
    std::vector<Id> ids = listed_ids(q.data, q.size);
    if (ids.empty()) ids.push_back(pr.target);
    return ids;
}

Handover Server::handover_of(const PendingRequest& pr) {
    Incoming q = incoming_of(pr);
    return valid_move_body(q.data, q.size) ? Handover(q.data[0]) : Handover::LastChanges;
}

// The steps a move waits for its old owners, from the wait it names.
uint64_t Server::deadline_steps(const PendingRequest& pr) {
    Incoming q = incoming_of(pr);
    double seconds = valid_move_body(q.data, q.size) ? move_wait_ms(q.data) / 1000.0 : 0.0;
    return uint64_t(std::ceil(seconds * double(step_rate())));
}

// In arrival order, each queued move starts once no started move, and no move queued before it, holds its elements.
void Server::start_queued_moves() {
    std::unordered_set<uint64_t> claimed;
    std::vector<Id> ready;
    for (auto& [order, e] : queued_moves_) {
        const PendingRequest* pr = pending(e);
        if (!pr) continue;
        std::vector<Id> ids = move_ids(*pr);
        bool free = std::none_of(ids.begin(), ids.end(), [&](Id id) { return moving_.count(id.v) || claimed.count(id.v); });
        for (Id id : ids) claimed.insert(id.v);
        if (free) ready.push_back(e);
    }
    for (Id e : ready) start_move(e);
}

// The deadline runs from the start; every old owner still holding an element is asked to hand it over.
void Server::start_move(Id e) {
    PendingRequest pr = *pending(e);
    queued_moves_.erase(pr.order);
    pr.stage = RequestStage::Moving;
    pr.deadline = w_.step_number() + deadline_steps(pr);
    put_pending(e, pr);
    if (!track_move(e, pr)) return answer(e, Status::Gone, w_.step_number() + 1);
    advance_move(e);
}

// Follows a started move's elements by the owner each is with; false if any of them is gone.
bool Server::track_move(Id e, const PendingRequest& pr) {
    Handoff& h = handoffs_[e.v];
    h.ids = move_ids(pr);
    bool whole = true;
    for (Id id : h.ids) {
        moving_[id.v] = e;
        h.holding[owner_of(id)].insert(id.v);
        whole = whole && s_.alive(id);
    }
    return whole;
}

void Server::advance_moves() {
    std::vector<Id> started;
    for (auto& [v, h] : handoffs_) started.push_back(Id(v));
    for (Id e : started) advance_move(e);
}

// Each old owner hands over, or the node's copy stands in once it is away, late or switching now; then it completes.
void Server::advance_move(Id e) {
    auto it = handoffs_.find(e.v);
    const PendingRequest* pr = pending(e);
    if (it == handoffs_.end() || !pr) return;
    Handoff& h = it->second;
    bool now = handover_of(*pr) == Handover::Now;
    bool late = now || w_.step_number() >= pr->deadline;
    uint16_t to = pr->device;
    for (auto o = h.holding.begin(); o != h.holding.end();) {
        uint16_t owner = o->first;
        if (owner == to || owner == kNodeDevice) {
            o = h.holding.erase(o);
            continue;
        }
        if ((late || away(owner)) && settled(owner)) {
            h.missed = h.missed || !now;
            o = h.holding.erase(o);
            continue;
        }
        if (!away(owner) && h.asked.insert(owner).second) ask_release(owner, e, to, o->second);
        ++o;
    }
    if (h.holding.empty()) complete_handoff(e);
}

// One message per old owner: it stops, sends its last writes and releases each element in the batch that holds them.
void Server::ask_release(uint16_t owner, Id e, uint16_t to, const std::set<uint64_t>& ids) {
    Writer body;
    body.u16(to);
    body.u32(uint32_t(ids.size()));
    for (uint64_t v : ids) {
        body.id(Id(v));
        body.u32(authority_of(w_, Id(v)).number);
    }
    log_message(owner, e, Msg::MoveAsk, body);
}

void Server::handed_over(Id e, Id id, uint16_t owner) {
    auto it = handoffs_.find(e.v);
    if (it == handoffs_.end()) return;
    auto held = it->second.holding.find(owner);
    if (held == it->second.holding.end()) return;
    held->second.erase(id.v);
    if (held->second.empty()) it->second.holding.erase(held);
    advance_move(e);
}

// Every element changes owner in the same step, so the move is all or none; Late if an owner never handed over.
void Server::complete_handoff(Id e) {
    PendingRequest pr = *pending(e);
    std::vector<Id> ids = handoffs_[e.v].ids;
    bool missed = handoffs_[e.v].missed;
    if (!std::all_of(ids.begin(), ids.end(), [&](Id id) { return s_.alive(id); })) return answer(e, Status::Gone, w_.step_number() + 1);
    for (Id id : ids)
        if (owner_of(id) != pr.device) complete_move(id, pr.device);
    answer(e, missed ? Status::Late : Status::Applied, w_.step_number() + 1);
    dispatch_for(pr.device);
}

// A move that ended frees its elements for the moves queued behind it.
void Server::end_move(Id e, const PendingRequest& pr) {
    if (auto q = queued_moves_.find(pr.order); q != queued_moves_.end() && q->second == e) queued_moves_.erase(q);
    auto it = handoffs_.find(e.v);
    if (it == handoffs_.end()) return;
    for (Id id : it->second.ids)
        if (auto mv = moving_.find(id.v); mv != moving_.end() && mv->second == e) moving_.erase(mv);
    handoffs_.erase(it);
}

// Sends a held write to its connected owner, or applies it here for the node.
void Server::dispatch(Id e) {
    const PendingRequest* cur = pending(e);
    if (!cur) return;
    PendingRequest pr = *cur;
    if (pr.stage != RequestStage::Waiting || pr.op == ReqOp::Move) return;
    if (auto mv = moving_.find(pr.target.v); mv != moving_.end() && mv->second != e) return;
    if (!s_.alive(pr.target)) return answer(e, Status::Gone, w_.step_number() + 1);
    retarget(e, pr);
    if (pr.owner == kNodeDevice) return answer(e, decide_on_node(incoming_of(pr)), w_.step_number() + 1);
    if (!peer_of(pr.owner)) return;
    waiting_[pr.owner].erase(pr.order);
    pr.stage = RequestStage::Sent;
    put_pending(e, pr);
    if (!device(pr.owner).message_of.count(e.v)) message(pr.owner, e, pr);
}

// A held request follows its element to whoever owns it now.
void Server::retarget(Id e, PendingRequest& pr) {
    uint16_t now = owner_of(pr.target);
    if (now == pr.owner) return;
    waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
    forget_messages(e);
    pr.owner = now;
    put_pending(e, pr);
    waiting_[now][pr.order] = e;
}

void Server::dispatch_for(uint16_t owner) {
    std::vector<Id> ids;
    for (auto& [order, e] : waiting_[owner]) ids.push_back(e);
    for (Id e : ids) dispatch(e);
}

// An answer is saved until its requester acknowledges it, and the node's own settle at once.
void Server::answer(Id e, Status st, uint64_t step) {
    const PendingRequest* cur = pending(e);
    if (!cur) return;
    PendingRequest pr = *cur;
    if (pr.op == ReqOp::Move) end_move(e, pr);
    else waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
    forget_messages(e);
    if (pr.req && pr.requester == kNodeDevice) notice_dropped(st, step, pr.target, pr.type, pr.op);
    if (!pr.req || pr.requester == kNodeDevice) return drop_pending(e);
    pr.stage = RequestStage::Answered;
    pr.status = st;
    pr.step = step;
    put_pending(e, pr);
    if (peer_of(pr.requester)) message(pr.requester, e, pr);
    else answered_[pr.requester].push_back(e);
}

// A write node code made that was dropped is a notice on its element; an applied one ends quietly, a late move warns.
void Server::notice_dropped(Status st, uint64_t step, Id target, TypeId type, ReqOp op) {
    if (st == Status::Applied) return;
    if (st == Status::Late) return w_.emit(target, HandoverMissed{step});
    WriteDropped ev;
    ev.step = step;
    ev.type = type;
    ev.op = op;
    ev.status = st;
    w_.emit(target, ev);
}

// An answer to a request decided at once, held like any other until acknowledged.
void Server::answer_now(const Incoming& q, Status st) {
    if (!q.req) return;
    uint64_t step = w_.step_number() + 1;
    if (q.requester == kNodeDevice) return notice_dropped(st, step, q.target, q.type, q.op);
    Id e = hold(q, kNodeDevice, RequestStage::Answered);
    PendingRequest pr = *pending(e);
    pr.status = st;
    pr.step = step;
    put_pending(e, pr);
    if (peer_of(q.requester)) message(q.requester, e, pr);
    else answered_[q.requester].push_back(e);
}

void Server::deliver_answers(uint16_t requester) {
    std::vector<Id> ids;
    ids.swap(answered_[requester]);
    for (Id e : ids) {
        const PendingRequest* cur = pending(e);
        if (cur && cur->stage == RequestStage::Answered && !device(requester).message_of.count(e.v)) message(requester, e, *cur);
    }
}

// Requests held for the old owner follow the element to the new one at the next step.
void Server::complete_move(Id id, uint16_t to) {
    Authority a = authority_of(w_, id);
    auth_prev_.emplace(id.v, a.device);
    if (std::find(rehomed_.begin(), rehomed_.end(), a.device) == rehomed_.end()) rehomed_.push_back(a.device);
    a.device = to;
    a.number += 1;
    Author prev = w_.author();
    w_.collect(prev);
    w_.set_author(as(kNodeDevice));
    s_.add(id, t_auth_, &a);
    w_.collect(as(kNodeDevice));
    w_.set_author(prev);
    moved_[id.v] = a;
}

// Only the node writes Authority, so the element keeps the node's view whatever a device sends.
void Server::fix_authority(Id id) {
    if (!s_.alive(id)) return;
    auto it = moved_.find(id.v);
    const Authority* have = w_.get<Authority>(id);
    if (it == moved_.end()) {
        if (have) s_.remove(id, t_auth_);
    } else if (!have || std::memcmp(have, &it->second, sizeof(Authority)) != 0) {
        s_.add(id, t_auth_, &it->second);
    }
    w_.collect(as(kNodeDevice));
}

// Closes a link that broke the protocol or was replaced, without cleanup.
void Server::close_link(Peer& p) {
    p.link->close();
    p.stage = Stage::Closed;
}

// A device turned away before pairing hears why before its link goes next step.
void Server::refuse(Peer& p, Refusal why) {
    p.out.begin(Msg::Refused);
    p.out.w.u8(uint8_t(why));
    p.out.w.u64(board_);
    p.out.end();
    p.lanes.flush(*p.link, timing_);
    p.stage = Stage::Closed;
}

// Marks the device on this peer away.
void Server::mark_away(Id device_element) {
    Connection c = *w_.get<Connection>(device_element);
    c.connected = 0;
    c.last_seen_step = w_.step_number();
    w_.set(device_element, c);
}

// Devices connected when the node last stopped are away until they join again.
void Server::end_saved_connections() {
    std::vector<Id> was;
    w_.query<const Connection>().each([&](Id id, const Connection& c) {
        if (c.connected) was.push_back(id);
    });
    for (Id id : was) mark_away(id);
    if (!was.empty()) w_.collect(as(kNodeDevice));
}

// Between steps the device is marked away and its requests wait; moves from it complete from the node's copy.
void Server::cleanup(Peer& p) {
    bool had_session = p.in_session();
    p.stage = Stage::Closed;
    p.link->close();
    if (!had_session || peer_of(p.device)) return;
    if (s_.alive(p.device_element)) {
        mark_away(p.device_element);
        w_.collect(as(kNodeDevice));
    }
    std::vector<std::pair<Id, PendingRequest>> owned;
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) {
        if (pr.owner == p.device && pr.stage == RequestStage::Sent) owned.push_back({e, pr});
    });
    for (auto& [e, pr] : owned) {
        pr.stage = RequestStage::Waiting;
        put_pending(e, pr);
        waiting_[pr.owner][pr.order] = e;
    }
}

void Server::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    queue_node_requests();
    uint64_t label = w_.step_number() + 1;
    track_structure(ops, label);
    track_changes(changes, label);
    if (label > timing_.catch_up_steps) changes_.forget_before(label - timing_.catch_up_steps);
    ++steps_;
    bool summary = summary_due(steps_, timing_);
    if (summary) sweep_unneeded();
    pull_missing();
    for (auto& pp : peers_) {
        Peer& p = *pp;
        if (!p.streaming()) continue;
        send_types(p);
        stream_step(p, label, changes, ops);
        record_acks(p, label);
        if (summary && !p.joining() && p.state_q.idle() && p.sends.empty()) {
            p.held_sums.refresh([&](uint32_t b) { return bucket_sum(b, p); });
            write_summary(p.out, p.held_sums);
        }
        send_inputs(p);
        if (!p.lanes.flush(*p.link, timing_)) p.stage = Stage::Failed;
    }
    auth_prev_.clear();
}

// Payloads, transfers and held decisions nothing needs any more go at each summary.
void Server::sweep_unneeded() {
    std::vector<Assembly*> uploads;
    for (auto& [d, dev] : devices_) uploads.push_back(&dev.uploads);
    Payloads& pl = w_.payloads();
    sweep_payloads(pl, w_.step_number(), timing_, uploads);
    std::erase_if(origin_, [&](const auto& kv) { return payload_gone(pl, kv.first); });
    std::erase_if(waiters_, [&](const auto& kv) { return !pl.refs(kv.first); });
    expire_decisions();
}

void Server::mark_subtree(Id id, uint64_t label) {
    std::vector<Id> stack{id};
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        changes_.changed(e, label);
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
}

void Server::track_structure(std::span<const LoggedOp> ops, uint64_t label) {
    created_.clear();
    structural_.clear();
    reverts_.clear();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        structural_.add(s_, op);
        if (op.op == Op::Create) {
            index_.add(op.id);
            created_.set(op.id, true);
        }
        if (op.op == Op::Add && op.type == t_over_)
            if (const OverrideOf* o = w_.get<OverrideOf>(op.id)) {
                overrides_[{o->target.v, o->viewer.v}] = op.id;
                override_key_[op.id.v] = {o->target.v, o->viewer.v};
                changes_.changed(o->target, label);
            }
        if ((op.op == Op::Remove && op.type == t_over_) || op.op == Op::Destroy) {
            auto it = override_key_.find(op.id.v);
            if (it != override_key_.end()) {
                overrides_.erase(it->second);
                reverts_.push_back({Id(it->second.first), Id(it->second.second)});
                mark_dirty(Id(it->second.first));
                changes_.changed(Id(it->second.first), label);
                override_key_.erase(it);
            }
        }
        if (op.op == Op::Remove && op.type == t_auth_) moved_.erase(op.id.v);
        if (op.op == Op::Destroy) {
            moved_.erase(op.id.v);
            changes_.deleted(op.id, label);
            deleted_.set(op.id, true);
            targets_gone_ = true;
            if (auto mv = moving_.find(op.id.v); mv != moving_.end()) broken_moves_.push_back(mv->second);
            for (auto& pp : peers_) {
                pp->state_q.forget(op.id);
                pp->live_q.forget(op.id);
                pp->steps.forget(op.id);
            }
        } else if (s_.alive(op.id)) {
            bool reaches_kids = op.op == Op::Parent || ((op.op == Op::Add || op.op == Op::Remove) && op.type == t_aud_);
            if (reaches_kids) mark_subtree(op.id, label);
            else changes_.changed(op.id, label);
        }
        mark_dirty(op.id);
    }
}

void Server::track_changes(std::span<const Change> changes, uint64_t label) {
    for (const Change& c : changes) {
        if (c.type == t_auth_)
            if (const Authority* a = w_.get<Authority>(c.id)) moved_[c.id.v] = *a;
        if (!synced(s_, c.type) && c.type != t_over_ && c.type != t_aud_) continue;
        mark_dirty(c.id);
        if (!s_.alive(c.id)) continue;
        if (c.type == t_aud_) mark_subtree(c.id, label);
        else changes_.changed(c.id, label);
        auto ov = override_key_.find(c.id.v);
        if (ov != override_key_.end()) {
            mark_dirty(Id(ov->second.first));
            changes_.changed(Id(ov->second.first), label);
        }
    }
}

// A step's structure and elements in order, then values longest-waiting first, within the budget.
void Server::stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.w.u64(device(p.device).applied);
    p.out.end();
    bool moved = false;
    for (const LoggedOp& lo : ops) {
        stream_op(p, lo);
        moved = moved || lo.op.op == Op::Parent || lo.op.op == Op::Destroy;
    }
    if (moved && !p.anchor_list.empty()) recheck_anchors(p);
    for (auto [target, viewer] : reverts_)
        if (viewer == p.viewer && p.held.has(target) && s_.alive(target)) queue_element(p, target);
    for (const Change& c : changes) queue_change(p, c, label);
    size_t budget = std::min(timing_.frame_budget, room(p));
    size_t used = drain_sends(p, budget);
    uint64_t gap = state_gap(timing_);
    if (used < budget)
        p.state_q.flush(label, budget - used, [&](Id) { return gap; }, [&](Id id, const std::vector<TypeId>& types) { return send_values(p, id, types); });
    uint64_t through = p.joining() ? p.join_since : p.state_q.through(label);
    if (!p.joining() && !p.sends.empty()) through = std::min(through, p.sends.front().label - 1);
    bool snapshotting = p.joining() && !p.join_since;
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.w.u64(through);
    p.out.w.u64(snapshotting ? p.snap_base : 0);
    p.out.w.u32(snapshotting ? p.snap_next : 0);
    p.out.end();
    float rate = step_rate();
    p.live_q.flush(label, timing_.live_budget,
                   [&](Id id) {
                       const LiveSync* ls = live_policy(p, id);
                       return ls ? live_gap(*ls, rate) : 1;
                   },
                   [&](Id id, const std::vector<TypeId>& types) { return send_live(p, id, types, label); });
}

void Server::stream_op(Peer& p, const LoggedOp& lo) {
    const StructOp& op = lo.op;
    Id id = op.id;
    if (op.op == Op::Parent && owner_of(id) == p.device && s_.alive(id)) return follow_own_move(p, id);
    if (lo.author.device == p.device || (op.op != Op::Destroy && owner_of(id) == p.device)) return;
    switch (op.op) {
    case Op::Create:
        if (!p.held.has(id) && s_.alive(id) && visible(p, id)) queue_element(p, id);
        break;
    case Op::Destroy:
        if (!p.held.has(id) && !p.anchors.has(id)) break;
        queue_destroy(p, id);
        p.held.set(id, false);
        p.anchors.set(id, false);
        break;
    case Op::Parent:
        if (!s_.alive(id) || created_.has(id)) break;
        if (!visible(p, id)) {
            if (owns_below(p.device, id)) anchor_chain(p, id);
            if (p.held.has(id)) hide_subtree(p, id);
        } else if (!p.held.has(id)) {
            send_subtree(p, id);
        } else {
            queue_parent(p, id);
        }
        break;
    case Op::Add:
    case Op::Remove:
        if (!s_.alive(id)) break;
        if (op.type == t_aud_) {
            bool vis = visible(p, id);
            if (p.held.has(id) && !vis) hide_subtree(p, id);
            else if (!p.held.has(id) && vis) send_subtree(p, id);
            break;
        }
        if (!p.held.has(id) || p.queued.has(id) || !synced(s_, op.type) || op.type == t_auth_ || created_.has(id)) break;
        if (op.op == Op::Add) {
            p.sends.push_back(Peer::Send{Peer::Send::Kind::Set, id, op.type, false, w_.step_number() + 1, {}});
            break;
        }
        queue_remove(p, id, op.type);
        break;
    }
}

// Authority changes reach holders and both owners; a new owner gets the whole element, with its latest values.
void Server::queue_change(Peer& p, const Change& c, uint64_t label) {
    if (!s_.alive(c.id)) return;
    if (c.type == t_auth_) {
        auto prev = auth_prev_.find(c.id.v);
        bool now_owner = owner_of(c.id) == p.device;
        bool involved = now_owner || (prev != auth_prev_.end() && prev->second == p.device);
        if (p.held.has(c.id) && !p.queued.has(c.id) && !now_owner) p.sends.push_back(Peer::Send{Peer::Send::Kind::Set, c.id, c.type, false, label, {}});
        else if (involved) queue_element(p, c.id);
        return;
    }
    if (c.author.device == p.device) return;
    if (p.anchors.has(c.id)) {
        if (c.type == t_place_) p.state_q.mark(c.id, c.type, label);
        return;
    }
    if (c.type == t_aud_) {
        bool vis = visible(p, c.id);
        if (p.held.has(c.id) && !vis) hide_subtree(p, c.id);
        else if (!p.held.has(c.id) && vis) send_subtree(p, c.id);
        return;
    }
    if (!synced(s_, c.type) || created_.has(c.id)) return;
    Id target = c.id;
    if (auto ov = override_key_.find(c.id.v); ov != override_key_.end()) {
        if (ov->second.second != p.viewer.v) return;
        target = Id(ov->second.first);
    }
    if (!p.held.has(target) || p.queued.has(target) || !s_.get(target, c.type) || owner_of(target) == p.device) return;
    if (structural_.covers(s_, target)) {
        p.sends.push_back(Peer::Send{Peer::Send::Kind::Set, target, c.type, false, label, {}});
        return;
    }
    p.state_q.mark(target, c.type, label);
    if (live_policy(p, target)) p.live_q.mark(target, c.type, label);
}

// Bytes the peer's link can take this step without holding more than the backlog.
size_t Server::room(Peer& p) { return link_room(*p.link, p.lanes, timing_); }

// Waiting sends go in order until the budget is spent, at least one with any budget at all.
size_t Server::drain_sends(Peer& p, size_t budget) {
    size_t used = 0;
    while (!p.sends.empty() && budget && (used < budget || !used)) used += send_next(p);
    return used;
}

// Sends the first waiting send and returns what it counts against the budget.
size_t Server::send_next(Peer& p) {
    using Kind = Peer::Send::Kind;
    Peer::Send s = std::move(p.sends.front());
    p.sends.pop_front();
    switch (s.kind) {
    case Kind::Element:
        p.queued.set(s.id, false);
        return s_.alive(s.id) ? write_element(p, s.id) : 0;
    case Kind::Set: return s_.alive(s.id) && p.held.has(s.id) ? write_set(p, s.id, s.type) : 0;
    case Kind::Hide: return s_.alive(s.id) ? write_hide(p, s.id, s.keep) : 0;
    case Kind::Frame:
        p.out.w.raw(s.bytes.data(), s.bytes.size());
        return s.bytes.size() + kSendOverhead;
    case Kind::Snapshot: {
        size_t n = write_range(p, p.snap_next, kBuckets, true, p.out);
        if (p.snap_next < kBuckets) p.sends.push_front(std::move(s));
        return n;
    }
    case Kind::CatchUp: catch_up_from(p, s.label); return 0;
    case Kind::Joined: return send_joined(p);
    }
    return 0;
}

// A catch-up whose deletes are no longer all remembered becomes a new snapshot.
void Server::catch_up_from(Peer& p, uint64_t since) {
    if (changes_.covers(since)) return expand_catch_up(p, since);
    p.sends.clear();
    p.queued.clear();
    send_snapshot(p, w_.step_number() + 1, 0);
}

// The peer goes live from the next step, with its hash backstop started over.
size_t Server::send_joined(Peer& p) {
    p.out.begin(Msg::Joined);
    p.out.w.u64(w_.step_number() + 1);
    p.out.end();
    p.stage = Stage::Live;
    p.held_sums.mark_all();
    return kSendOverhead;
}

// An element's queued changes, exact, covering what live was about to send of it.
size_t Server::send_values(Peer& p, Id id, const std::vector<TypeId>& types) {
    if ((!p.held.has(id) && !p.anchors.has(id)) || !s_.alive(id) || owner_of(id) == p.device) return 0;
    size_t bytes = 0;
    for (TypeId t : types) bytes += write_set(p, id, t);
    p.live_q.forget(id);
    p.lanes.drop_live(id);
    return bytes;
}

// One live frame per element with its queued changes, sent only when a listed component changed.
size_t Server::send_live(Peer& p, Id id, const std::vector<TypeId>& types, uint64_t label) {
    const LiveSync* ls = live_policy(p, id);
    if (!ls || !p.held.has(id) || p.queued.has(id) || !s_.alive(id) || owner_of(id) == p.device) return 0;
    const std::vector<uint64_t>* listed = lists_.get(w_, ls->types);
    if (!any_live(s_, listed, types)) return 0;
    Id ov = override_for(id, p.viewer);
    for (TypeId t : types)
        if (const void* v = value_of(s_, id, ov, t)) offer_payloads(p, s_.type(t), v);
    LiveHeader h{p.epoch, label, id, authority_of(w_, id).number, 0};
    return queue_live(p.lanes, h, w_, types, listed, ls->precision, timing_.zero_run, ov);
}

// The element's live policy when it lists this viewer.
const LiveSync* Server::live_policy(const Peer& p, Id id) {
    const LiveSync* ls = w_.get<LiveSync>(id);
    return ls && allows(ls->viewers_mode, ls->viewers, p.viewer) ? ls : nullptr;
}

// Walks the board ancestors first, saying for each element how this peer sees it.
template <class F> void Server::each_in_view(Peer& p, F&& f) {
    IdSet needed;
    mark_owned_ancestors(p.device, needed);
    std::vector<Id> stack;
    each_element(s_, [&](Id id) {
        if (!s_.parent(id)) stack.push_back(id);
    });
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (internal(e)) continue;
        if (owner_of(e) == p.device) f(e, View::Own);
        else if (visible(p, e)) f(e, View::Shown);
        else f(e, needed.has(e) ? View::Anchor : View::Hidden);
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
}

// The ancestors of every element the device owns, which it needs even when hidden from it.
void Server::mark_owned_ancestors(uint16_t device, IdSet& needed) {
    each_element(s_, [&](Id id) {
        if (owner_of(id) != device) return;
        for (Id a = s_.parent(id); a && !needed.has(a); a = s_.parent(a)) needed.set(a, true);
    });
}

// The peer's ranges from `next` on, then what changed since `base` as a catch-up.
void Server::send_snapshot(Peer& p, uint64_t base, uint32_t next) {
    p.snap_base = base;
    p.snap_next = next;
    p.join_since = 0;
    p.needed.clear();
    mark_owned_ancestors(p.device, p.needed);
    for (uint32_t b = 0; b < next; ++b)
        index_.each(b, w_, [&](Id id) {
            if (internal(id)) return;
            if (owner_of(id) == p.device || visible(p, id)) p.held.set(id, true);
        });
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Snapshot, Id{}, kNoType, false, base, {}});
    p.sends.push_back(Peer::Send{Peer::Send::Kind::CatchUp, Id{}, kNoType, false, base, {}});
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Joined, Id{}, kNoType, false, base, {}});
}

// Buckets from `next` as the peer sees them: anchors as placements, its own as ids unless whole.
size_t Server::write_range(Peer& p, uint32_t& next, uint32_t end, bool include_own, FrameWriter& f) {
    size_t at = f.w.size();
    uint32_t from = next;
    f.begin(Msg::BucketData);
    f.w.u32(from);
    size_t end_at = f.w.size();
    f.w.u32(0);
    f.w.u8(include_own ? 1 : 0);
    size_t count_at = f.w.size();
    f.w.u32(0);
    uint32_t n = 0;
    while (next < end && (next == from || f.w.size() - at < timing_.range_bytes)) {
        index_.each(next, w_, [&](Id id) {
            if (internal(id)) return;
            bool own = owner_of(id) == p.device;
            if (own && !include_own) {
                f.w.u8(uint8_t(BucketEntry::OwnId));
                f.w.id(id);
            } else if (own || visible(p, id)) {
                f.w.u8(uint8_t(BucketEntry::Element));
                encode_element(w_, id, override_for(id, p.viewer), f.w, timing_.zero_run);
                p.held.set(id, true);
                p.anchors.set(id, false);
                Id ov = override_for(id, p.viewer);
                each_component(w_, id, ov, [&](TypeId t, const void* v, size_t) { offer_payloads(p, s_.type(t), v); });
            } else {
                if (!include_own || !p.needed.has(id)) return;
                f.w.u8(uint8_t(BucketEntry::Placement));
                encode_placement(w_, id, f.w, timing_.zero_run);
                set_anchor(p, id, true);
            }
            ++n;
        });
        ++next;
    }
    f.w.patch_u32(end_at, next);
    f.w.patch_u32(count_at, n);
    f.end();
    return f.w.size() - at;
}

// What changed since `since`, ancestors first, then deletes, ahead of anything else waiting.
void Server::expand_catch_up(Peer& p, uint64_t since) {
    std::vector<std::pair<uint32_t, Id>> changed;
    changes_.changed_since(since, index_, w_, [&](Id id) {
        uint32_t depth = 0;
        for (Id a = s_.parent(id); a; a = s_.parent(a)) ++depth;
        changed.push_back({depth, id});
    });
    std::sort(changed.begin(), changed.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first < b.first : a.second.v < b.second.v; });
    std::deque<Peer::Send> front;
    std::swap(front, p.sends);
    IdSet placed;
    for (auto [depth, id] : changed) {
        if (internal(id)) continue;
        bool own = owner_of(id) == p.device;
        if (own || p.anchors.has(id)) place_ancestors(p, id, placed);
        if (own || visible(p, id)) queue_element(p, id);
        else queue_hide(p, id, p.anchors.has(id));
    }
    changes_.deleted_since(since, [&](Id id) { queue_destroy(p, id); });
    for (Peer::Send& s : p.sends) s.label = since + 1;
    for (Peer::Send& s : front) p.sends.push_back(std::move(s));
}

// A returning peer that has every change through `since` gets only what changed after it.
void Server::send_catch_up(Peer& p, uint64_t since) {
    p.join_since = since;
    p.snap_next = kBuckets;
    each_in_view(p, [&](Id id, View view) {
        if (view == View::Own || view == View::Shown) p.held.set(id, true);
        if (view == View::Anchor) set_anchor(p, id, true);
    });
    p.sends.push_back(Peer::Send{Peer::Send::Kind::CatchUp, Id{}, kNoType, false, since, {}});
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Joined, Id{}, kNoType, false, since + 1, {}});
}

void Server::queue_element(Peer& p, Id id) {
    if (p.queued.has(id)) return;
    p.queued.set(id, true);
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Element, id, kNoType, false, w_.step_number() + 1, {}});
}

void Server::queue_frame(Peer& p, const FrameWriter& f) {
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Frame, Id{}, kNoType, false, w_.step_number() + 1, f.w.buf()});
}

void Server::queue_destroy(Peer& p, Id id) {
    FrameWriter f;
    write_destroy(f, id);
    queue_frame(p, f);
}

// The element's parent as the node has it.
void Server::queue_parent(Peer& p, Id id) {
    FrameWriter f;
    f.begin(Msg::Parent);
    f.w.id(id);
    f.w.id(s_.parent(id));
    f.end();
    queue_frame(p, f);
}

void Server::queue_remove(Peer& p, Id id, TypeId t) {
    FrameWriter f;
    write_remove(f, id, t, authority_of(w_, id).number);
    queue_frame(p, f);
}

void Server::queue_hide(Peer& p, Id id, bool keep) {
    p.sends.push_back(Peer::Send{Peer::Send::Kind::Hide, id, kNoType, keep, w_.step_number() + 1, {}});
    p.held.set(id, false);
    set_anchor(p, id, keep);
}

void Server::set_anchor(Peer& p, Id id, bool on) {
    if (on && !p.anchors.has(id)) p.anchor_list.push_back(id);
    p.anchors.set(id, on);
}

// A hidden ancestor kept as a placement goes once none of the peer's own elements sits under it.
void Server::recheck_anchors(Peer& p) {
    std::vector<Id> unneeded;
    std::erase_if(p.anchor_list, [&](Id a) {
        if (!p.anchors.has(a) || !s_.alive(a)) return true;
        if (visible(p, a) || owns_below(p.device, a)) return false;
        unneeded.push_back(a);
        return true;
    });
    for (Id a : unneeded) queue_hide(p, a, false);
}

// The peer's own element moved: its subtree shows or hides anew, hidden ancestors as placements.
void Server::follow_own_move(Peer& p, Id id) {
    if (visible(p, id)) return send_subtree(p, id);
    anchor_chain(p, s_.parent(id));
    hide_subtree(p, id);
}

// Anchors over a changed element go again on catch-up, outermost first, as the peer may lack them.
void Server::place_ancestors(Peer& p, Id id, IdSet& placed) {
    std::vector<Id> chain;
    for (Id a = s_.parent(id); a && p.anchors.has(a) && !placed.has(a); a = s_.parent(a)) chain.push_back(a);
    for (size_t i = chain.size(); i-- > 0;) {
        placed.set(chain[i], true);
        queue_hide(p, chain[i], true);
    }
}

// The hidden ancestors of the peer's own elements go to it as placements, outermost first.
void Server::anchor_chain(Peer& p, Id from) {
    std::vector<Id> chain;
    for (Id a = from; a && owner_of(a) != p.device && !p.anchors.has(a) && !visible(p, a); a = s_.parent(a)) chain.push_back(a);
    for (size_t i = chain.size(); i-- > 0;) queue_hide(p, chain[i], true);
}

// A parent the peer names in a write is one it holds: kept as a placement while hidden, and its delete sent if gone here.
void Server::hold_named_parent(Peer& p, Id parent) {
    if (!parent || owner_of(parent) == p.device) return;
    if (s_.alive(parent)) anchor_chain(p, parent);
    else queue_destroy(p, parent);
}

bool Server::owns_below(uint16_t device, Id id) const {
    for (Id k : s_.kids(id))
        if (owner_of(k) == device || owns_below(device, k)) return true;
    return false;
}

size_t Server::write_element(Peer& p, Id id) {
    size_t at = p.out.w.size();
    Id ov = override_for(id, p.viewer);
    p.out.begin(Msg::Create);
    encode_element(w_, id, ov, p.out.w, timing_.zero_run);
    p.out.end();
    p.held.set(id, true);
    p.anchors.set(id, false);
    p.state_q.forget(id);
    p.live_q.forget(id);
    p.lanes.drop_live(id);
    each_component(w_, id, ov, [&](TypeId t, const void* v, size_t) { offer_payloads(p, s_.type(t), v); });
    return p.out.w.size() - at;
}

// Hidden from this viewer: dropped there, or kept as a placement over the viewer's own elements.
size_t Server::write_hide(Peer& p, Id id, bool keep) {
    size_t at = p.out.w.size();
    p.out.begin(Msg::Hide);
    p.out.w.u8(keep ? 1 : 0);
    if (keep) {
        encode_placement(w_, id, p.out.w, timing_.zero_run);
    } else {
        p.out.w.id(id);
        p.out.w.id(s_.parent(id));
        p.out.w.u32(0);
    }
    p.out.end();
    return p.out.w.size() - at;
}

void Server::send_subtree(Peer& p, Id id) {
    std::vector<Id> stack{id};
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (!visible(p, e)) continue;
        if (owner_of(e) != p.device && !p.held.has(e)) queue_element(p, e);
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
}

// Hiding never deletes there: the peer's own elements stay, their hidden ancestors as placements.
void Server::hide_subtree(Peer& p, Id id) {
    std::vector<Id> order{id};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : s_.kids(order[i])) order.push_back(c);
    IdSet keep;
    for (size_t i = order.size(); i-- > 0;) {
        Id e = order[i];
        bool own = owner_of(e) == p.device;
        if ((own || keep.has(e)) && s_.parent(e)) keep.set(s_.parent(e), true);
        if (own) continue;
        bool anchor = keep.has(e);
        if (p.held.has(e) || anchor != p.anchors.has(e)) queue_hide(p, e, anchor);
    }
}

size_t Server::write_set(Peer& p, Id id, TypeId t) {
    const void* v = value_of(s_, id, override_for(id, p.viewer), t);
    if (!v) return 0;
    offer_payloads(p, s_.type(t), v);
    return write_set_frame(p.out, id, t, authority_of(w_, id).number, v, s_.meta[t].size, timing_.zero_run);
}

} // namespace dv::sync
