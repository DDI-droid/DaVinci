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
    FrameWriter out;
    bool live = false, closed = false, dead = false, skipping = false;
    uint64_t key = 0;
    uint16_t device = 0;
    Id viewer, conn;
    IdSet held, anchors;
    size_t types_sent = 0;
    uint64_t applied_seq = 0, batch_seq = 0;
    std::vector<HeldRelease> releases;
    std::vector<std::pair<Id, TypeId>> deferred, live_pending;
    std::unordered_map<uint64_t, uint64_t> live_due;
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
    case Msg::Remove:
    case Msg::Live:
    case Msg::Request:
    case Msg::Result:
    case Msg::Release:
    case Msg::Blob: return true;
    default: return false;
    }
}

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

// Requests the node held when it stopped: those already sent go out again, moves are asked again.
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

std::vector<std::byte> Server::take_inbox() {
    std::vector<std::byte> out;
    std::lock_guard<std::mutex> g(rx_->mu);
    out.swap(rx_->inbox);
    return out;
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

// Every frame in the order it arrived; the node's own requests (serial 0) took their place when they were made.
void Server::step_begin() {
    drop_closed_peers();
    run_logic_moves();
    queue_node_requests();
    std::vector<std::byte> inbox = take_inbox();
    for (size_t off = 0; off + 12 <= inbox.size();) {
        uint64_t serial;
        uint32_t len;
        std::memcpy(&serial, inbox.data() + off, 8);
        std::memcpy(&len, inbox.data() + off + 8, 4);
        const std::byte* frame = inbox.data() + off + 12;
        off += 12 + len;
        if (!len) continue;
        Reader r(frame + 1, len - 1);
        if (!serial) {
            route(read_request(r, kNodeDevice));
            continue;
        }
        if (Peer* p = peer_by_serial(serial)) handle(*p, Msg(uint8_t(frame[0])), r);
    }
    for (auto& pp : peers_)
        if (!pp->link->up() && !pp->closed) cleanup(*pp);
    w_.set_author(as(kNodeDevice));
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
    case Msg::Remove:
    case Msg::Live: return on_state_op(p, kind, r);
    case Msg::Request: return on_request(p, r);
    case Msg::Result: return on_result(p, r);
    case Msg::Release: return on_release(p, r);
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
    case Msg::Blob: return on_blob(r);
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
    w_.set(viewer, Paired{key, conn, device});
    w_.collect(as(device));
    w_.set_author(as(kNodeDevice));
    complete_move(viewer, device);
    return viewer;
}

void Server::on_hello(Peer& p, Reader& r) {
    uint16_t proto = r.u16();
    uint64_t key = r.u64(), last_run = r.u64();
    r.u64();
    uint32_t caps = r.u32();
    if (r.failed() || proto != kProtocol || !key) {
        p.link->close();
        p.closed = true;
        return;
    }
    // A reconnect replaces any older session of the same device, whose socket may still look open.
    for (auto& other : peers_)
        if (other.get() != &p && other->key == key && !other->closed) {
            other->link->close();
            other->closed = true;
        }
    Id viewer = find_paired(key);
    bool fresh_pairing = !viewer;
    if (fresh_pairing) viewer = pair(key);
    Paired pr = *w_.get<Paired>(viewer);
    p.key = key;
    p.device = pr.device;
    p.viewer = viewer;
    p.conn = pr.connection;
    p.applied_seq = pr.last_seq;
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
    welcome(p, viewer, fresh_pairing, last_run);
    dispatch_for(p.device);
    deliver_answers(p.device);
}

// Welcome, the registry, then everything the device should hold; a device back from its own restart keeps its elements.
void Server::welcome(Peer& p, Id viewer, bool fresh_pairing, uint64_t last_run) {
    uint64_t label = w_.step_number();
    p.out.begin(Msg::Welcome);
    p.out.w.u16(p.device);
    p.out.w.u64(run_);
    p.out.w.u64(board_);
    p.out.w.u64(label);
    p.out.w.id(viewer);
    p.out.w.u8(last_run == run_ ? 1 : 0);
    p.out.w.u64(p.device < s_.devices.n ? s_.devices[p.device].next_counter : 1);
    p.out.w.u64(p.applied_seq);
    p.out.end();
    p.types_sent = 0;
    send_types(p);
    send_snapshot(p, label, fresh_pairing || last_run == 0);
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
    uint64_t seq = r.u64();
    r.u64();
    p.skipping = seq && seq <= p.applied_seq;
    p.batch_seq = p.skipping ? 0 : seq;
}

// A whole batch is applied: remember its number with the pairing, then finish releases that waited for it.
void Server::on_write_end(Peer& p) {
    bool applied = !p.skipping && p.batch_seq;
    p.skipping = false;
    if (applied) {
        p.applied_seq = p.batch_seq;
        if (const Paired* cur = w_.get<Paired>(p.viewer)) {
            Paired pr = *cur;
            pr.last_seq = p.applied_seq;
            w_.set(p.viewer, pr);
        }
    }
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
}

// An owner's write is applied; a write made under an old authority number becomes a request, or is dropped if the board says so.
void Server::on_state_op(Peer& p, Msg kind, Reader& r) {
    Incoming q;
    q.requester = p.device;
    q.target = r.id();
    uint32_t number = 0;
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
        auto [bytes, size] = r.bytes();
        q.data = bytes;
        q.size = size;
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
    if (seq > std::max(p.applied_seq, p.batch_seq)) return p.releases.push_back({id, number, seq});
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
    Hash128 h{r.u64(), r.u64()};
    const auto* data = w_.payloads().fetch(h, w_.step_number());
    if (!data || data->empty()) return;
    p.out.begin(Msg::Blob);
    p.out.w.u64(h.lo);
    p.out.w.u64(h.hi);
    p.out.w.bytes(data->data(), data->size());
    p.out.end();
}

void Server::on_blob(Reader& r) {
    Hash128 h{r.u64(), r.u64()};
    auto [data, size] = r.bytes();
    if (!r.failed() && content_hash(data, size) == h) w_.payloads().put(data, size, w_.step_number());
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
    if (!cur || cur->stage != RequestStage::Waiting || cur->op != ReqOp::Set || !cur->req) return false;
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
        owner->out.begin(Msg::MoveAsk);
        owner->out.w.id(pr.target);
        owner->out.w.u16(pr.device);
        owner->out.w.u32(authority_of(w_, pr.target).number);
        owner->out.end();
        return;
    }
    if (pr.stage != RequestStage::Waiting) return;
    if (auto mv = moving_.find(pr.target.v); mv != moving_.end() && mv->second != e) return;
    if (!s_.alive(pr.target)) return answer(e, Status::Gone, w_.step_number() + 1);
    retarget(e, pr);
    if (pr.owner == kNodeDevice) return answer(e, decide_on_node(incoming_of(pr)), w_.step_number() + 1);
    Peer* owner = peer_of(pr.owner);
    if (!owner) return;
    const auto* value = pr.value ? w_.payloads().fetch(pr.value, w_.step_number()) : nullptr;
    owner->out.begin(Msg::Request);
    owner->out.w.u64(e.v);
    owner->out.w.u16(pr.requester);
    owner->out.w.u8(uint8_t(pr.op));
    owner->out.w.id(pr.target);
    owner->out.w.u32(pr.type);
    owner->out.w.id(pr.parent);
    owner->out.w.u32(pr.number);
    owner->out.w.u16(pr.device);
    owner->out.w.bytes(value ? value->data() : nullptr, value ? value->size() : 0);
    owner->out.end();
    waiting_[pr.owner].erase(pr.order);
    pr.stage = RequestStage::Sent;
    put_pending(e, pr);
}

