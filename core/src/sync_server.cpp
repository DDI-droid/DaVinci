#include "davinci/sync_server.hpp"

#include <algorithm>
#include <chrono>
#include <random>

namespace dv::sync {

struct Server::Peer {
    std::unique_ptr<Link> link;
    std::vector<std::byte> in;
    FrameWriter out;
    bool live = false, closed = false;
    uint64_t key = 0;
    uint16_t device = 0, slot = 0;
    Id viewer, conn;
    IdSet held;
    std::vector<std::pair<Id, TypeId>> deferred, live_pending;
    std::unordered_map<uint64_t, uint64_t> live_due;
    std::vector<uint64_t> sums = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> dirty = std::vector<uint8_t>(kBuckets, 0);
    uint64_t write_seq = 0;
};

namespace {

Author as(uint16_t device) { return Author{device, 0}; }

} // namespace

Server::Server(World& w, uint64_t board_id, Timing timing) : w_(w), s_(w.store()), board_(board_id), timing_(timing) {
    register_framework(w_);
    w_.component<Paired>(Storage::Sparse, kTypeNoSync);
    t_auth_ = w_.type<Authority>();
    t_over_ = w_.type<OverrideOf>();
    t_aud_ = w_.type<Audience>();
    t_live_ = w_.type<LiveSync>();
    t_tr_ = w_.type<Transient>();
    std::random_device rd;
    run_ = (uint64_t(rd()) << 32) ^ rd() ^ uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    if (!run_) run_ = 1;
    w_.query<const Authority>().each([&](Id id, const Authority& a) { moved_[id.v] = a; });
    w_.query<const OverrideOf>().each([&](Id id, const OverrideOf& o) { overrides_[{o.target.v, o.slot}] = id; });
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) index_.add(s_.tables[ti].ids[r]);
    w_.on_step_begin([this](World&) { step_begin(); });
    payloads.track(w_);
    w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

Server::~Server() = default;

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
    p->link = std::move(link);
    peers_.push_back(std::move(p));
}

Server::Peer* Server::peer_of(uint16_t device) {
    for (auto& p : peers_)
        if (p->live && !p->closed && p->device == device) return p.get();
    return nullptr;
}

uint16_t Server::owner_of(Id id) const {
    auto it = moved_.find(id.v);
    return it == moved_.end() ? id.device() : it->second.device;
}

Id Server::override_for(Id id, uint16_t slot) const {
    auto it = overrides_.find({id.v, slot});
    return it == overrides_.end() ? Id{} : it->second;
}

// Override elements are never sent; an element is hidden if it or any ancestor's audience excludes the viewer.
bool Server::visible(const Peer& p, Id id) const {
    for (Id a = id; a; a = s_.parent(a)) {
        if (s_.has(a, t_over_)) return false;
        if (auto* au = static_cast<const Audience*>(s_.get(a, t_aud_)))
            if (!audience_allows(*au, p.slot)) return false;
    }
    return true;
}

void Server::mark_dirty(Id id) {
    uint32_t b = bucket_of(id);
    for (auto& p : peers_) p->dirty[b] = 1;
    for (auto& [d, o] : owned_) o.dirty[b] = 1;
}

uint64_t Server::bucket_sum(uint32_t b, const Peer& p) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) == p.device || !visible(p, id)) return;
        sum += hash_element(w_, id, override_for(id, p.slot), scratch_);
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
    for (size_t i = 0; i < peers_.size(); ++i) {
        Peer& p = *peers_[i];
        if (p.closed) continue;
        p.link->recv(p.in);
        each_frame(p.in, [&](Msg kind, Reader& r) { handle(p, kind, r); });
        if (!p.link->up()) disconnect(p);
    }
    w_.set_author(as(kNodeDevice));
}

