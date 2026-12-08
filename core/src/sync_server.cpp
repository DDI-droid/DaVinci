#include "davinci/sync_server.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <thread>

namespace dv::sync {

struct Server::Peer {
    struct HeldRelease {
        Id id;
        uint32_t number;
        uint64_t seq;
    };
    uint64_t serial = 0;
    std::shared_ptr<Link> link;
    Lanes lanes;
    FrameWriter& out = lanes.out;
    bool live = false, closed = false, dead = false, skipping = false, counts_changed = false;
    uint64_t key = 0, epoch = 0, joined_step = 0;
    uint16_t device = 0;
    Id viewer, conn;
    IdSet held, anchors;
    size_t types_sent = 0;
    uint64_t applied_seq = 0, batch_seq = 0, msgs_in = 0;
    Acked ack_sent;
    std::vector<HeldRelease> releases;
    SendQueue state_q, live_q;
    std::unordered_map<uint64_t, uint64_t> live_tags;
    std::vector<uint64_t> sums = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> dirty = std::vector<uint8_t>(kBuckets, 0);
    std::unordered_set<Hash128, Hash128Hash> pushed;
};

// Frames from every link in arrival order, for the next step to apply; each entry is the link's serial, then the frame.
struct Server::Rx {
    struct Source {
        uint64_t serial = 0;
        std::shared_ptr<Link> link;
        std::vector<std::byte> partial;
        std::mutex mu;
    };
    std::mutex mu;
    std::vector<std::shared_ptr<Source>> sources;
    std::vector<std::byte> inbox;
    int wake[2] = {-1, -1};
    std::atomic<bool> stop{false};
    std::thread thread;

    void receive(Source& s) {
        std::lock_guard<std::mutex> g(s.mu);
        s.link->recv(s.partial);
        std::lock_guard<std::mutex> g2(mu);
        each_raw_frame(s.partial, [&](const std::byte* f, size_t n) {
            size_t at = inbox.size();
            inbox.resize(at + 8 + n);
            std::memcpy(inbox.data() + at, &s.serial, 8);
            std::memcpy(inbox.data() + at + 8, f, n);
        });
    }

    // Reads links that have a descriptor as their data arrives; links without one deliver through on_arrival.
    void run() {
        std::vector<pollfd> fds;
        std::vector<std::shared_ptr<Source>> polled;
        while (!stop) {
            fds.assign(1, pollfd{wake[0], POLLIN, 0});
            polled.clear();
            {
                std::lock_guard<std::mutex> g(mu);
                for (auto& s : sources)
                    if (s->link->fd() >= 0 && s->link->up()) {
                        fds.push_back(pollfd{s->link->fd(), POLLIN, 0});
                        polled.push_back(s);
                    }
            }
            if (::poll(fds.data(), nfds_t(fds.size()), 1000) <= 0) continue;
            if (fds[0].revents) {
                char buf[64];
                while (::read(wake[0], buf, sizeof(buf)) > 0) {
                }
            }
            for (size_t i = 0; i < polled.size(); ++i)
                if (fds[i + 1].revents) receive(*polled[i]);
        }
    }
};

namespace {

Author as(uint16_t device) { return Author{device, 0}; }

// Frames a device sends inside a numbered write batch; a replayed batch is skipped whole.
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

Msg kind_of(const std::vector<std::byte>& frame) { return frame.size() > 4 ? Msg(uint8_t(frame[4])) : Msg(0); }

// Presence syncs live at every step to everyone, whatever else the element says.
const LiveSync kPresence{};

} // namespace

Server::Server(World& w, uint64_t board_id, Timing timing) : w_(w), s_(w.store()), board_(board_id), timing_(timing), rx_(std::make_unique<Rx>()) {
    register_framework(w_);
    t_paired_ = w_.component<Paired>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_pending_ = w_.component<PendingRequest>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_held_ = w_.component<HeldPayload>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    t_auth_ = w_.type<Authority>();
    t_over_ = w_.type<OverrideOf>();
    t_aud_ = w_.type<Audience>();
    t_live_ = w_.type<LiveSync>();
    t_tr_ = w_.type<Transient>();
    t_logic_ = w_.type<LogicOn>();
    t_viewer_ = w_.type<Viewer>();
    t_place_ = w_.type<Placement>();
    std::random_device rd;
    run_ = (uint64_t(rd()) << 32) ^ rd() ^ uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    if (!run_) run_ = 1;
    w_.query<const Authority>().each([&](Id id, const Authority& a) { moved_[id.v] = a; });
    w_.query<const OverrideOf>().each([&](Id id, const OverrideOf& o) {
        overrides_[{o.target.v, o.viewer.v}] = id;
        override_key_[id.v] = {o.target.v, o.viewer.v};
    });
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) index_.add(s_.tables[ti].ids[r]);
    restore_pending();
    hook_begin_ = w_.on_step_begin([this](World&) { step_begin(); });
    w_.payloads();
    hook_publish_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
    if (::pipe(rx_->wake) == 0)
        for (int fd : rx_->wake) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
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

// Requests the node held when it stopped: messages already numbered keep their numbers, so devices skip repeats.
void Server::restore_pending() {
    std::vector<std::pair<Id, PendingRequest>> all;
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) { all.push_back({e, pr}); });
    for (auto& [e, pr] : all) {
        next_order_ = std::max(next_order_, pr.order + 1);
        if (pr.req & kStaleWrite) next_stale_ = std::max(next_stale_, pr.req & ~kStaleWrite);
        if (pr.requester == kNodeDevice) w_.resume_requests(pr.req + 1);
        if (pr.msg) device(pr.msg_to).sent[pr.msg] = e;
        switch (pr.stage) {
        case RequestStage::Sent:
            pr.stage = RequestStage::Waiting;
            put_pending(e, pr);
            waiting_[pr.owner][pr.order] = e;
            break;
        case RequestStage::Waiting: waiting_[pr.owner][pr.order] = e; break;
        case RequestStage::Moving: moving_[pr.target.v] = e; break;
        case RequestStage::Answered: answered_[pr.requester].push_back(e); break;
        }
    }
}

size_t Server::connected() const {
    size_t n = 0;
    for (auto& p : peers_) n += p->live && !p->closed;
    return n;
}

Id Server::viewer_of(uint16_t device) const {
    Id found;
    const_cast<World&>(w_).query<const Paired>().each([&](Id id, const Paired& p) {
        if (p.device == device) found = id;
    });
    return found;
}

Paired Server::paired(uint16_t device) const {
    Id v = viewer_of(device);
    const Paired* pr = v ? const_cast<World&>(w_).get<Paired>(v) : nullptr;
    return pr ? *pr : Paired{};
}

void Server::put_paired(const Paired& pr) {
    if (Id v = viewer_of(pr.device)) {
        w_.set(v, pr);
        w_.collect(as(kNodeDevice));
    }
}

