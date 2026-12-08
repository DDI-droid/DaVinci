#include "davinci/sync_client.hpp"

#include <algorithm>

namespace dv::sync {

namespace {

constexpr Author kFromNode{kNodeDevice, 0};

} // namespace

Client::Client(World& w, uint64_t device_key, Timing timing) : w_(w), s_(w.store()), key_(device_key), timing_(timing) {
    w_.follow_registry(true);
    s_.wire_mapped = true;
    if (s_.index != RecordIndex::Hashed) w_.report("sync: an iPad's world should be created with RecordIndex::Hashed");
    hook_begin_ = w_.on_step_begin([this](World&) { step_begin(); });
    if (!w_.payloads().backing)
        w_.payloads().backing = [this](Hash128 h, std::vector<std::byte>&) {
            want(h);
            return false;
        };
    hook_publish_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

Client::~Client() {
    w_.payloads().backing = nullptr;
    w_.remove_hook(hook_begin_);
    w_.remove_hook(hook_publish_);
    if (link_) link_->close();
}

void Client::want(Hash128 h) {
    if (!h || w_.payloads().get(h) || !wanted_.insert(h).second) return;
    write_op_end();
    out_.begin(Msg::BlobWant);
    out_.w.u64(h.lo);
    out_.w.u64(h.hi);
    out_.end();
}

// A payload goes out ahead of the write batch that refers to it, so the node never holds a dangling hash.
void Client::upload(Id id, TypeId t) {
    for_each_hash(s_, id, t, [&](Hash128 h) {
        if (uploaded_.count(h)) return;
        const auto* data = w_.payloads().get(h);
        if (!data || data->empty()) return;
        bool reopen = batch_open_;
        write_op_end();
        out_.begin(Msg::Blob);
        out_.w.u64(h.lo);
        out_.w.u64(h.hi);
        out_.w.bytes(data->data(), data->size());
        out_.end();
        uploaded_[h] = true;
        if (reopen) write_op_begin();
    });
}

void Client::disconnect() {
    if (link_) link_->close();
    closed_ = true;
    joined_ = false;
}

void Client::connect(std::unique_ptr<Link> link) {
    if (link_) link_->close();
    link_ = std::move(link);
    closed_ = false;
    refused_ = false;
    joined_ = false;
    uploaded_.clear();
    wanted_.clear();
    in_.clear();
    pending_.clear();
    in_step_ = false;
    FrameWriter f;
    f.begin(Msg::Hello);
    f.w.u16(kProtocol);
    f.w.u64(key_);
    f.w.u64(run_);
    f.w.u64(applied_);
    f.w.u32(0);
    f.end();
    link_->send(f.w.buf().data(), f.w.size());
}

// The element's Authority component when it has one; the map only answers for elements already deleted.
uint16_t Client::owner_of(Id id) const {
    if (s_.alive(id) && t_auth_ != kNoType)
        if (auto* a = static_cast<const Authority*>(s_.get(id, t_auth_))) return a->device;
    if (s_.alive(id)) return id.device();
    auto it = moved_.find(id.v);
    return it == moved_.end() ? id.device() : it->second.device;
}

uint32_t Client::number_of(Id id) const {
    if (s_.alive(id) && t_auth_ != kNoType)
        if (auto* a = static_cast<const Authority*>(s_.get(id, t_auth_))) return a->number;
    auto it = moved_.find(id.v);
    return it == moved_.end() ? 0 : it->second.number;
}

bool Client::owns(Id id) const { return s_.alive(id) && owner_of(id) == s_.device; }

std::optional<Status> Client::result(uint64_t request) const {
    auto it = results_.find(request);
    if (it == results_.end()) return std::nullopt;
    return it->second;
}

uint64_t Client::take(Id id) {
    uint64_t req = next_req_++;
    send_request(ReqOp::TakeAuthority, id, kNoType, Id{}, nullptr, 0, req);
    flush_out();
    return req;
}

void Client::mark_dirty(Id id) {
    uint32_t b = bucket_of(id);
    held_dirty_[b] = 1;
    owned_dirty_[b] = 1;
}

uint64_t Client::held_sum(uint32_t b) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) != s_.device) sum += hash_element(w_, id, Id{}, scratch_);
    });
    return sum;
}