void Server::handle(Peer& p, Msg kind, Reader& r) {
    if (!p.live && kind != Msg::Hello) return;
    switch (kind) {
    case Msg::Hello: hello(p, r); break;
    case Msg::WriteBegin:
        p.write_seq = r.u64();
        r.u64();
        w_.set_author(as(p.device));
        break;
    case Msg::WriteEnd:
        w_.collect(as(p.device));
        w_.set_author(as(kNodeDevice));
        break;
    case Msg::Create:
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove:
    case Msg::Live:
        w_.set_author(as(p.device));
        apply_op(p, kind, r);
        w_.collect(as(p.device));
        w_.set_author(as(kNodeDevice));
        break;
    case Msg::Request: {
        uint64_t req = r.u64();
        r.u16();
        request_in(p.device, req, r);
        break;
    }
    case Msg::Result: result_in(p, r); break;
    case Msg::Release: {
        Id id = r.id();
        uint32_t number = r.u32();
        auto it = moving_.find(id.v);
        Authority cur = authority_of(w_, id);
        if (it != moving_.end() && cur.device == p.device && cur.number == number) {
            uint16_t to = it->second;
            moving_.erase(it);
            complete_move(id, to);
        }
        break;
    }
    case Msg::Summary: {
        OwnedSums& o = owned(p.device);
        for (uint32_t b = 0; b < kBuckets; ++b)
            if (o.dirty[b]) {
                o.sums[b] = owned_sum(b, p.device);
                o.dirty[b] = 0;
            }
        for (uint32_t g = 0; g < kGroups; ++g) {
            uint64_t theirs = r.u64(), mine = 0;
            for (uint32_t k = 0; k < 256; ++k) mine += o.sums[g * 256 + k];
            if (theirs != mine) {
                p.out.begin(Msg::WantGroup);
                p.out.w.u32(g);
                p.out.end();
            }
        }
        break;
    }
    case Msg::GroupHashes: {
        uint32_t g = r.u32();
        OwnedSums& o = owned(p.device);
        std::vector<uint32_t> want;
        for (uint32_t k = 0; k < 256; ++k) {
            uint32_t b = g * 256 + k;
            if (o.dirty[b]) {
                o.sums[b] = owned_sum(b, p.device);
                o.dirty[b] = 0;
            }
            if (r.u64() != o.sums[b]) want.push_back(b);
        }
        if (!want.empty()) {
            p.out.begin(Msg::WantBuckets);
            p.out.w.u32(uint32_t(want.size()));
            for (uint32_t b : want) p.out.w.u32(b);
            p.out.end();
        }
        break;
    }
    case Msg::BucketData: {
        uint32_t b = r.u32(), n = r.u32();
        std::vector<Id> got;
        w_.set_author(as(p.device));
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            Reader peek = r;
            if (owner_of(peek.id()) != p.device) {
                skip_element(r);
                continue;
            }
            got.push_back(apply_element(w_, r));
            index_.add(got.back());
        }
        std::vector<Id> stale;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) == p.device && std::find(got.begin(), got.end(), id) == got.end()) stale.push_back(id);
        });
        for (Id id : stale) s_.destroy(id);
        w_.collect(as(p.device));
        w_.set_author(as(kNodeDevice));
        break;
    }
    case Msg::WantGroup: {
        uint32_t g = r.u32();
        refresh_sums(p);
        p.out.begin(Msg::GroupHashes);
        p.out.w.u32(g);
        for (uint32_t k = 0; k < 256; ++k) p.out.w.u64(p.sums[g * 256 + k]);
        p.out.end();
        break;
    }
    case Msg::WantBuckets: {
        uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            uint32_t b = r.u32() % kBuckets;
            std::vector<Id> ids;
            index_.each(b, w_, [&](Id id) {
                if (owner_of(id) != p.device && visible(p, id)) ids.push_back(id);
            });
            p.out.begin(Msg::BucketData);
            p.out.w.u32(b);
            p.out.w.u32(uint32_t(ids.size()));
            for (Id id : ids) {
                encode_element(w_, id, override_for(id, p.slot), p.out.w);
                p.held.set(id, true);
            }
            p.out.end();
        }
        break;
    }
    case Msg::Resend: {
        Id id = r.id();
        if (s_.alive(id) && visible(p, id)) send_element(p, id);
        break;
    }
    case Msg::BlobWant: {
        Hash128 h{r.u64(), r.u64()};
        if (const auto* data = payloads.fetch(h, w_.step_number()); data && !data->empty()) {
            p.out.begin(Msg::Blob);
            p.out.w.u64(h.lo);
            p.out.w.u64(h.hi);
            p.out.w.bytes(data->data(), data->size());
            p.out.end();
        }
        break;
    }
    case Msg::Blob: {
        Hash128 h{r.u64(), r.u64()};
        auto [data, size] = r.bytes();
        if (!r.failed() && content_hash(data, size) == h) payloads.put(data, size, w_.step_number());
        break;
    }
    default: break;
    }
}