// The node's view of a device across its connections; what it last confirmed on disk starts as what was saved.
Server::Device& Server::device(uint16_t d) {
    Device& entry = devices_[d];
    if (!entry.known) {
        Paired pr = paired(d);
        entry.durable = Acked{0, pr.last_seq, pr.msgs_in};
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

void Server::attach_receiver(Peer& p) {
    auto src = std::make_shared<Rx::Source>();
    src->serial = p.serial;
    src->link = p.link;
    {
        std::lock_guard<std::mutex> g(rx_->mu);
        rx_->sources.push_back(src);
    }
    if (p.link->fd() >= 0) return wake_receiver();
    Rx* rx = rx_.get();
    std::weak_ptr<Rx::Source> weak = src;
    p.link->on_arrival([rx, weak] {
        if (auto s = weak.lock()) rx->receive(*s);
    });
    rx->receive(*src);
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
    }
    for (size_t off = 0; off + 12 <= inbox.size();) {
        Arrived a;
        uint32_t len;
        std::memcpy(&a.serial, inbox.data() + off, 8);
        std::memcpy(&len, inbox.data() + off + 8, 4);
        a.frame.assign(inbox.data() + off + 8, inbox.data() + off + 12 + len);
        off += 12 + len;
        if (len) arrived_.push_back(std::move(a));
    }
}

Server::Peer* Server::peer_by_serial(uint64_t serial) {
    for (auto& p : peers_)
        if (p->serial == serial) return p.get();
    return nullptr;
}

Server::Peer* Server::peer_of(uint16_t device) {
    for (auto& p : peers_)
        if (p->live && !p->closed && p->device == device) return p.get();
    return nullptr;
}

// A peer whose link failed during publish is cleaned up here, between steps, then dropped.
void Server::drop_closed_peers() {
    for (auto& pp : peers_)
        if (pp->dead && !pp->closed) cleanup(*pp);
    std::vector<uint64_t> gone;
    for (auto& pp : peers_)
        if (pp->closed) {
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
    peers_.erase(std::remove_if(peers_.begin(), peers_.end(), [](auto& p) { return p->closed; }), peers_.end());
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

// Override and held-request elements are never sent; an element is hidden if it or an ancestor's audience excludes the viewer.
bool Server::visible(const Peer& p, Id id) {
    for (Id a = id; a; a = s_.parent(a)) {
        if (s_.has(a, t_over_) || s_.has(a, t_pending_)) return false;
        if (auto* au = static_cast<const Audience*>(s_.get(a, t_aud_)))
            if (!allows(au->mode, au->viewers, p.viewer)) return false;
    }
    return true;
}

void Server::mark_dirty(Id id) {
    uint32_t b = bucket_of(id);
    for (auto& p : peers_) p->dirty[b] = 1;
    for (auto& [d, o] : owned_) o.dirty[b] = 1;
}

uint64_t Server::bucket_sum(uint32_t b, Peer& p) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) == p.device || !visible(p, id)) return;
        sum += hash_element(w_, id, override_for(id, p.viewer), scratch_);
    });
    return sum;
}

uint64_t Server::owned_sum(uint32_t b, uint16_t device) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) == device) sum += hash_element(w_, id, Id{}, scratch_);
    });
    return sum;
}

Server::OwnedSums& Server::owned(uint16_t device) {
    auto it = owned_.find(device);
    if (it != owned_.end()) return it->second;
    OwnedSums& o = owned_[device];
    o.sums.assign(kBuckets, 0);
    o.dirty.assign(kBuckets, 1);
    return o;
}

void Server::refresh_sums(Peer& p) {
    for (uint32_t b = 0; b < kBuckets; ++b)
        if (p.dirty[b]) {
            p.sums[b] = bucket_sum(b, p);
            p.dirty[b] = 0;
        }
}

void Server::step_begin() {
    drop_closed_peers();
    run_logic_moves();
    queue_node_requests();
    take_inbox();
    apply_arrived();
    for (auto& pp : peers_)
        if (!pp->link->up() && !pp->closed) cleanup(*pp);
    w_.set_author(as(kNodeDevice));
}

// Frames in arrival order, a batch only once whole, and a link over its share of the step waits for the next.
void Server::apply_arrived() {
    std::unordered_set<uint64_t> links, deferred;
    for (const Arrived& a : arrived_)
        if (a.serial) links.insert(a.serial);
    size_t share = timing_.apply_budget / std::max<size_t>(1, links.size());
    std::unordered_map<uint64_t, size_t> used;
    std::vector<uint8_t> consumed(arrived_.size(), 0);
    std::deque<Arrived> rest;
    for (size_t i = 0; i < arrived_.size(); ++i) {
        if (consumed[i]) continue;
        uint64_t serial = arrived_[i].serial;
        std::vector<size_t> unit{i};
        size_t bytes = arrived_[i].frame.size();
        bool whole = kind_of(arrived_[i].frame) != Msg::WriteBegin;
        for (size_t j = i + 1; !whole && j < arrived_.size(); ++j)
            if (arrived_[j].serial == serial) {
                unit.push_back(j);
                bytes += arrived_[j].frame.size();
                whole = kind_of(arrived_[j].frame) == Msg::WriteEnd;
            }
        bool over = serial && used[serial] && used[serial] + bytes > share;
        if (deferred.count(serial) || !whole || over) {
            deferred.insert(serial);
            rest.push_back(std::move(arrived_[i]));
            continue;
        }
        used[serial] += bytes;
        Peer* p = serial ? peer_by_serial(serial) : nullptr;
        for (size_t k : unit) {
            consumed[k] = 1;
            if (p || !serial) apply_unit(p, arrived_[k].frame);
        }
    }
    arrived_.swap(rest);
    for (auto& pp : peers_) {
        if (!pp->counts_changed) continue;
        pp->counts_changed = false;
        Paired pr = paired(pp->device);
        pr.last_seq = pp->applied_seq;
        pr.msgs_in = pp->msgs_in;
        put_paired(pr);
    }
}

void Server::apply_unit(Peer* p, const std::vector<std::byte>& frame) {
    Reader r(frame.data() + 5, frame.size() - 5);
    if (!p) return route(read_request(r, kNodeDevice));
    handle(*p, kind_of(frame), r);
}

void Server::handle(Peer& p, Msg kind, Reader& r) {
    if (p.closed || (!p.live && kind != Msg::Hello)) return;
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
    case Msg::Summary: return on_summary(p, r);
    case Msg::GroupHashes: return on_group_hashes(p, r);
    case Msg::BucketData: return on_bucket_data(p, r);
    case Msg::WantGroup: return on_want_group(p, r);
    case Msg::WantBuckets: return on_want_buckets(p, r);
    case Msg::Resend: {
        Id id = r.id();
        if (s_.alive(id) && visible(p, id)) send_element(p, id);
        return;
    }
    case Msg::BlobWant: return on_blob_want(p, r);
    case Msg::BlobChunk: return on_blob_chunk(p, r);
    default: return;
    }
}

Id Server::find_paired(uint64_t key) {
    Id viewer;
    w_.query<const Paired>().each([&](Id id, const Paired& pr) {
        if (pr.device >= s_.next_device) s_.next_device = uint32_t(pr.device) + 1;
        if (pr.key == key) viewer = id;
    });
    return viewer;
}

// A first pairing gets a device number that is never reused and a viewer element it owns.
Id Server::pair(uint64_t key) {
    uint16_t device = uint16_t(s_.next_device++);
    w_.set_author(as(device));
    Id viewer = s_.create();
    Id conn = s_.create(viewer);
    w_.set(viewer, Viewer{device});
    Paired pr;
    pr.key = key;
    pr.connection = conn;
    pr.device = device;
    w_.set(viewer, pr);
    w_.collect(as(device));
    w_.set_author(as(kNodeDevice));
    complete_move(viewer, device);
    return viewer;
}