uint64_t Client::owned_sum(uint32_t b) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) == s_.device) sum += hash_element(w_, id, Id{}, scratch_);
    });
    return sum;
}

void Client::refresh(std::vector<uint64_t>& sums, std::vector<uint8_t>& dirty, bool owned) {
    for (uint32_t b = 0; b < kBuckets; ++b)
        if (dirty[b]) {
            sums[b] = owned ? owned_sum(b) : held_sum(b);
            dirty[b] = 0;
        }
}

// Frames are sent at the end of each local step; while offline they wait in the outbox.
void Client::flush_out() {
    write_op_end();
    if (!out_.w.size()) return;
    if (joined_ && online()) {
        if (!link_->send(out_.w.buf().data(), out_.w.size())) {
            closed_ = true;
            outbox_.insert(outbox_.end(), out_.w.buf().begin(), out_.w.buf().end());
        }
    } else {
        outbox_.insert(outbox_.end(), out_.w.buf().begin(), out_.w.buf().end());
    }
    out_.w.clear();
}

void Client::write_op_begin() {
    if (batch_open_) return;
    out_.begin(Msg::WriteBegin);
    out_.w.u64(++seq_);
    out_.w.u64(applied_);
    out_.end();
    batch_open_ = true;
}

void Client::write_op_end() {
    if (!batch_open_) return;
    out_.begin(Msg::WriteEnd);
    out_.end();
    batch_open_ = false;
}

void Client::send_request(ReqOp op, Id target, TypeId type, Id parent, const void* data, size_t size, uint64_t req) {
    write_op_end();
    out_.begin(Msg::Request);
    out_.w.u64(req);
    out_.w.u16(s_.device);
    out_.w.u8(uint8_t(op));
    out_.w.id(target);
    out_.w.u32(type == kNoType ? kNoType : s_.to_wire(type));
    out_.w.id(parent);
    out_.w.bytes(data, size);
    out_.end();
}

void Client::step_begin() {
    if (!link_) return;
    if (!link_->up()) closed_ = true;
    link_->recv(in_);
    each_frame(in_, [&](Msg kind, Reader& r) { handle(kind, r); });
    if (types_changed_) {
        w_.rebind_types();
        types_changed_ = false;
    }
    w_.set_author(Author{});
}