void Server::hello(Peer& p, Reader& r) {
    uint16_t proto = r.u16();
    uint64_t key = r.u64(), last_run = r.u64();
    r.u64();
    r.u32();
    if (r.failed() || proto != kProtocol || !key) {
        p.link->close();
        p.closed = true;
        return;
    }
    Id viewer;
    uint16_t device = 0, top = 0;
    std::vector<uint8_t> used(kMaxViewers, 0);
    w_.query<const Paired>().each([&](Id id, const Paired& pr) {
        top = std::max(top, pr.device);
        if (pr.key == key) {
            viewer = id;
            device = pr.device;
        }
    });
    w_.query<const Viewer>().each([&](Id, const Viewer& v) { used[v.slot % kMaxViewers] = 1; });
    if (!viewer) {
        device = uint16_t(top + 1);
        uint16_t slot = 0;
        while (slot < kMaxViewers - 1 && used[slot]) ++slot;
        w_.set_author(as(device));
        viewer = s_.create();
        Id conn = s_.create(viewer);
        w_.set(viewer, Authority{device, 0, 0});
        w_.set(viewer, Viewer{device, slot});
        w_.set(viewer, Paired{key, conn, device});
        w_.collect(as(device));
        w_.set_author(as(kNodeDevice));
        moved_[viewer.v] = Authority{device, 0, 0};
        w_.set(conn, Connection{device, 1, 0, 0, w_.step_number()});
    }
    p.key = key;
    p.device = device;
    p.viewer = viewer;
    p.conn = w_.get<Paired>(viewer)->connection;
    p.slot = w_.get<Viewer>(viewer)->slot;
    p.live = true;
    w_.set(p.conn, Connection{device, 1, 0, 0, w_.step_number()});
    w_.collect(as(kNodeDevice));
    if (on_join) on_join(w_, viewer);
    w_.flush();
    w_.collect(as(kNodeDevice));

    bool resume = last_run == run_;
    uint64_t label = w_.step_number();
    p.out.begin(Msg::Welcome);
    p.out.w.u16(device);
    p.out.w.u64(run_);
    p.out.w.u64(board_);
    p.out.w.u64(label);
    p.out.w.id(viewer);
    p.out.w.u8(resume ? 1 : 0);
    p.out.end();
    for (TypeId t = 0; t < s_.type_count(); ++t) {
        p.out.begin(Msg::TypeDef);
        write_typedef(s_, t, p.out.w);
        p.out.end();
    }
    send_snapshot(p, label);
    auto q = queued_.find(device);
    if (q != queued_.end()) {
        for (auto& frame : q->second) p.out.w.raw(frame.data(), frame.size());
        queued_.erase(q);
    }
}