// Each connection is a new session epoch, which fences off anything a replaced one still sends.
void Server::on_hello(Peer& p, Reader& r) {
    uint16_t proto = r.u16();
    uint64_t key = r.u64(), last_run = r.u64(), since = r.u64();
    uint32_t caps = r.u32();
    uint64_t node_msgs = r.u64(), types_held = r.u64();
    if (r.failed() || proto != kProtocol || !key) {
        p.link->close();
        p.closed = true;
        return;
    }
    for (auto& other : peers_)
        if (other.get() != &p && other->key == key && !other->closed) {
            other->link->close();
            other->closed = true;
        }
    Id viewer = find_paired(key);
    bool fresh_pairing = !viewer;
    if (fresh_pairing) viewer = pair(key);
    Paired pr = *w_.get<Paired>(viewer);
    pr.epoch += 1;
    w_.set(viewer, pr);
    p.key = key;
    p.device = pr.device;
    p.viewer = viewer;
    p.conn = pr.connection;
    p.epoch = pr.epoch;
    p.applied_seq = pr.last_seq;
    p.msgs_in = pr.msgs_in;
    p.joined_step = w_.step_number();
    p.live = true;
    w_.set(p.conn, Connection{p.device, 1, 0, 0, w_.step_number()});
    w_.collect(as(kNodeDevice));
    Viewer v = *w_.get<Viewer>(viewer);
    v.caps = caps;
    w_.set_author(as(p.device));
    s_.add(viewer, t_viewer_, &v);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    if (on_join) on_join(w_, viewer);
    w_.flush();
    w_.collect(as(kNodeDevice));
    acknowledged(p.device, node_msgs);
    bool catch_up = !fresh_pairing && last_run == run_ && since && changes_.covers(since);
    welcome(p, catch_up, since, last_run == run_ ? types_held : 0);
    resend_messages(p);
    dispatch_for(p.device);
    deliver_answers(p.device);
    for (auto& [h, m] : missing_)
        if (m.device == p.device) m.asked = 0;
}

// Welcome, the registry past what the device holds of it, then what it missed: everything, or what changed since its step.
void Server::welcome(Peer& p, bool catch_up, uint64_t since, uint64_t types_held) {
    uint64_t label = w_.step_number();
    Device& d = device(p.device);
    p.ack_sent = d.durable;
    p.out.begin(Msg::Welcome);
    p.out.w.u16(p.device);
    p.out.w.u64(run_);
    p.out.w.u64(board_);
    p.out.w.u64(label);
    p.out.w.id(p.viewer);
    p.out.w.u8(catch_up ? 1 : 0);
    p.out.w.u64(p.device < s_.devices.n ? s_.devices[p.device].next_counter : 1);
    p.out.w.u64(d.durable.batches);
    p.out.w.u64(d.durable.msgs);
    p.out.w.u64(p.epoch);
    p.out.w.u64(p.applied_seq);
    p.out.end();
    p.types_sent = size_t(std::min<uint64_t>(types_held, s_.type_count()));
    send_types(p);
    if (catch_up) send_catch_up(p, label, since);
    else send_snapshot(p, label, true);
}

void Server::send_types(Peer& p) {
    for (TypeId t = TypeId(p.types_sent); t < s_.type_count(); ++t) {
        if (s_.type(t).flags & kTypeDead) continue;
        p.out.begin(Msg::TypeDef);
        write_typedef(s_, t, p.out.w);
        p.out.end();
    }
    p.types_sent = s_.type_count();
}

void Server::on_write_begin(Peer& p, Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64();
    r.u64();
    p.skipping = epoch != p.epoch || (seq && seq <= p.applied_seq);
    p.batch_seq = p.skipping ? 0 : seq;
}

// A whole batch is applied: count it with the pairing, then finish releases that waited for it.
void Server::on_write_end(Peer& p) {
    if (!p.skipping && p.batch_seq) {
        p.applied_seq = p.batch_seq;
        p.counts_changed = true;
    }
    p.skipping = false;
    p.batch_seq = 0;
    std::vector<Peer::HeldRelease> held;
    held.swap(p.releases);
    for (auto& h : held) {
        auto it = moving_.find(h.id.v);
        Authority a = authority_of(w_, h.id);
        if (it == moving_.end() || a.device != p.device || a.number != h.number) continue;
        if (h.seq <= p.applied_seq) finish_move(it->second);
        else p.releases.push_back(h);
    }
}

// A numbered message from the device's current session, applied once.
void Server::on_reliable(Peer& p, Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64();
    Msg kind = Msg(r.u8());
    if (r.failed() || epoch != p.epoch || seq <= p.msgs_in) return;
    p.msgs_in = seq;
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

// The device applied the node's messages through a number: delivered answers are done, the rest wait for replies.
void Server::acknowledged(uint16_t device_number, uint64_t upto) {
    Paired pr = paired(device_number);
    if (upto <= pr.msgs_acked) return;
    pr.msgs_acked = upto;
    put_paired(pr);
    Device& d = device(device_number);
    std::vector<Id> done;
    for (auto it = d.sent.begin(); it != d.sent.end() && it->first <= upto;) {
        const PendingRequest* pending_req = pending(it->second);
        if (pending_req && pending_req->stage == RequestStage::Answered && pending_req->msg == it->first) done.push_back(it->second);
        it = d.sent.erase(it);
    }
    for (Id e : done) drop_pending(e);
}

void Server::on_create(Peer& p, Reader& r) {
    Reader peek = r;
    Id id = peek.id();
    bool mine = s_.alive(id) ? owner_of(id) == p.device : id.device() == p.device;
    if (!mine) {
        skip_element(r);
        return;
    }
    bool fresh = !s_.alive(id);
    w_.set_author(as(p.device));
    apply_element(w_, r);
    if (fresh) index_.add(id);
    p.held.set(id, true);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    fix_authority(id);
    each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { note_payloads(p.device, s_.type(t), v); });
}

// An owner's write is applied; a write made under an old authority number becomes a request, or is dropped if the board says so.
void Server::on_state_op(Peer& p, Msg kind, Reader& r) {
    Incoming q;
    q.requester = p.device;
    q.target = r.id();
    uint32_t number = 0;
    std::vector<std::byte> value;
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
    default: {
        q.type = r.u32();
        number = r.u32();
        if (q.type >= s_.meta.n || !unpack_value(r, s_.meta[q.type].size, value)) return;
        q.data = value.data();
        q.size = value.size();
    }
    }
    if (r.failed() || !s_.alive(q.target)) return;
    if (q.type != kNoType && (q.type >= s_.meta.n || !synced(s_, q.type) || q.type == t_auth_)) return;
    TypeId sent_type = q.type;
    std::vector<std::byte> buf;
    if (!upgrade_incoming(q, buf)) {
        w_.report("sync: a value of %s from device %u is in an old layout that cannot be converted; skipped", s_.type(sent_type).name.p, p.device);
        return;
    }
    Authority a = authority_of(w_, q.target);
    if (a.device != p.device || a.number != number) {
        q.req = kStaleWrite | ++next_stale_;
        if (!drop_stale_writes()) route(q);
        return;
    }
    if (auto tag = p.live_tags.find(q.target.v); tag != p.live_tags.end()) {
        if (tag->second > p.batch_seq) return;
        tag->second = p.batch_seq;
    }
    w_.set_author(as(p.device));
    if (q.op == ReqOp::Set && q.type != sent_type) s_.remove(q.target, sent_type);
    if (q.op == ReqOp::Parent && !s_.set_parent(q.target, s_.alive(q.parent) ? q.parent : Id{})) {
        w_.report("sync: device %u's parent link for %llx would close a cycle; refused", p.device, (unsigned long long)q.target.v);
        p.out.begin(Msg::Parent);
        p.out.w.id(q.target);
        p.out.w.id(s_.parent(q.target));
        p.out.end();
    } else if (q.op != ReqOp::Parent) {
        apply_request(q);
    }
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    if (q.op == ReqOp::Set) note_payloads(p.device, s_.type(q.type), q.data);
}

// Latest values between batches; never older than what the element already holds from this device, never stale.
void Server::on_live(Peer& p, Reader& r) {
    uint64_t epoch = r.u64(), tag = r.u64();
    Id id = r.id();
    uint32_t number = r.u32(), n = r.u32();
    if (r.failed() || epoch != p.epoch || !s_.alive(id)) return;
    Authority a = authority_of(w_, id);
    if (a.device != p.device || a.number != number) return;
    uint64_t& last = p.live_tags[id.v];
    if (tag < last) return;
    last = tag;
    std::vector<std::byte> value, buf;
    w_.set_author(as(p.device));
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId t = r.u32();
        if (t >= s_.meta.n || !synced(s_, t) || t == t_auth_ || !unpack_value(r, s_.meta[t].size, value)) {
            if (!r.failed() && t >= s_.meta.n) r.bytes();
            continue;
        }
        const void* v = value.data();
        TypeId to = upgrade(s_, t, v, buf);
        if (to == kNoType) continue;
        if (to != t) s_.remove(id, t);
        s_.add(id, to, s_.meta[to].size ? v : nullptr);
        note_payloads(p.device, s_.type(to), v);
    }
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
}