void Client::handle(Msg kind, Reader& r) {
    if (refused_) return;
    bool state_op = kind == Msg::Create || kind == Msg::Destroy || kind == Msg::Parent || kind == Msg::Set || kind == Msg::Remove;
    if (in_step_ && state_op) {
        size_t n = r.left();
        const std::byte* p = r.raw(n);
        pending_.push_back({kind, std::vector<std::byte>(p, p + n)});
        return;
    }
    switch (kind) {
    case Msg::Welcome: {
        uint16_t device = r.u16();
        uint64_t run = r.u64();
        board_ = r.u64();
        applied_ = r.u64();
        viewer_ = r.id();
        r.u8();
        uint64_t next = r.u64();
        if (s_.device != device && s_.live) {
            w_.report("sync: this world holds elements of device %u but the node paired it as %u; it cannot join", s_.device, device);
            refused_ = true;
            disconnect();
            return;
        }
        s_.device = device;
        s_.set_next_counter(device, next);
        fresh_run_ = run != run_;
        run_ = run;
        confirmed_.clear();
        break;
    }
    case Msg::TypeDef: {
        TypeId wire;
        TypeDesc d = read_typedef(r, wire);
        if (r.failed() || (d.flags & (kTypeNoSync | kTypeDead))) break;
        TypeId prev = s_.find_type(d.name);
        TypeId got = s_.register_type(d);
        if (s_.type(got).flags & kTypeNoSync) {
            w_.report("sync: type %s is local here but synced on the board; this world cannot join it", d.name.c_str());
            refused_ = true;
            disconnect();
            return;
        }
        s_.map_wire(got, wire);
        if (d.name == "dv::Authority") t_auth_ = got;
        if (d.name == "dv::LiveSync") t_live_ = got;
        if (d.name == "dv::Transient") t_tr_ = got;
        if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_owned(prev, got))
            w_.report("sync: this device's values of %s could not be converted to the board's new layout", d.name.c_str());
        types_changed_ = true;
        break;
    }
    case Msg::StepBegin:
        r.u64();
        in_step_ = true;
        pending_.clear();
        break;
    case Msg::StepEnd: {
        uint64_t label = r.u64();
        in_step_ = false;
        w_.set_author(kFromNode);
        for (auto& [k, bytes] : pending_) {
            Reader pr(bytes);
            apply_remote(k, pr);
        }
        pending_.clear();
        w_.collect(kFromNode);
        w_.set_author(Author{});
        applied_ = label;
        break;
    }
    case Msg::Joined: {
        applied_ = r.u64();
        joined_ = true;
        // Others' elements that the snapshot did not include were deleted while this iPad was away.
        std::vector<Id> gone;
        for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
            for (uint32_t row = 0; row < s_.tables[ti].rows; ++row) {
                Id id = s_.tables[ti].ids[row];
                if (owner_of(id) != s_.device && !confirmed_.has(id)) gone.push_back(id);
            }
        w_.set_author(kFromNode);
        for (Id id : gone) s_.destroy(id);
        w_.collect(kFromNode);
        w_.set_author(Author{});
        // After a node restart this iPad uploads everything it owns; otherwise only what changed while offline.
        if (fresh_run_) {
            for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
                for (uint32_t row = 0; row < s_.tables[ti].rows; ++row) {
                    Id id = s_.tables[ti].ids[row];
                    if (owner_of(id) != s_.device || id == viewer_) continue;
                    write_op_begin();
                    out_.begin(Msg::Create);
                    encode_element(w_, id, Id{}, out_.w);
                    out_.end();
                }
        }
        write_op_end();
        std::vector<std::byte> queued;
        queued.swap(outbox_);
        out_.w.raw(queued.data(), queued.size());
        flush_out();
        break;
    }
    case Msg::Create:
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove:
        w_.set_author(kFromNode);
        apply_remote(kind, r);
        w_.collect(kFromNode);
        w_.set_author(Author{});
        break;
    case Msg::MoveAsk: {
        // Released at publish, after every write made to the element so far has gone out.
        Id id = r.id();
        r.u16();
        uint32_t number = r.u32();
        releases_.push_back({id, number});
        break;
    }
    case Msg::Request: request_in(r); break;
    case Msg::Result: {
        uint64_t req = r.u64();
        results_[req] = Status(r.u8());
        while (results_.size() > 4096) results_.erase(results_.begin());
        break;
    }
    case Msg::Summary: {
        refresh(held_sums_, held_dirty_, false);
        for (uint32_t g = 0; g < kGroups; ++g) {
            uint64_t theirs = r.u64(), mine = 0;
            for (uint32_t k = 0; k < 256; ++k) mine += held_sums_[g * 256 + k];
            if (theirs != mine) {
                out_.begin(Msg::WantGroup);
                out_.w.u32(g);
                out_.end();
            }
        }
        flush_out();
        break;
    }
    case Msg::GroupHashes: {
        uint32_t g = r.u32();
        if (g >= kGroups) break;
        refresh(held_sums_, held_dirty_, false);
        std::vector<uint32_t> want;
        for (uint32_t k = 0; k < 256; ++k)
            if (r.u64() != held_sums_[g * 256 + k]) want.push_back(g * 256 + k);
        if (!want.empty()) {
            out_.begin(Msg::WantBuckets);
            out_.w.u32(uint32_t(want.size()));
            for (uint32_t b : want) out_.w.u32(b);
            out_.end();
            flush_out();
        }
        break;
    }
    case Msg::BucketData: {
        uint32_t b = r.u32(), n = r.u32();
        if (b >= kBuckets) break;
        std::vector<Id> got;
        w_.set_author(kFromNode);
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            Reader peek = r;
            Id id = peek.id();
            if (s_.alive(id) && owner_of(id) == s_.device) {
                skip_element(r);
                continue;
            }
            got.push_back(apply_element(w_, r));
            index_.add(got.back());
        }
        std::vector<Id> stale;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) != s_.device && std::find(got.begin(), got.end(), id) == got.end()) stale.push_back(id);
        });
        for (Id id : stale) s_.destroy(id);
        w_.collect(kFromNode);
        w_.set_author(Author{});
        break;
    }
    case Msg::WantGroup: {
        uint32_t g = r.u32() % kGroups;
        refresh(owned_sums_, owned_dirty_, true);
        out_.begin(Msg::GroupHashes);
        out_.w.u32(g);
        for (uint32_t k = 0; k < 256; ++k) out_.w.u64(owned_sums_[g * 256 + k]);
        out_.end();
        flush_out();
        break;
    }
    case Msg::WantBuckets: {
        uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            uint32_t b = r.u32() % kBuckets;
            std::vector<Id> ids;
            index_.each(b, w_, [&](Id id) {
                if (owner_of(id) == s_.device) ids.push_back(id);
            });
            out_.begin(Msg::BucketData);
            out_.w.u32(b);
            out_.w.u32(uint32_t(ids.size()));
            for (Id id : ids) encode_element(w_, id, Id{}, out_.w);
            out_.end();
        }
        flush_out();
        break;
    }
    case Msg::Blob: {
        Hash128 h{r.u64(), r.u64()};
        auto [data, size] = r.bytes();
        if (!r.failed() && content_hash(data, size) == h) w_.payloads().put(data, size, applied_);
        wanted_.erase(h);
        break;
    }
    case Msg::Resend: {
        Id id = r.id();
        if (!owns(id)) break;
        write_op_begin();
        out_.begin(Msg::Create);
        encode_element(w_, id, Id{}, out_.w);
        out_.end();
        flush_out();
        break;
    }
    default: break;
    }
}