// Everything the peer should hold, ancestors before children, as the state after step `label`.
void Server::send_snapshot(Peer& p, uint64_t label) {
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    std::vector<Id> roots;
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) {
            Id id = s_.tables[ti].ids[r];
            if (!s_.parent(id)) roots.push_back(id);
        }
    for (Id root : roots) send_subtree(p, root);
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.end();
    p.out.begin(Msg::Joined);
    p.out.w.u64(label);
    p.out.end();
    std::fill(p.dirty.begin(), p.dirty.end(), 1);
}

void Server::send_element(Peer& p, Id id) {
    p.out.begin(Msg::Create);
    encode_element(w_, id, override_for(id, p.slot), p.out.w);
    p.out.end();
    p.held.set(id, true);
}

void Server::send_subtree(Peer& p, Id id) {
    std::vector<Id> stack{id};
    while (!stack.empty()) {
        Id e = stack.back();
        stack.pop_back();
        if (!visible(p, e)) continue;
        send_element(p, e);
        auto kids = s_.kids(e);
        for (size_t i = kids.size(); i-- > 0;) stack.push_back(kids[i]);
    }
}

void Server::hide_subtree(Peer& p, Id id) {
    std::vector<Id> order{id};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : s_.kids(order[i])) order.push_back(c);
    for (size_t i = order.size(); i-- > 0;) {
        if (!p.held.has(order[i])) continue;
        p.out.begin(Msg::Destroy);
        p.out.w.id(order[i]);
        p.out.end();
        p.held.set(order[i], false);
    }
}

void Server::send_set(Peer& p, Id id, TypeId t) {
    Id ov = override_for(id, p.slot);
    const void* v = ov ? s_.get(ov, t) : nullptr;
    if (!v) v = s_.get(id, t);
    if (!v) return;
    p.out.begin(Msg::Set);
    p.out.w.id(id);
    p.out.w.u32(t);
    p.out.w.u32(authority_of(w_, id).number);
    p.out.w.bytes(v, s_.meta[t].size);
    p.out.end();
}

void Server::apply_op(Peer& p, Msg kind, Reader& r) {
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id();
        if (id.device() != p.device || (s_.alive(id) && owner_of(id) != p.device)) return;
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
        return;
    }
    Id id = r.id();
    if (!s_.alive(id)) return;
    if (kind == Msg::Destroy) {
        uint32_t number = r.u32();
        Authority a = authority_of(w_, id);
        if (a.device == p.device && a.number == number) s_.destroy(id);
        return;
    }
    if (kind == Msg::Parent) {
        uint32_t number = r.u32();
        Id parent = r.id();
        Authority a = authority_of(w_, id);
        if (a.device != p.device || a.number != number) return;
        if (!s_.set_parent(id, s_.alive(parent) ? parent : Id{})) {
            p.out.begin(Msg::Parent);
            p.out.w.id(id);
            p.out.w.id(s_.parent(id));
            p.out.end();
        }
        return;
    }
    TypeId t = r.u32();
    uint32_t number = r.u32();
    Authority a = authority_of(w_, id);
    if (a.device != p.device || a.number != number || t >= s_.meta.n || !synced(s_, t) || t == w_.type<Authority>()) return;
    if (kind == Msg::Remove) {
        s_.remove(id, t);
        return;
    }
    auto [data, size] = r.bytes();
    if (r.failed() || size != s_.meta[t].size) return;
    s_.add(id, t, size ? data : nullptr);
}

void Server::reply(uint16_t requester, uint64_t req, Status st) {
    if (requester == kNodeDevice) return;
    Peer* q = peer_of(requester);
    if (!q) return;
    q->out.begin(Msg::Result);
    q->out.w.u64(req);
    q->out.w.u8(uint8_t(st));
    q->out.w.u64(w_.step_number() + 1);
    q->out.end();
}