// A Set in an older layout is converted by field name to the latest; false if it cannot be.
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

bool Server::drop_stale_writes() {
    bool drop = false;
    w_.query<const SyncRules>().each([&](Id, const SyncRules& r) { drop = drop || r.drop_stale_writes; });
    return drop;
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
    auto [bytes, size] = r.bytes();
    q.data = bytes;
    q.size = size;
    return q;
}

// Node code's requests, framed like a device's, take their place among the frames that have arrived so far.
void Server::queue_node_requests() {
    std::vector<Request> reqs = w_.take_requests();
    if (reqs.empty()) return;
    FrameWriter f;
    std::vector<std::byte> entries;
    for (const Request& q : reqs) {
        f.w.clear();
        f.begin(Msg::Request);
        f.w.u64(q.id);
        f.w.u16(kNodeDevice);
        f.w.u8(uint8_t(q.op));
        f.w.id(q.target);
        f.w.u32(q.type);
        f.w.id(q.parent);
        f.w.u32(q.number);
        f.w.u16(q.device);
        f.w.bytes(q.value.data(), q.value.size());
        f.end();
        uint64_t serial = 0;
        size_t at = entries.size();
        entries.resize(at + 8 + f.w.size());
        std::memcpy(entries.data() + at, &serial, 8);
        std::memcpy(entries.data() + at + 8, f.w.buf().data(), f.w.size());
    }
    std::lock_guard<std::mutex> g(rx_->mu);
    rx_->inbox.insert(rx_->inbox.end(), entries.begin(), entries.end());
}

// An owner's answer to a request the node forwarded; an approved take starts the move.
void Server::on_result(Peer& p, Reader& r) {
    r.u64();
    Id e(r.u64());
    Status st = Status(r.u8());
    uint64_t step = r.u64();
    const PendingRequest* pr = r.failed() ? nullptr : static_cast<const PendingRequest*>(s_.get(e, t_pending_));
    if (!pr || pr->stage != RequestStage::Sent || pr->owner != p.device) return;
    if (pr->op == ReqOp::TakeAuthority && st == Status::Applied) return begin_handshake(e);
    answer(e, st, step);
}

void Server::on_release(Peer& p, Reader& r) {
    Id id = r.id();
    uint32_t number = r.u32();
    uint64_t seq = r.u64();
    auto it = moving_.find(id.v);
    Authority a = authority_of(w_, id);
    if (r.failed() || it == moving_.end() || a.device != p.device || a.number != number) return;
    if (seq > p.applied_seq) return p.releases.push_back({id, number, seq});
    finish_move(it->second);
}

void Server::on_summary(Peer& p, Reader& r) {
    OwnedSums& o = owned(p.device);
    for (uint32_t b = 0; b < kBuckets; ++b)
        if (o.dirty[b]) {
            o.sums[b] = owned_sum(b, p.device);
            o.dirty[b] = 0;
        }
    for (uint32_t g = 0; g < kGroups && !r.failed(); ++g) {
        uint64_t theirs = r.u64(), mine = 0;
        for (uint32_t k = 0; k < 256; ++k) mine += o.sums[g * 256 + k];
        if (theirs == mine) continue;
        p.out.begin(Msg::WantGroup);
        p.out.w.u32(g);
        p.out.end();
    }
}

void Server::on_group_hashes(Peer& p, Reader& r) {
    uint32_t g = r.u32();
    if (g >= kGroups) return;
    OwnedSums& o = owned(p.device);
    std::vector<uint32_t> want;
    for (uint32_t k = 0; k < 256 && !r.failed(); ++k) {
        uint32_t b = g * 256 + k;
        if (o.dirty[b]) {
            o.sums[b] = owned_sum(b, p.device);
            o.dirty[b] = 0;
        }
        if (r.u64() != o.sums[b]) want.push_back(b);
    }
    if (want.empty()) return;
    repairs_ += want.size();
    p.out.begin(Msg::WantBuckets);
    p.out.w.u32(uint32_t(want.size()));
    for (uint32_t b : want) p.out.w.u32(b);
    p.out.end();
}

// The owner's authoritative copy of one bucket: its missing elements were deleted there; moved ones are re-sent.
void Server::on_bucket_data(Peer& p, Reader& r) {
    uint32_t b = r.u32(), n = r.u32();
    if (b >= kBuckets) return;
    std::vector<Id> got;
    w_.set_author(as(p.device));
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        Reader peek = r;
        Id id = peek.id();
        bool mine = s_.alive(id) ? owner_of(id) == p.device : id.device() == p.device;
        if (!mine) {
            skip_element(r);
            continue;
        }
        bool fresh = !s_.alive(id);
        got.push_back(apply_element(w_, r));
        if (fresh) index_.add(id);
        p.held.set(id, true);
    }
    w_.collect(as(p.device));
    std::vector<Id> stale, resend;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) != p.device || std::find(got.begin(), got.end(), id) != got.end()) return;
        (moved_.count(id.v) ? resend : stale).push_back(id);
    });
    for (Id id : stale) s_.destroy(id);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    for (Id id : got) fix_authority(id);
    for (Id id : resend) send_element(p, id);
}

void Server::on_want_group(Peer& p, Reader& r) {
    uint32_t g = r.u32();
    if (g >= kGroups) return;
    refresh_sums(p);
    p.out.begin(Msg::GroupHashes);
    p.out.w.u32(g);
    for (uint32_t k = 0; k < 256; ++k) p.out.w.u64(p.sums[g * 256 + k]);
    p.out.end();
}

void Server::on_want_buckets(Peer& p, Reader& r) {
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        uint32_t b = r.u32();
        if (b >= kBuckets) continue;
        std::vector<Id> ids;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) != p.device && visible(p, id)) ids.push_back(id);
        });
        p.out.begin(Msg::BucketData);
        p.out.w.u32(b);
        p.out.w.u32(uint32_t(ids.size()));
        for (Id id : ids) {
            encode_element(w_, id, override_for(id, p.viewer), p.out.w);
            p.held.set(id, true);
        }
        p.out.end();
    }
}

void Server::on_blob_want(Peer& p, Reader& r) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t offset = r.u64();
    if (!r.failed()) serve(p, h, base, offset);
}

// A finished upload is answered to everyone who asked for it meanwhile.
void Server::on_blob_chunk(Peer& p, Reader& r) {
    Hash128 done;
    if (!uploads_[p.device].add(r, w_.payloads(), w_.step_number(), done)) return;
    origin_[done] = p.device;
    missing_.erase(done);
    auto it = waiters_.find(done);
    if (it == waiters_.end()) return;
    std::vector<uint64_t> serials;
    serials.swap(it->second);
    waiters_.erase(it);
    Hash128 prev = w_.payloads().previous(done);
    for (uint64_t serial : serials)
        if (Peer* q = peer_by_serial(serial); q && q->live && !q->closed) serve(*q, done, q->pushed.count(prev) ? prev : Hash128{}, 0);
}