// The owner named inside an encoded element: its Authority component, else the device that created it.
uint16_t Client::incoming_owner(Reader peek) const {
    Id id = peek.id();
    peek.id();
    uint32_t n = peek.u32();
    for (uint32_t i = 0; i < n && !peek.failed(); ++i) {
        TypeId t = s_.from_wire(peek.u32());
        auto [p, size] = peek.bytes();
        if (t == t_auth_ && size == sizeof(Authority)) {
            Authority a;
            std::memcpy(&a, p, sizeof(a));
            return a.device;
        }
    }
    return id.device();
}

// A node copy of an element this iPad owns is applied only when it names another owner.
void Client::apply_remote(Msg kind, Reader& r) {
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id();
        confirmed_.set(id, true);
        if (s_.alive(id) && owner_of(id) == s_.device && incoming_owner(r) == s_.device) {
            skip_element(r);
            return;
        }
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
        if (const Authority* a = w_.get<Authority>(id)) moved_[id.v] = *a;
        return;
    }
    Id id = r.id();
    if (!s_.alive(id)) return;
    if (kind == Msg::Destroy) {
        s_.destroy(id);
        moved_.erase(id.v);
        return;
    }
    if (kind == Msg::Parent) {
        Id parent = r.id();
        s_.set_parent(id, s_.alive(parent) ? parent : Id{});
        return;
    }
    TypeId t = s_.from_wire(r.u32());
    r.u32();
    if (t >= s_.meta.n) return;
    if (t != t_auth_ && owner_of(id) == s_.device) return;
    if (kind == Msg::Remove) {
        s_.remove(id, t);
        if (t == t_auth_) moved_.erase(id.v);
        return;
    }
    auto [bytes, size] = r.bytes();
    if (r.failed() || size != s_.meta[t].size) return;
    const void* data = bytes;
    std::vector<std::byte> buf;
    TypeId to = upgrade(s_, t, data, buf);
    if (to == kNoType) {
        w_.report("sync: a value of %s arrived in an old layout that cannot be converted; skipped", s_.type(t).name.p);
        return;
    }
    if (to != t) {
        s_.remove(id, t);
        t = to;
    }
    s_.add(id, t, s_.meta[t].size ? data : nullptr);
    if (t == t_auth_) {
        Authority a;
        std::memcpy(&a, data, sizeof(a));
        moved_[id.v] = a;
        if (a.device != s_.device) {
            deferred_.erase(std::remove_if(deferred_.begin(), deferred_.end(), [&](auto& p) { return p.first == id; }), deferred_.end());
            live_pending_.erase(std::remove_if(live_pending_.begin(), live_pending_.end(), [&](auto& p) { return p.first == id; }),
                                live_pending_.end());
        }
    }
}