void Server::request_in(uint16_t requester, uint64_t req, Reader& r) {
    ReqOp op = ReqOp(r.u8());
    Id target = r.id();
    TypeId type = r.u32();
    Id parent = r.id();
    auto [data, size] = r.bytes();
    if (r.failed()) return;
    if (!s_.alive(target)) return reply(requester, req, Status::Gone);
    uint16_t owner = owner_of(target);
    if (owner != kNodeDevice) return request_to_owner(owner, requester, req, op, target, type, parent, data, size);
    RequestView v{requester, op, target, type, parent, data, size};
    bool ok = !request_policy || request_policy(w_, v);
    if (ok) {
        w_.set_author(as(requester));
        switch (op) {
        case ReqOp::Set:
            if (type < s_.meta.n && size == s_.meta[type].size && synced(s_, type)) s_.add(target, type, size ? data : nullptr);
            else ok = false;
            break;
        case ReqOp::Remove: s_.remove(target, type); break;
        case ReqOp::Destroy: s_.destroy(target); break;
        case ReqOp::Parent: ok = s_.set_parent(target, s_.alive(parent) ? parent : Id{}); break;
        case ReqOp::TakeAuthority: break;
        }
        w_.collect(as(requester));
        w_.set_author(as(kNodeDevice));
        if (ok && op == ReqOp::TakeAuthority) move(target, requester);
    }
    reply(requester, req, ok ? Status::Applied : Status::Refused);
    if (!ok)
        if (Peer* q = peer_of(requester))
            if (s_.alive(target) && visible(*q, target)) send_element(*q, target);
}

void Server::request_to_owner(uint16_t owner, uint16_t requester, uint64_t req, ReqOp op, Id target, TypeId type, Id parent,
                              const std::byte* data, size_t size) {
    uint64_t fid = next_forward_++;
    forwards_[fid] = Forward{requester, req, target};
    FrameWriter f;
    f.begin(Msg::Request);
    f.w.u64(fid);
    f.w.u16(requester);
    f.w.u8(uint8_t(op));
    f.w.id(target);
    f.w.u32(type);
    f.w.id(parent);
    f.w.bytes(data, size);
    f.end();
    if (Peer* q = peer_of(owner)) q->out.w.raw(f.w.buf().data(), f.w.size());
    else queued_[owner].push_back(f.w.buf());
}

void Server::result_in(Peer& p, Reader& r) {
    uint64_t fid = r.u64();
    Status st = Status(r.u8());
    r.u64();
    auto it = forwards_.find(fid);
    if (it == forwards_.end()) return;
    Forward f = it->second;
    forwards_.erase(it);
    if (f.requester == kNodeDevice) {
        if (st != Status::Applied && s_.alive(f.target)) {
            p.out.begin(Msg::Resend);
            p.out.w.id(f.target);
            p.out.end();
        }
        return;
    }
    reply(f.requester, f.req, st);
    if (st == Status::Refused)
        if (Peer* q = peer_of(f.requester))
            if (s_.alive(f.target) && visible(*q, f.target)) send_element(*q, f.target);
}

void Server::move(Id id, uint16_t device) {
    if (!s_.alive(id)) return;
    Authority a = authority_of(w_, id);
    if (a.device == device) return;
    if (a.device == kNodeDevice) return complete_move(id, device);
    Peer* owner = peer_of(a.device);
    if (!owner) return;
    moving_[id.v] = device;
    owner->out.begin(Msg::MoveAsk);
    owner->out.w.id(id);
    owner->out.w.u16(device);
    owner->out.w.u32(a.number);
    owner->out.end();
}

void Server::take(Id id, uint16_t device) {
    if (!s_.alive(id)) return;
    moving_.erase(id.v);
    complete_move(id, device);
}

void Server::complete_move(Id id, uint16_t to) {
    Authority a = authority_of(w_, id);
    a.device = to;
    a.number += 1;
    w_.set(id, a);
    moved_[id.v] = a;
}