// Sends a payload in chunks, as the part after a base the peer holds when it is a prefix; waits for it if not here yet.
void Server::serve(Peer& p, Hash128 h, Hash128 base, uint64_t offset) {
    auto data = w_.payloads().fetch(h, w_.step_number()) ? w_.payloads().share(h) : nullptr;
    if (!data) {
        auto& list = waiters_[h];
        if (std::find(list.begin(), list.end(), p.serial) == list.end()) list.push_back(p.serial);
        return;
    }
    size_t skip = 0;
    if (base) {
        const auto* b = w_.payloads().fetch(base, w_.step_number());
        if (b && b->size() <= data->size() && std::equal(b->begin(), b->end(), data->begin())) skip = b->size();
        else base = {}, offset = 0;
    }
    p.lanes.transfer(h, std::move(data), base, skip, offset);
    p.pushed.insert(h);
}

// Payloads a peer cannot have, made after it joined by another device, go unasked, on arrival if still coming.
void Server::offer_payloads(Peer& p, const TypeInfo& t, const void* value) {
    for_each_hash_in(t, value, [&](Hash128 h) {
        if (p.pushed.count(h)) return;
        if (!w_.payloads().has(h)) {
            auto m = missing_.find(h);
            if (m != missing_.end() && m->second.device != p.device) serve(p, h, {}, 0);
            return;
        }
        auto it = origin_.find(h);
        if (w_.payloads().born(h) <= p.joined_step || it == origin_.end() || it->second == p.device) return;
        Hash128 base = w_.payloads().previous(h);
        serve(p, h, p.pushed.count(base) ? base : Hash128{}, 0);
    });
}

// The node keeps every payload the board names: one a device announced is asked for if it has not arrived in time.
void Server::note_payloads(uint16_t from, const TypeInfo& t, const void* value) {
    for_each_hash_in(t, value, [&](Hash128 h) {
        if (!w_.payloads().fetch(h, w_.step_number())) missing_.try_emplace(h, Missing{from, w_.step_number(), 0});
    });
}

void Server::pull_missing() {
    uint64_t now = w_.step_number();
    for (auto it = missing_.begin(); it != missing_.end();) {
        Missing& m = it->second;
        if (w_.payloads().has(it->first) || !w_.payloads().refs(it->first)) {
            it = missing_.erase(it);
            continue;
        }
        Peer* p = peer_of(m.device);
        bool due = now >= m.since + timing_.pull_wait && (!m.asked || now >= m.asked + timing_.pull_wait);
        if (p && due) {
            Hash128 base;
            uint64_t offset = uploads_[m.device].have(it->first, base);
            if (!offset) base = w_.payloads().has(w_.payloads().previous(it->first)) ? w_.payloads().previous(it->first) : Hash128{};
            write_want(p->out, it->first, base, offset);
            m.asked = now;
        }
        ++it;
    }
}

// Every request ends as applied, refused or gone; the owner decides, the node decides for what it owns.
void Server::route(const Incoming& q) {
    if (!s_.alive(q.target)) return answer_now(q, Status::Gone);
    if (!valid(q)) return answer_now(q, Status::Refused);
    if (q.op == ReqOp::TakeAuthority) return on_take(q);
    if (q.op == ReqOp::Move) return on_move(q);
    uint16_t owner = owner_of(q.target);
    if (owner == q.requester) return answer_now(q, Status::Refused);
    if (owner == kNodeDevice) return answer_now(q, decide_on_node(q));
    forward(q, owner);
}

bool Server::valid(const Incoming& q) const {
    if (q.op != ReqOp::Set && q.op != ReqOp::Remove) return true;
    if (q.type >= s_.meta.n || q.type == t_auth_ || !synced(s_, q.type)) return false;
    return q.op == ReqOp::Remove || q.size == s_.meta[q.type].size;
}

Status Server::decide_on_node(const Incoming& q) {
    RequestView v{q.requester, q.op, q.target, q.type, q.parent, q.device, q.number, q.data, q.size};
    if (request_policy && !request_policy(w_, v)) return Status::Refused;
    if (q.op == ReqOp::TakeAuthority) {
        complete_move(q.target, q.requester);
        return Status::Applied;
    }
    return apply_request(q) ? Status::Applied : Status::Refused;
}

bool Server::apply_request(const Incoming& q) {
    Author prev = w_.author();
    w_.collect(prev);
    w_.set_author(as(q.requester));
    bool ok = true;
    switch (q.op) {
    case ReqOp::Set: s_.add(q.target, q.type, q.size ? q.data : nullptr); break;
    case ReqOp::Remove: s_.remove(q.target, q.type); break;
    case ReqOp::Destroy: s_.destroy(q.target); break;
    case ReqOp::Parent: ok = s_.set_parent(q.target, s_.alive(q.parent) ? q.parent : Id{}); break;
    default: ok = false;
    }
    w_.collect(as(q.requester));
    w_.set_author(prev);
    return ok;
}

// Held for the owner until it is reachable; a Set replaces the requester's previous waiting Set of the same component.
void Server::forward(const Incoming& q, uint16_t owner) {
    if (merge(q, owner)) return;
    Id e = hold(q, owner, RequestStage::Waiting);
    last_waiting_[owner] = e;
    dispatch(e);
}

bool Server::merge(const Incoming& q, uint16_t owner) {
    auto it = last_waiting_.find(owner);
    if (q.op != ReqOp::Set || !q.req || it == last_waiting_.end()) return false;
    const auto* cur = static_cast<const PendingRequest*>(s_.get(it->second, t_pending_));
    if (!cur || cur->stage != RequestStage::Waiting || cur->op != ReqOp::Set || !cur->req || cur->msg) return false;
    if (cur->requester != q.requester || cur->target != q.target || cur->type != q.type) return false;
    PendingRequest pr = *cur;
    pr.req = q.req;
    stash(pr, q);
    put_pending(it->second, pr);
    hold_payloads(it->second, q);
    return true;
}

void Server::stash(PendingRequest& pr, const Incoming& q) { pr.value = q.size ? w_.payloads().put(q.data, q.size, w_.step_number()) : Hash128{}; }

// Every payload the value names gets a HeldPayload child, so it stays referenced and saved while the request waits.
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
    if (const PendingRequest* cur = this->pending(pending)) {
        PendingRequest pr = *cur;
        unsend(pending, pr);
    }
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
    if (stage == RequestStage::Waiting) waiting_[owner][pr.order] = e;
    if (stage == RequestStage::Moving) moving_[q.target.v] = e;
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
    if (const auto* v = pr.value ? w_.payloads().fetch(pr.value, w_.step_number()) : nullptr) {
        q.data = v->data();
        q.size = v->size();
    }
    return q;
}

// A held request's message to a device gets the next number for that device and is kept until the device acknowledges it.
void Server::message(uint16_t to, Id pending_id, PendingRequest& pr) {
    Paired pd = paired(to);
    pr.msg = ++pd.msgs_out;
    pr.msg_to = to;
    put_paired(pd);
    put_pending(pending_id, pr);
    device(to).sent[pr.msg] = pending_id;
    if (Peer* p = peer_of(to)) write_message(*p, pr.msg, pending_id, pr);
}

// What the held request says to its device at its stage: a request to decide, a move to make, or an answer.
void Server::write_message(Peer& p, uint64_t seq, Id pending_id, const PendingRequest& pr) {
    Writer body;
    Msg kind = Msg::Request;
    switch (pr.stage) {
    case RequestStage::Waiting:
    case RequestStage::Sent: {
        const auto* value = pr.value ? w_.payloads().fetch(pr.value, w_.step_number()) : nullptr;
        body.u64(pending_id.v);
        body.u16(pr.requester);
        body.u8(uint8_t(pr.op));
        body.id(pr.target);
        body.u32(pr.type);
        body.id(pr.parent);
        body.u32(pr.number);
        body.u16(pr.device);
        body.bytes(value ? value->data() : nullptr, value ? value->size() : 0);
        if (value && pr.type < s_.meta.n && value->size() == s_.meta[pr.type].size) offer_payloads(p, s_.type(pr.type), value->data());
        break;
    }
    case RequestStage::Moving:
        kind = Msg::MoveAsk;
        body.id(pr.target);
        body.u16(pr.device);
        body.u32(authority_of(w_, pr.target).number);
        break;
    case RequestStage::Answered:
        kind = Msg::Result;
        body.u64(pr.first);
        body.u64(pr.req);
        body.u8(uint8_t(pr.status));
        body.u64(pr.step);
        body.id(pr.target);
        body.u32(pr.type);
        body.u8(uint8_t(pr.op));
        break;
    }
    write_reliable(p.out, p.epoch, seq, kind, body.buf().data(), body.size());
}