// A held request follows its element to whoever owns it now.
void Server::retarget(Id e, PendingRequest& pr) {
    uint16_t now = owner_of(pr.target);
    if (now == pr.owner) return;
    waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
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

void Server::answer(Id e, Status st, uint64_t step) {
    const PendingRequest* cur = pending(e);
    if (!cur) return;
    PendingRequest pr = *cur;
    waiting_[pr.owner].erase(pr.order);
    if (auto it = last_waiting_.find(pr.owner); it != last_waiting_.end() && it->second == e) last_waiting_.erase(it);
    if (auto it = moving_.find(pr.target.v); it != moving_.end() && it->second == e) moving_.erase(it);
    asked_.erase(e.v);
    Peer* requester = pr.requester == kNodeDevice ? nullptr : peer_of(pr.requester);
    if (pr.req && pr.requester == kNodeDevice) w_.settle(pr.first, pr.req, st, step);
    if (pr.req && requester) send_result(*requester, pr.first, pr.req, st, step, pr.target, pr.type, pr.op);
    if (!pr.req || pr.requester == kNodeDevice || requester) return drop_pending(e);
    pr.stage = RequestStage::Answered;
    pr.status = st;
    pr.step = step;
    put_pending(e, pr);
    answered_[pr.requester].push_back(e);
}

// An answer for a request the node decided at once; kept for a requester that is away.
void Server::answer_now(const Incoming& q, Status st) {
    if (!q.req) return;
    uint64_t step = w_.step_number() + 1;
    if (q.requester == kNodeDevice) return w_.settle(q.req, q.req, st, step);
    if (Peer* p = peer_of(q.requester)) return send_result(*p, q.req, q.req, st, step, q.target, q.type, q.op);
    Id e = hold(q, kNodeDevice, RequestStage::Answered);
    PendingRequest pr = *pending(e);
    pr.status = st;
    pr.step = step;
    put_pending(e, pr);
    answered_[q.requester].push_back(e);
}

void Server::send_result(Peer& p, uint64_t first, uint64_t last, Status st, uint64_t step, Id target, TypeId type, ReqOp op) {
    p.out.begin(Msg::Result);
    p.out.w.u64(first);
    p.out.w.u64(last);
    p.out.w.u8(uint8_t(st));
    p.out.w.u64(step);
    p.out.w.id(target);
    p.out.w.u32(type);
    p.out.w.u8(uint8_t(op));
    p.out.end();
}

void Server::deliver_answers(uint16_t requester) {
    std::vector<Id> ids;
    ids.swap(answered_[requester]);
    Peer* p = peer_of(requester);
    for (Id e : ids) {
        const PendingRequest* pr = pending(e);
        if (!pr) continue;
        if (p) send_result(*p, pr->first, pr->req, pr->status, pr->step, pr->target, pr->type, pr->op);
        drop_pending(e);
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
    track_structure(ops);
    track_changes(changes);
    ++steps_;
    bool tick = steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    bool summary = tick && ++ticks_ % std::max<uint32_t>(1, timing_.summary_every) == 0;
    if (summary) w_.payloads().sweep(w_.step_number(), payload_grace);
    for (auto& pp : peers_) {
        Peer& p = *pp;
        if (!p.live || p.closed || p.dead) continue;
        send_types(p);
        stream_step(p, label, changes, ops, tick, summary);
        if (!p.link->send(p.out.w.buf().data(), p.out.w.size())) p.dead = true;
        p.out.w.clear();
    }
    auth_prev_.clear();
}

void Server::track_structure(std::span<const LoggedOp> ops) {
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
            }
        if ((op.op == Op::Remove && op.type == t_over_) || op.op == Op::Destroy) {
            auto it = override_key_.find(op.id.v);
            if (it != override_key_.end()) {
                overrides_.erase(it->second);
                reverts_.push_back({Id(it->second.first), Id(it->second.second)});
                mark_dirty(Id(it->second.first));
                override_key_.erase(it);
            }
        }
        if (op.op == Op::Add && op.type == t_logic_) logic_moves_.push_back(op.id);
        if (op.op == Op::Remove && op.type == t_auth_) moved_.erase(op.id.v);
        if (op.op == Op::Destroy) {
            moved_.erase(op.id.v);
            for (auto& pp : peers_) pp->live_due.erase(op.id.v);
        }
        mark_dirty(op.id);
    }
}