void Server::disconnect(Peer& p) {
    if (p.closed) return;
    p.closed = true;
    if (!p.live) return;
    if (s_.alive(p.conn)) {
        Connection c = *w_.get<Connection>(p.conn);
        c.connected = 0;
        c.last_seen_step = w_.step_number();
        w_.set(p.conn, c);
    }
    std::vector<Id> transient;
    w_.query<const Transient>().each([&](Id id, const Transient&) {
        if (owner_of(id) == p.device) transient.push_back(id);
    });
    w_.set_author(as(p.device));
    for (Id id : transient) s_.destroy(id);
    w_.collect(as(p.device));
    w_.set_author(as(kNodeDevice));
}

void Server::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    uint64_t label = w_.step_number() + 1;
    TypeId t_auth = t_auth_, t_over = t_over_;
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Create) index_.add(op.id);
        if (op.op == Op::Add && op.type == t_over)
            if (const OverrideOf* o = w_.get<OverrideOf>(op.id)) overrides_[{o->target.v, o->slot}] = op.id;
        if ((op.op == Op::Remove && op.type == t_over) || op.op == Op::Destroy)
            for (auto it = overrides_.begin(); it != overrides_.end();)
                it = it->second == op.id ? overrides_.erase(it) : std::next(it);
        if (op.op == Op::Remove && op.type == t_auth) moved_.erase(op.id.v);
        mark_dirty(op.id);
    }
    for (const Change& c : changes) {
        if (c.type == t_auth)
            if (const Authority* a = w_.get<Authority>(c.id)) moved_[c.id.v] = *a;
        mark_dirty(c.id);
        if (const OverrideOf* o = w_.get<OverrideOf>(c.id)) mark_dirty(o->target);
    }

    // The node's own writes to elements another device owns become requests to that owner.
    for (const LoggedOp& lo : ops) {
        if (lo.author.device != kNodeDevice || lo.op.op == Op::Create) continue;
        Id id = lo.op.id;
        uint16_t owner = owner_of(id);
        if (owner == kNodeDevice) continue;
        if (lo.op.op == Op::Destroy) request_to_owner(owner, kNodeDevice, 0, ReqOp::Destroy, id, kNoType, Id{}, nullptr, 0);
        else if (lo.op.op == Op::Parent) request_to_owner(owner, kNodeDevice, 0, ReqOp::Parent, id, kNoType, lo.op.other, nullptr, 0);
        else if (lo.op.op == Op::Remove && synced(s_, lo.op.type))
            request_to_owner(owner, kNodeDevice, 0, ReqOp::Remove, id, lo.op.type, Id{}, nullptr, 0);
    }
    for (const Change& c : changes) {
        if (c.author.device != kNodeDevice || c.type == t_auth || !synced(s_, c.type)) continue;
        uint16_t owner = owner_of(c.id);
        if (owner == kNodeDevice) continue;
        if (const void* v = s_.get(c.id, c.type)) request_to_owner(owner, kNodeDevice, 0, ReqOp::Set, c.id, c.type, Id{}, static_cast<const std::byte*>(v), s_.meta[c.type].size);
    }

    ++steps_;
    bool tick = steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    bool summary = false;
    if (tick) summary = ++ticks_ % std::max<uint32_t>(1, timing_.summary_every) == 0;
    if (summary) payloads.sweep(w_.step_number(), payload_grace);
    for (auto& pp : peers_) {
        Peer& p = *pp;
        if (!p.live || p.closed) continue;
        stream_step(p, label, changes, ops, tick, summary);
        if (!p.out.w.size()) continue;
        if (!p.link->send(p.out.w.buf().data(), p.out.w.size())) disconnect(p);
        p.out.w.clear();
    }
}