// After a reconnect, every message the device has not acknowledged goes again under its number, in order.
void Server::resend_messages(Peer& p) {
    Device& d = device(p.device);
    std::vector<std::pair<uint64_t, Id>> list(d.sent.begin(), d.sent.end());
    for (auto [seq, e] : list) {
        const PendingRequest* cur = pending(e);
        if (!cur || cur->msg != seq || cur->msg_to != p.device) {
            d.sent.erase(seq);
            continue;
        }
        PendingRequest pr = *cur;
        if (pr.stage == RequestStage::Waiting) {
            waiting_[pr.owner].erase(pr.order);
            pr.stage = RequestStage::Sent;
            put_pending(e, pr);
        }
        if (pr.stage == RequestStage::Moving) asked_.insert(e.v);
        write_message(p, seq, e, pr);
    }
}

// The held request no longer speaks to the device its message was for.
void Server::unsend(Id pending_id, PendingRequest& pr) {
    if (!pr.msg) return;
    auto it = devices_.find(pr.msg_to);
    if (it != devices_.end()) it->second.sent.erase(pr.msg);
    pr.msg = 0;
    pr.msg_to = 0;
    put_pending(pending_id, pr);
}

// What the device's numbered traffic has reached, kept per step until the saver has that step on disk; only then acknowledged.
void Server::record_acks(Peer& p, uint64_t label) {
    Device& d = device(p.device);
    Acked last = d.acks.empty() ? d.durable : d.acks.back();
    if (last.batches != p.applied_seq || last.msgs != p.msgs_in) d.acks.push_back(Acked{label, p.applied_seq, p.msgs_in});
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

// The first take of an element moves it; a take while a move is under way, or against a stale owner, asks the next owner.
void Server::on_take(const Incoming& q) {
    Authority a = authority_of(w_, q.target);
    if (a.device == q.requester) return answer_now(q, Status::Applied);
    auto mv = moving_.find(q.target.v);
    Incoming t = q;
    t.device = q.requester;
    if (mv == moving_.end() && q.number == a.number) {
        if (a.device == kNodeDevice) {
            complete_move(q.target, q.requester);
            return answer_now(q, Status::Applied);
        }
        return dispatch(hold(t, a.device, RequestStage::Moving));
    }
    uint16_t next = mv != moving_.end() ? pending(mv->second)->device : a.device;
    forward(t, next);
}

void Server::on_move(const Incoming& q) {
    Authority a = authority_of(w_, q.target);
    if (a.device != q.requester || moving_.count(q.target.v)) return answer_now(q, Status::Refused);
    if (q.device == a.device) return answer_now(q, Status::Applied);
    if (a.device == kNodeDevice) {
        complete_move(q.target, q.device);
        return answer_now(q, Status::Applied);
    }
    dispatch(hold(q, a.device, RequestStage::Moving));
}

void Server::move(Id id, uint16_t device) {
    if (!s_.alive(id)) return;
    Authority a = authority_of(w_, id);
    if (a.device == device || moving_.count(id.v)) return;
    if (a.device == kNodeDevice) return complete_move(id, device);
    Incoming q;
    q.requester = kNodeDevice;
    q.op = ReqOp::Move;
    q.target = id;
    q.number = a.number;
    q.device = device;
    dispatch(hold(q, a.device, RequestStage::Moving));
}

void Server::take(Id id, uint16_t device) {
    if (!s_.alive(id)) return;
    if (auto mv = moving_.find(id.v); mv != moving_.end()) answer(mv->second, Status::Refused, w_.step_number() + 1);
    complete_move(id, device);
    dispatch_for(device);
}

// An owner approved a take: the element moves from it to the requester by handshake.
void Server::begin_handshake(Id e) {
    PendingRequest pr = *pending(e);
    unsend(e, pr);
    waiting_[pr.owner].erase(pr.order);
    pr.stage = RequestStage::Moving;
    pr.device = pr.requester;
    put_pending(e, pr);
    moving_[pr.target.v] = e;
    asked_.erase(e.v);
    dispatch(e);
}

void Server::finish_move(Id e) {
    PendingRequest pr = *pending(e);
    moving_.erase(pr.target.v);
    asked_.erase(e.v);
    complete_move(pr.target, pr.device);
    answer(e, Status::Applied, w_.step_number() + 1);
    dispatch_for(pr.device);
}

// Sends a held request or move to its owner once the owner is connected and no move of the element is under way.
void Server::dispatch(Id e) {
    const PendingRequest* cur = pending(e);
    if (!cur) return;
    PendingRequest pr = *cur;
    if (pr.stage == RequestStage::Moving) {
        Peer* owner = peer_of(pr.owner);
        if (!owner || !asked_.insert(e.v).second) return;
        if (pr.msg && pr.msg_to == pr.owner) return write_message(*owner, pr.msg, e, pr);
        unsend(e, pr);
        return message(pr.owner, e, pr);
    }
    if (pr.stage != RequestStage::Waiting) return;
    if (auto mv = moving_.find(pr.target.v); mv != moving_.end() && mv->second != e) return;
    if (!s_.alive(pr.target)) return answer(e, Status::Gone, w_.step_number() + 1);
    retarget(e, pr);
    if (pr.owner == kNodeDevice) return answer(e, decide_on_node(incoming_of(pr)), w_.step_number() + 1);
    Peer* owner = peer_of(pr.owner);
    if (!owner) return;
    waiting_[pr.owner].erase(pr.order);
    pr.stage = RequestStage::Sent;
    if (pr.msg && pr.msg_to == pr.owner) {
        put_pending(e, pr);
        return write_message(*owner, pr.msg, e, pr);
    }
    unsend(e, pr);
    message(pr.owner, e, pr);
}

// A held request follows its element to whoever owns it now.
void Server::retarget(Id e, PendingRequest& pr) {
    uint16_t now = owner_of(pr.target);
    if (now == pr.owner) return;
    waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
    unsend(e, pr);
    pr.owner = now;
    put_pending(e, pr);
    waiting_[now][pr.order] = e;
}

void Server::dispatch_for(uint16_t owner) {
    std::vector<Id> ids;
    for (auto& [order, e] : waiting_[owner]) ids.push_back(e);
    for (auto& [target, e] : moving_)
        if (const PendingRequest* pr = pending(e); pr && pr->owner == owner) ids.push_back(e);
    for (Id e : ids) dispatch(e);
}

// The answer is kept, saved, until the requester acknowledges it; the node's own requests settle at once.
void Server::answer(Id e, Status st, uint64_t step) {
    const PendingRequest* cur = pending(e);
    if (!cur) return;
    PendingRequest pr = *cur;
    waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
    if (auto it = moving_.find(pr.target.v); it != moving_.end() && it->second == e) moving_.erase(it);
    asked_.erase(e.v);
    unsend(e, pr);
    if (pr.req && pr.requester == kNodeDevice) w_.settle(pr.first, pr.req, st, step);
    if (!pr.req || pr.requester == kNodeDevice) return drop_pending(e);
    pr.stage = RequestStage::Answered;
    pr.status = st;
    pr.step = step;
    put_pending(e, pr);
    if (peer_of(pr.requester)) message(pr.requester, e, pr);
    else answered_[pr.requester].push_back(e);
}

// An answer for a request the node decided at once, held like any other until the requester acknowledges it.
void Server::answer_now(const Incoming& q, Status st) {
    if (!q.req) return;
    uint64_t step = w_.step_number() + 1;
    if (q.requester == kNodeDevice) return w_.settle(q.req, q.req, st, step);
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
        if (!cur || cur->stage != RequestStage::Answered || cur->msg) continue;
        PendingRequest pr = *cur;
        message(requester, e, pr);
    }
}