void Server::track_changes(std::span<const Change> changes) {
    for (const Change& c : changes) {
        if (c.type == t_auth_)
            if (const Authority* a = w_.get<Authority>(c.id)) moved_[c.id.v] = *a;
        if (c.type == t_logic_) logic_moves_.push_back(c.id);
        if (!synced(s_, c.type) && c.type != t_over_ && c.type != t_aud_) continue;
        mark_dirty(c.id);
        auto ov = override_key_.find(c.id.v);
        if (ov != override_key_.end()) mark_dirty(Id(ov->second.first));
    }
}

// Owners get no writes for their elements, only requests and authority changes, which reach old and new owner.
void Server::stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool tick, bool summary) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    for (const LoggedOp& lo : ops) stream_op(p, lo);
    for (auto [target, viewer] : reverts_)
        if (viewer == p.viewer && p.held.has(target) && s_.alive(target)) send_element(p, target);
    for (const Change& c : changes) queue_change(p, c);
    flush_sets(p, p.live_pending, label, !summary);
    if (tick) flush_sets(p, p.deferred, label, false);
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.w.u64(p.applied_seq);
    p.out.end();
    if (summary) send_summary(p);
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

// Authority changes go to everyone holding the element and to its old and new owner; values queue as live or batched.
void Server::queue_change(Peer& p, const Change& c) {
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
        if (c.type == t_place_) p.deferred.push_back({c.id, c.type});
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
    float precision;
    bool live = live_for(p, target, c.type, precision);
    if (structural_.covers(s_, target)) return send_set(p, target, c.type, live ? precision : 0);
    (live ? p.live_pending : p.deferred).push_back({target, c.type});
}