void Client::request_in(Reader& r) {
    uint64_t fid = r.u64();
    uint16_t requester = r.u16();
    ReqOp op = ReqOp(r.u8());
    Id target = r.id();
    TypeId type = r.u32();
    Id parent = r.id();
    auto [bytes, size] = r.bytes();
    Status st = Status::Applied;
    if (r.failed()) return;
    if (type != kNoType) type = s_.from_wire(type);
    const void* data = bytes;
    std::vector<std::byte> buf;
    if (op == ReqOp::Set && type < s_.meta.n && size == s_.meta[type].size) {
        type = upgrade(s_, type, data, buf);
        if (type != kNoType) size = s_.meta[type].size;
    }
    if (!s_.alive(target) || !owns(target)) {
        st = s_.alive(target) ? Status::Refused : Status::Gone;
    } else {
        RequestView v{requester, op, target, type, parent, static_cast<const std::byte*>(data), size};
        bool ok = !request_policy || request_policy(w_, v);
        // Applied as this iPad's own write, so it goes out to the node like any other.
        w_.set_author(Author{});
        if (ok) {
            switch (op) {
            case ReqOp::Set:
                if (type < s_.meta.n && size == s_.meta[type].size && synced(s_, type) && type != t_auth_) s_.add(target, type, size ? data : nullptr);
                else ok = false;
                break;
            case ReqOp::Remove:
                if (type != t_auth_) s_.remove(target, type);
                break;
            case ReqOp::Destroy: s_.destroy(target); break;
            case ReqOp::Parent: ok = s_.set_parent(target, s_.alive(parent) ? parent : Id{}); break;
            case ReqOp::TakeAuthority: ok = false; break;
            }
        }
        w_.collect(Author{});
        st = ok ? Status::Applied : Status::Refused;
    }
    out_.begin(Msg::Result);
    out_.w.u64(fid);
    out_.w.u8(uint8_t(st));
    out_.w.u64(applied_);
    out_.end();
}

void Client::send_set(Id id, TypeId t) {
    const void* v = s_.get(id, t);
    if (!v) return;
    upload(id, t);
    write_op_begin();
    out_.begin(Msg::Set);
    out_.w.id(id);
    out_.w.u32(s_.to_wire(t));
    out_.w.u32(number_of(id));
    out_.w.bytes(v, s_.meta[t].size);
    out_.end();
}

// Every write made to an element goes out before the Release that hands it over.
void Client::send_releases() {
    if (releases_.empty()) return;
    auto by_id = [](const auto& a, const auto& b) { return a.first.v < b.first.v; };
    std::sort(releases_.begin(), releases_.end(), by_id);
    auto releasing = [&](Id id) { return std::binary_search(releases_.begin(), releases_.end(), std::pair<Id, uint32_t>{id, 0}, by_id); };
    for (auto* list : {&live_pending_, &deferred_}) {
        auto mid = std::stable_partition(list->begin(), list->end(), [&](const auto& e) { return !releasing(e.first); });
        for (auto it = mid; it != list->end(); ++it)
            if (owns(it->first)) send_set(it->first, it->second);
        list->erase(mid, list->end());
    }
    write_op_end();
    for (auto [id, number] : releases_) {
        if (!owns(id) || number_of(id) != number) continue;
        out_.begin(Msg::Release);
        out_.w.id(id);
        out_.w.u32(number);
        out_.end();
    }
    releases_.clear();
}