// Setting where an element's logic runs moves its authority there.
void Server::run_logic_moves() {
    std::vector<Id> ids;
    ids.swap(logic_moves_);
    for (Id id : ids)
        if (const LogicOn* lo = w_.get<LogicOn>(id); lo && owner_of(id) != lo->device) move(id, lo->device);
}

void Server::complete_move(Id id, uint16_t to) {
    Authority a = authority_of(w_, id);
    auth_prev_.emplace(id.v, a.device);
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

// Only the node writes Authority: whatever a device sends, the element ends up with the node's view of it.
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

// Between steps: a gone device loses its presence, requests it had not answered wait for it, its connection says so.
void Server::cleanup(Peer& p) {
    p.closed = true;
    p.link->close();
    if (!p.live || peer_of(p.device)) return;
    if (s_.alive(p.conn)) {
        Connection c = *w_.get<Connection>(p.conn);
        c.connected = 0;
        c.last_seen_step = w_.step_number();
        w_.set(p.conn, c);
        w_.collect(as(kNodeDevice));
    }
    std::vector<Id> transient;
    w_.query<const Transient>().each([&](Id id, const Transient&) {
        if (owner_of(id) == p.device) transient.push_back(id);
    });
    w_.set_author(as(p.device));
    for (Id id : transient) s_.destroy(id);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
    std::vector<std::pair<Id, PendingRequest>> sent;
    w_.query<const PendingRequest>().each([&](Id e, const PendingRequest& pr) {
        if (pr.owner == p.device && (pr.stage == RequestStage::Sent || pr.stage == RequestStage::Moving)) sent.push_back({e, pr});
    });
    for (auto& [e, pr] : sent) {
        asked_.erase(e.v);
        if (pr.stage != RequestStage::Sent) continue;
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
    bool summary = steps_ % std::max<uint32_t>(1, timing_.state_ticks * std::max<uint32_t>(1, timing_.summary_every)) == 0;
    if (summary) {
        Payloads& pl = w_.payloads();
        pl.sweep(w_.step_number(), payload_grace);
        std::erase_if(origin_, [&](const auto& kv) { return !pl.has(kv.first) && !pl.refs(kv.first); });
        std::erase_if(waiters_, [&](const auto& kv) { return !pl.refs(kv.first); });
    }
    pull_missing();
    for (auto& pp : peers_) {
        Peer& p = *pp;
        if (!p.live || p.closed || p.dead) continue;
        send_types(p);
        stream_step(p, label, changes, ops);
        record_acks(p, label);
        if (summary) send_summary(p);
        if (!p.lanes.flush(*p.link, timing_.bulk_budget)) p.dead = true;
    }
    auth_prev_.clear();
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
        if (op.op == Op::Add && op.type == t_logic_) logic_moves_.push_back(op.id);
        if (op.op == Op::Remove && op.type == t_auth_) moved_.erase(op.id.v);
        if (op.op == Op::Destroy) {
            moved_.erase(op.id.v);
            changes_.deleted(op.id, label);
            for (auto& pp : peers_) {
                pp->state_q.forget(op.id);
                pp->live_q.forget(op.id);
                pp->live_tags.erase(op.id.v);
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
        if (c.type == t_logic_) logic_moves_.push_back(c.id);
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

// Structure goes at once with the values it carries; other values wait in the element's queue, live ones also go live.
void Server::stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    for (const LoggedOp& lo : ops) stream_op(p, lo);
    for (auto [target, viewer] : reverts_)
        if (viewer == p.viewer && p.held.has(target) && s_.alive(target)) send_element(p, target);
    for (const Change& c : changes) queue_change(p, c, label);
    uint64_t gap = std::max<uint32_t>(1, timing_.state_ticks);
    p.state_q.flush(label, timing_.frame_budget, [&](Id) { return gap; }, [&](Id id, const std::vector<TypeId>& types) { return send_values(p, id, types); });
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.w.u64(p.state_q.through(label));
    p.out.end();
    p.live_q.flush(label, timing_.frame_budget, [&](Id id) { return live_gap(p, id); },
                   [&](Id id, const std::vector<TypeId>& types) { return send_live(p, id, types, label); });
}

void Server::stream_op(Peer& p, const LoggedOp& lo) {
    const StructOp& op = lo.op;
    Id id = op.id;
    if (lo.author.device == p.device || (op.op != Op::Destroy && owner_of(id) == p.device)) return;
    switch (op.op) {
    case Op::Create:
        if (!p.held.has(id) && s_.alive(id) && visible(p, id)) send_element(p, id);
        break;
    case Op::Destroy:
        if (!p.held.has(id) && !p.anchors.has(id)) break;
        p.out.begin(Msg::Destroy);
        p.out.w.id(id);
        p.out.end();
        p.held.set(id, false);
        p.anchors.set(id, false);
        break;
    case Op::Parent:
        if (!s_.alive(id) || created_.has(id)) break;
        if (!p.held.has(id)) {
            if (visible(p, id)) send_subtree(p, id);
        } else if (!visible(p, id)) {
            hide_subtree(p, id);
        } else {
            p.out.begin(Msg::Parent);
            p.out.w.id(id);
            p.out.w.id(s_.parent(id));
            p.out.end();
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
        if (!p.held.has(id) || !synced(s_, op.type) || op.type == t_auth_ || created_.has(id)) break;
        if (op.op == Op::Add) {
            send_set(p, id, op.type);
            break;
        }
        p.out.begin(Msg::Remove);
        p.out.w.id(id);
        p.out.w.u32(op.type);
        p.out.w.u32(authority_of(w_, id).number);
        p.out.end();
        break;
    }
}

// Authority changes go to everyone holding the element and to its old and new owner; values join the element's queue.
void Server::queue_change(Peer& p, const Change& c, uint64_t label) {
    if (!s_.alive(c.id)) return;
    if (c.type == t_auth_) {
        auto prev = auth_prev_.find(c.id.v);
        bool involved = owner_of(c.id) == p.device || (prev != auth_prev_.end() && prev->second == p.device);
        if (p.held.has(c.id)) send_set(p, c.id, c.type);
        else if (involved) send_element(p, c.id);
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
    if (!p.held.has(target) || !s_.get(target, c.type) || owner_of(target) == p.device) return;
    if (structural_.covers(s_, target)) {
        send_set(p, target, c.type);
        return;
    }
    p.state_q.mark(target, c.type, label);
    if (live_policy(p, target)) p.live_q.mark(target, c.type, label);
}

// An element's queued changes, exact; whatever live was about to send of it is now covered.
size_t Server::send_values(Peer& p, Id id, const std::vector<TypeId>& types) {
    if ((!p.held.has(id) && !p.anchors.has(id)) || !s_.alive(id) || owner_of(id) == p.device) return 0;
    size_t bytes = 0;
    for (TypeId t : types) bytes += send_set(p, id, t);
    p.live_q.forget(id);
    p.lanes.drop_live(id);
    return bytes;
}

// One live frame per element, carrying all its queued changes; listed components rounded to the policy's precision.
size_t Server::send_live(Peer& p, Id id, const std::vector<TypeId>& types, uint64_t label) {
    const LiveSync* ls = live_policy(p, id);
    if (!ls || !p.held.has(id) || !s_.alive(id) || owner_of(id) == p.device) return 0;
    const std::vector<uint64_t>* listed = s_.has(id, t_tr_) ? nullptr : lists_.get(w_, ls->types);
    if (std::none_of(types.begin(), types.end(), [&](TypeId t) { return live_type(s_, listed, t); })) return 0;
    Id ov = override_for(id, p.viewer);
    FrameWriter f;
    f.begin(Msg::Live);
    f.w.u64(p.epoch);
    f.w.u64(label);
    f.w.id(id);
    f.w.u32(authority_of(w_, id).number);
    size_t count_at = f.w.size();
    f.w.u32(0);
    uint32_t n = 0;
    std::vector<std::byte> rounded;
    for (TypeId t : types) {
        const void* ovv = ov ? s_.get(ov, t) : nullptr;
        const void* v = ovv ? ovv : s_.get(id, t);
        if (!v) continue;
        offer_payloads(p, s_.type(t), v);
        size_t size = s_.meta[t].size;
        if (ls->precision > 0 && size && live_type(s_, listed, t)) {
            rounded.assign(static_cast<const std::byte*>(v), static_cast<const std::byte*>(v) + size);
            round_floats(s_.type(t), rounded.data(), ls->precision);
            v = rounded.data();
        }
        f.w.u32(t);
        pack_value(f.w, v, size);
        ++n;
    }
    f.w.patch_u32(count_at, n);
    f.end();
    p.lanes.live(id, f.w.buf().data(), f.w.size());
    return f.w.size();
}

// Steps between live sends: the policy's rate, every step for presence.
uint64_t Server::live_gap(const Peer& p, Id id) {
    const LiveSync* ls = live_policy(p, id);
    float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : timing_.steps_per_second;
    return std::max<uint64_t>(1, uint64_t(timing_.steps_per_second / hz));
}

// The element's live policy for this viewer: presence always, else its LiveSync when the viewer is listed.
const LiveSync* Server::live_policy(const Peer& p, Id id) {
    const LiveSync* ls = w_.get<LiveSync>(id);
    if (ls && allows(ls->viewers_mode, ls->viewers, p.viewer)) return ls;
    return s_.has(id, t_tr_) ? &kPresence : nullptr;
}

void Server::send_summary(Peer& p) {
    refresh_sums(p);
    p.out.begin(Msg::Summary);
    for (uint32_t g = 0; g < kGroups; ++g) {
        uint64_t sum = 0;
        for (uint32_t k = 0; k < 256; ++k) sum += p.sums[g * 256 + k];
        p.out.w.u64(sum);
    }
    p.out.end();
}

// What the peer holds: its own elements, what it may see, and as placements the hidden ancestors of its own.
void Server::hold_visible(Peer& p, IdSet& needed) {
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) {
            Id id = s_.tables[ti].ids[r];
            if (owner_of(id) != p.device) continue;
            for (Id a = s_.parent(id); a && !needed.has(a); a = s_.parent(a)) needed.set(a, true);
        }
}

// Everything the peer should hold after step `label`, ancestors first, hashing it in the same pass; hidden elements come as hides.
void Server::send_snapshot(Peer& p, uint64_t label, bool include_own) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    std::fill(p.sums.begin(), p.sums.end(), 0);
    std::fill(p.dirty.begin(), p.dirty.end(), 0);
    IdSet needed;
    hold_visible(p, needed);
    std::vector<Id> stack;
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r)
            if (!s_.parent(s_.tables[ti].ids[r])) stack.push_back(s_.tables[ti].ids[r]);
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (s_.has(e, t_pending_) || s_.has(e, t_over_)) continue;
        if (owner_of(e) == p.device) {
            p.held.set(e, true);
            if (include_own) send_element(p, e);
        } else if (visible(p, e)) {
            size_t at = p.out.w.size();
            send_element(p, e);
            p.sums[bucket_of(e)] += XXH3_64bits(p.out.w.buf().data() + at + 5, p.out.w.size() - at - 5);
        } else {
            send_hide(p, e, needed.has(e));
        }
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.w.u64(label);
    p.out.end();
    p.out.begin(Msg::Joined);
    p.out.w.u64(label);
    p.out.end();
}

// A returning peer that has every change through `since` gets only what changed after it: elements, hides and deletes.
void Server::send_catch_up(Peer& p, uint64_t label, uint64_t since) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    IdSet needed;
    hold_visible(p, needed);
    std::vector<Id> stack;
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r)
            if (!s_.parent(s_.tables[ti].ids[r])) stack.push_back(s_.tables[ti].ids[r]);
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (s_.has(e, t_pending_) || s_.has(e, t_over_)) continue;
        if (owner_of(e) == p.device || visible(p, e)) p.held.set(e, true);
        else if (needed.has(e)) p.anchors.set(e, true);
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
    std::vector<std::pair<uint32_t, Id>> changed;
    changes_.changed_since(since, index_, w_, [&](Id id) {
        uint32_t depth = 0;
        for (Id a = s_.parent(id); a; a = s_.parent(a)) ++depth;
        changed.push_back({depth, id});
    });
    std::sort(changed.begin(), changed.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first < b.first : a.second.v < b.second.v; });
    for (auto [depth, id] : changed) {
        if (s_.has(id, t_pending_) || s_.has(id, t_over_)) continue;
        if (owner_of(id) == p.device || visible(p, id)) send_element(p, id);
        else send_hide(p, id, needed.has(id));
    }
    changes_.deleted_since(since, [&](Id id) {
        p.out.begin(Msg::Destroy);
        p.out.w.id(id);
        p.out.end();
    });
    std::fill(p.dirty.begin(), p.dirty.end(), 1);
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.w.u64(label);
    p.out.end();
    p.out.begin(Msg::Joined);
    p.out.w.u64(label);
    p.out.end();
}