// The owner of an element decides its state: the node never streams other writes to it, only requests (sent
// separately) and authority changes.
void Server::stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool tick, bool summary) {
    TypeId t_aud = t_aud_, t_auth = t_auth_, t_live = t_live_, t_tr = t_tr_;
    p.out.begin(Msg::StepBegin);
    p.out.w.u64(label);
    p.out.end();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (lo.author.device == p.device) continue;
        Id id = op.id;
        if (op.op != Op::Destroy && owner_of(id) == p.device) continue;
        switch (op.op) {
        case Op::Create:
            if (!p.held.has(id) && s_.alive(id) && visible(p, id)) send_element(p, id);
            break;
        case Op::Destroy:
            if (p.held.has(id)) {
                p.out.begin(Msg::Destroy);
                p.out.w.id(id);
                p.out.end();
                p.held.set(id, false);
            }
            break;
        case Op::Parent:
            if (!s_.alive(id)) break;
            if (p.held.has(id)) {
                if (!visible(p, id)) hide_subtree(p, id);
                else {
                    p.out.begin(Msg::Parent);
                    p.out.w.id(id);
                    p.out.w.id(s_.parent(id));
                    p.out.end();
                }
            } else if (visible(p, id)) {
                send_subtree(p, id);
            }
            break;
        case Op::Add:
        case Op::Remove:
            if (!s_.alive(id)) break;
            if (op.type == t_aud) {
                bool vis = visible(p, id);
                if (p.held.has(id) && !vis) hide_subtree(p, id);
                else if (!p.held.has(id) && vis) send_subtree(p, id);
                break;
            }
            if (!p.held.has(id) || !synced(s_, op.type)) break;
            if (op.op == Op::Add) send_set(p, id, op.type);
            else {
                p.out.begin(Msg::Remove);
                p.out.w.id(id);
                p.out.w.u32(op.type);
                p.out.w.u32(authority_of(w_, id).number);
                p.out.end();
            }
            break;
        }
    }
    for (const Change& c : changes) {
        if (c.author.device == p.device || !s_.alive(c.id)) continue;
        if (c.type == t_aud) {
            bool vis = visible(p, c.id);
            if (p.held.has(c.id) && !vis) hide_subtree(p, c.id);
            else if (!p.held.has(c.id) && vis) send_subtree(p, c.id);
            continue;
        }
        if (!synced(s_, c.type)) continue;
        Id target = c.id;
        if (const OverrideOf* o = w_.get<OverrideOf>(c.id)) {
            if (o->slot != p.slot) continue;
            target = o->target;
        }
        if (!p.held.has(target) || !s_.get(target, c.type)) continue;
        if (c.type == t_auth) {
            send_set(p, target, c.type);
            continue;
        }
        if (owner_of(target) == p.device) continue;
        if (s_.has(target, t_live) || s_.has(target, t_tr)) p.live_pending.push_back({target, c.type});
        else p.deferred.push_back({target, c.type});
    }
    auto flush = [&](std::vector<std::pair<Id, TypeId>>& list, bool rate_limited) {
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.second < b.second; });
        list.erase(std::unique(list.begin(), list.end()), list.end());
        std::vector<std::pair<Id, TypeId>> later;
        for (auto [id, t] : list) {
            if (!p.held.has(id) || !s_.alive(id)) continue;
            if (rate_limited) {
                uint64_t& due = p.live_due[id.v];
                if (due > label) {
                    later.push_back({id, t});
                    continue;
                }
                const LiveSync* ls = w_.get<LiveSync>(id);
                float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : 1e9f;
                due = label + uint64_t(timing_.steps_per_second / hz);
            }
            send_set(p, id, t);
        }
        list.swap(later);
    };
    flush(p.live_pending, !summary);
    if (tick) flush(p.deferred, false);
    p.out.begin(Msg::StepEnd);
    p.out.w.u64(label);
    p.out.end();
    if (summary) {
        refresh_sums(p);
        p.out.begin(Msg::Summary);
        for (uint32_t g = 0; g < kGroups; ++g) {
            uint64_t sum = 0;
            for (uint32_t k = 0; k < 256; ++k) sum += p.sums[g * 256 + k];
            p.out.w.u64(sum);
        }
        p.out.end();
    }
}

} // namespace dv::sync