// Live for this viewer if the element is presence, or its LiveSync covers the component and the viewer.
bool Server::live_for(const Peer& p, Id id, TypeId t, float& precision) {
    precision = 0;
    if (s_.has(id, t_tr_)) return true;
    const LiveSync* ls = w_.get<LiveSync>(id);
    if (!ls || !live_type(s_, lists_.get(w_, ls->types), t) || !allows(ls->viewers_mode, ls->viewers, p.viewer)) return false;
    precision = ls->precision;
    return true;
}

void Server::flush_sets(Peer& p, std::vector<std::pair<Id, TypeId>>& list, uint64_t label, bool rate_limited) {
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.second < b.second; });
    list.erase(std::unique(list.begin(), list.end()), list.end());
    std::vector<std::pair<Id, TypeId>> later;
    for (auto [id, t] : list) {
        if ((!p.held.has(id) && !p.anchors.has(id)) || !s_.alive(id) || owner_of(id) == p.device) continue;
        float precision = 0;
        bool live = live_for(p, id, t, precision);
        if (rate_limited && live) {
            uint64_t& due = p.live_due[id.v];
            if (due > label) {
                later.push_back({id, t});
                continue;
            }
            const LiveSync* ls = w_.get<LiveSync>(id);
            float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : 1e9f;
            due = label + uint64_t(timing_.steps_per_second / hz);
        }
        send_set(p, id, t, live ? precision : 0);
    }
    list.swap(later);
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

// Everything the peer should hold after step `label`, ancestors first, hashing it in the same pass; hidden elements come as hides.
void Server::send_snapshot(Peer& p, uint64_t label, bool include_own) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    std::fill(p.sums.begin(), p.sums.end(), 0);
    std::fill(p.dirty.begin(), p.dirty.end(), 0);
    IdSet needed;
    std::vector<Id> stack;
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) {
            Id id = s_.tables[ti].ids[r];
            if (!s_.parent(id)) stack.push_back(id);
            if (owner_of(id) != p.device) continue;
            for (Id a = s_.parent(id); a && !needed.has(a); a = s_.parent(a)) needed.set(a, true);
        }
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
    p.out.w.u64(p.applied_seq);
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

// A changed payload reference brings its payload along, so the peer never draws a hash it cannot resolve.
void Server::push_payloads(Peer& p, Id id, TypeId t) {
    for_each_hash(s_, id, t, [&](Hash128 h) {
        if (p.pushed.count(h)) return;
        const auto* data = w_.payloads().get(h);
        if (!data || data->empty()) return;
        p.pushed.insert(h);
        p.out.begin(Msg::Blob);
        p.out.w.u64(h.lo);
        p.out.w.u64(h.hi);
        p.out.w.bytes(data->data(), data->size());
        p.out.end();
    });
}

void Server::send_set(Peer& p, Id id, TypeId t, float precision) {
    Id ov = override_for(id, p.viewer);
    const void* ovv = ov ? s_.get(ov, t) : nullptr;
    const void* v = ovv ? ovv : s_.get(id, t);
    if (!v) return;
    push_payloads(p, ovv ? ov : id, t);
    uint32_t size = s_.meta[t].size;
    if (precision > 0 && size) {
        scratch_.clear();
        scratch_.raw(v, size);
        round_floats(s_.type(t), scratch_.buf().data(), precision);
        v = scratch_.buf().data();
    }
    p.out.begin(Msg::Set);
    p.out.w.id(id);
    p.out.w.u32(t);
    p.out.w.u32(authority_of(w_, id).number);
    p.out.w.bytes(v, size);
    p.out.end();
}

} // namespace dv::sync