void Server::send_element(Peer& p, Id id) {
    p.out.begin(Msg::Create);
    encode_element(w_, id, override_for(id, p.viewer), p.out.w);
    p.out.end();
    p.held.set(id, true);
    p.anchors.set(id, false);
    p.state_q.forget(id);
    p.live_q.forget(id);
    p.lanes.drop_live(id);
    Id ov = override_for(id, p.viewer);
    each_component(w_, id, ov, [&](TypeId t, const void* v, size_t) { offer_payloads(p, s_.type(t), v); });
}

// Hidden from this viewer: dropped there, or kept as a placement when the viewer's own elements sit under it.
void Server::send_hide(Peer& p, Id id, bool keep) {
    p.out.begin(Msg::Hide);
    p.out.w.u8(keep ? 1 : 0);
    if (keep) {
        encode_placement(w_, id, p.out.w);
    } else {
        p.out.w.id(id);
        p.out.w.id(s_.parent(id));
        p.out.w.u32(0);
    }
    p.out.end();
    p.held.set(id, false);
    p.anchors.set(id, keep);
}

void Server::send_subtree(Peer& p, Id id) {
    std::vector<Id> stack{id};
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (!visible(p, e)) continue;
        if (owner_of(e) != p.device) send_element(p, e);
        for (Id c : s_.kids(e)) stack.push_back(c);
    }
}

// Hiding never deletes there: the peer's own elements stay, and their hidden ancestors stay as placements.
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
        if (p.held.has(e) || anchor != p.anchors.has(e)) send_hide(p, e, anchor);
    }
}

size_t Server::send_set(Peer& p, Id id, TypeId t) {
    Id ov = override_for(id, p.viewer);
    const void* ovv = ov ? s_.get(ov, t) : nullptr;
    const void* v = ovv ? ovv : s_.get(id, t);
    if (!v) return 0;
    offer_payloads(p, s_.type(t), v);
    size_t at = p.out.w.size();
    p.out.begin(Msg::Set);
    p.out.w.id(id);
    p.out.w.u32(t);
    p.out.w.u32(authority_of(w_, id).number);
    pack_value(p.out.w, v, s_.meta[t].size);
    p.out.end();
    return p.out.w.size() - at;
}

} // namespace dv::sync