void Client::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    uint16_t me = s_.device;
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Create) index_.add(lo.op.id);
        mark_dirty(lo.op.id);
    }
    for (const Change& c : changes) mark_dirty(c.id);

    using Key = std::pair<Id, TypeId>;
    auto key_less = [](const Key& a, const Key& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.second < b.second; };
    std::vector<Key> sent;
    for (const LoggedOp& lo : ops) {
        if (lo.author.device != me) continue;
        const StructOp& op = lo.op;
        Id id = op.id;
        bool mine = owner_of(id) == me;
        switch (op.op) {
        case Op::Create:
            if (!s_.alive(id)) break;
            each_component(w_, id, Id{}, [&](TypeId t, const void*, size_t) { upload(id, t); });
            write_op_begin();
            out_.begin(Msg::Create);
            encode_element(w_, id, Id{}, out_.w);
            out_.end();
            break;
        case Op::Destroy:
            if (mine) {
                write_op_begin();
                out_.begin(Msg::Destroy);
                out_.w.id(id);
                out_.w.u32(number_of(id));
                out_.end();
            } else {
                send_request(ReqOp::Destroy, id, kNoType, Id{}, nullptr, 0, next_req_++);
            }
            moved_.erase(id.v);
            live_due_.erase(id.v);
            break;
        case Op::Parent:
            if (!s_.alive(id)) break;
            if (mine) {
                write_op_begin();
                out_.begin(Msg::Parent);
                out_.w.id(id);
                out_.w.u32(number_of(id));
                out_.w.id(s_.parent(id));
                out_.end();
            } else {
                send_request(ReqOp::Parent, id, kNoType, s_.parent(id), nullptr, 0, next_req_++);
            }
            break;
        case Op::Add:
        case Op::Remove: {
            if (!s_.alive(id) || !synced(s_, op.type) || op.type == t_auth_) break;
            bool add = op.op == Op::Add;
            const void* v = add ? s_.get(id, op.type) : nullptr;
            if (add && !v) break;
            if (add) sent.push_back({id, op.type});
            if (mine && add) {
                send_set(id, op.type);
            } else if (mine) {
                write_op_begin();
                out_.begin(Msg::Remove);
                out_.w.id(id);
                out_.w.u32(s_.to_wire(op.type));
                out_.w.u32(number_of(id));
                out_.end();
            } else {
                if (v) upload(id, op.type);
                send_request(add ? ReqOp::Set : ReqOp::Remove, id, op.type, Id{}, v, v ? s_.meta[op.type].size : 0, next_req_++);
            }
            break;
        }
        }
    }
    std::sort(sent.begin(), sent.end(), key_less);
    std::vector<Key> asks;
    for (const Change& c : changes) {
        if (c.author.device != me || !s_.alive(c.id) || !synced(s_, c.type) || c.type == t_auth_) continue;
        Key k{c.id, c.type};
        if (std::binary_search(sent.begin(), sent.end(), k, key_less)) continue;
        if (owner_of(c.id) != me) asks.push_back(k);
        else if ((t_live_ != kNoType && s_.has(c.id, t_live_)) || (t_tr_ != kNoType && s_.has(c.id, t_tr_))) live_pending_.push_back(k);
        else deferred_.push_back(k);
    }
    std::sort(asks.begin(), asks.end(), key_less);
    asks.erase(std::unique(asks.begin(), asks.end()), asks.end());
    for (auto [id, t] : asks)
        if (const void* v = s_.get(id, t)) {
            upload(id, t);
            send_request(ReqOp::Set, id, t, Id{}, v, s_.meta[t].size, next_req_++);
        }

    ++steps_;
    bool tick = steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    bool summary = tick && ++ticks_ % std::max<uint32_t>(1, timing_.summary_every) == 0;
    auto send_sets = [&](std::vector<Key>& list, bool rate_limited) {
        std::sort(list.begin(), list.end(), key_less);
        list.erase(std::unique(list.begin(), list.end()), list.end());
        std::vector<Key> later;
        Id cur;
        bool due_now = true;
        for (auto [id, t] : list) {
            if (!owns(id)) continue;
            if (rate_limited && id != cur) {
                cur = id;
                uint64_t& due = live_due_[id.v];
                due_now = due <= steps_;
                if (due_now) {
                    const LiveSync* ls = t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr;
                    float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : 1e9f;
                    due = steps_ + uint64_t(timing_.steps_per_second / hz);
                }
            }
            if (rate_limited && !due_now) later.push_back({id, t});
            else send_set(id, t);
        }
        list.swap(later);
    };
    send_sets(live_pending_, !summary);
    if (tick) send_sets(deferred_, false);
    send_releases();
    write_op_end();
    if (summary && joined_) {
        refresh(owned_sums_, owned_dirty_, true);
        out_.begin(Msg::Summary);
        for (uint32_t g = 0; g < kGroups; ++g) {
            uint64_t sum = 0;
            for (uint32_t k = 0; k < 256; ++k) sum += owned_sums_[g * 256 + k];
            out_.w.u64(sum);
        }
        out_.end();
    }
    flush_out();
}

} // namespace dv::sync
