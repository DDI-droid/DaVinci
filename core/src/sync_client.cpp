#include "davinci/sync_client.hpp"

#include <algorithm>

namespace dv::sync {

namespace {

constexpr Author kFromNode{kNodeDevice, 0};

} // namespace

Client::Client(World& w, uint64_t device_key, Timing timing) : w_(w), s_(w.store()), key_(device_key), timing_(timing) {
    w_.follow_registry(true);
    w_.on_step_begin([this](World&) { step_begin(); });
    payloads.track(w_);
    w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

void Client::want(Hash128 h) {
    if (!h || payloads.get(h)) return;
    if (batch_open_) {
        out_.begin(Msg::WriteEnd);
        out_.end();
        batch_open_ = false;
    }
    out_.begin(Msg::BlobWant);
    out_.w.u64(h.lo);
    out_.w.u64(h.hi);
    out_.end();
}

// A payload goes out ahead of the write batch that refers to it, so the node never holds a dangling hash.
void Client::upload(Id id, TypeId t) {
    for_each_hash(s_, id, t, [&](Hash128 h) {
        if (uploaded_.count(h)) return;
        const auto* data = payloads.get(h);
        if (!data || data->empty()) return;
        bool reopen = batch_open_;
        if (batch_open_) {
            out_.begin(Msg::WriteEnd);
            out_.end();
            batch_open_ = false;
        }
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
    joined_ = false;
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

uint16_t Client::owner_of(Id id) const {
    auto it = moved_.find(id.v);
    return it == moved_.end() ? id.device() : it->second.device;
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
    if (batch_open_) {
        out_.begin(Msg::WriteEnd);
        out_.end();
        batch_open_ = false;
    }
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

void Client::send_request(ReqOp op, Id target, TypeId type, Id parent, const void* data, size_t size, uint64_t req) {
    if (batch_open_) {
        out_.begin(Msg::WriteEnd);
        out_.end();
        batch_open_ = false;
    }
    out_.begin(Msg::Request);
    out_.w.u64(req);
    out_.w.u16(s_.device);
    out_.w.u8(uint8_t(op));
    out_.w.id(target);
    out_.w.u32(type);
    out_.w.id(parent);
    out_.w.bytes(data, size);
    out_.end();
}

void Client::step_begin() {
    if (!link_) return;
    if (!link_->up()) closed_ = true;
    link_->recv(in_);
    each_frame(in_, [&](Msg kind, Reader& r) { handle(kind, r); });
    w_.set_author(Author{});
}

void Client::handle(Msg kind, Reader& r) {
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
        if (s_.device != device) {
            DV_CHECK(s_.live == 0, "sync: this world belongs to device %u but the node paired it as %u", s_.device, device);
            s_.device = device;
        }
        fresh_run_ = run != run_;
        run_ = run;
        confirmed_.clear();
        break;
    }
    case Msg::TypeDef: {
        TypeId id;
        TypeDesc d = read_typedef(r, id);
        TypeId got = s_.register_type(d);
        DV_CHECK(got == id, "sync: type %s is %u here but %u on the board; this world cannot join it", d.name.c_str(), got, id);
        if (d.name == "dv::Authority") t_auth_ = id;
        if (d.name == "dv::LiveSync") t_live_ = id;
        if (d.name == "dv::Transient") t_tr_ = id;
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
        if (batch_open_) {
            out_.begin(Msg::WriteEnd);
            out_.end();
            batch_open_ = false;
        }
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
        Id id = r.id();
        r.u16();
        uint32_t number = r.u32();
        std::vector<std::pair<Id, TypeId>> keep;
        for (auto [e, t] : deferred_) {
            if (e != id) {
                keep.push_back({e, t});
                continue;
            }
            if (const void* v = s_.get(e, t)) {
                write_op_begin();
                out_.begin(Msg::Set);
                out_.w.id(e);
                out_.w.u32(t);
                out_.w.u32(number);
                out_.w.bytes(v, s_.meta[t].size);
                out_.end();
            }
        }
        deferred_.swap(keep);
        if (batch_open_) {
            out_.begin(Msg::WriteEnd);
            out_.end();
            batch_open_ = false;
        }
        out_.begin(Msg::Release);
        out_.w.id(id);
        out_.w.u32(number);
        out_.end();
        flush_out();
        break;
    }
    case Msg::Request: request_in(r); break;
    case Msg::Result: {
        uint64_t req = r.u64();
        results_[req] = Status(r.u8());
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
        if (!r.failed() && content_hash(data, size) == h) payloads.put(data, size, applied_);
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

// The node never sends state for elements this iPad owns, except their authority and, on a fresh pairing, the
// elements it created on this iPad's behalf.
void Client::apply_remote(Msg kind, Reader& r) {
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id();
        confirmed_.set(id, true);
        if (s_.alive(id) && owner_of(id) == s_.device) {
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
    TypeId t = r.u32();
    r.u32();
    if (t >= s_.meta.n) return;
    if (t != t_auth_ && owner_of(id) == s_.device) return;
    if (kind == Msg::Remove) {
        s_.remove(id, t);
        if (t == t_auth_) moved_.erase(id.v);
        return;
    }
    auto [data, size] = r.bytes();
    if (r.failed() || size != s_.meta[t].size) return;
    s_.add(id, t, size ? data : nullptr);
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
    auto [data, size] = r.bytes();
    Status st = Status::Applied;
    if (r.failed()) return;
    if (!s_.alive(target) || !owns(target)) {
        st = s_.alive(target) ? Status::Refused : Status::Gone;
    } else {
        RequestView v{requester, op, target, type, parent, data, size};
        bool ok = !request_policy || request_policy(w_, v);
        if (ok) {
            switch (op) {
            case ReqOp::Set:
                if (type < s_.meta.n && size == s_.meta[type].size && synced(s_, type)) s_.add(target, type, size ? data : nullptr);
                else ok = false;
                break;
            case ReqOp::Remove: s_.remove(target, type); break;
            case ReqOp::Destroy: s_.destroy(target); break;
            case ReqOp::Parent: ok = s_.set_parent(target, s_.alive(parent) ? parent : Id{}); break;
            case ReqOp::TakeAuthority: ok = false; break;
            }
        }
        st = ok ? Status::Applied : Status::Refused;
    }
    out_.begin(Msg::Result);
    out_.w.u64(fid);
    out_.w.u8(uint8_t(st));
    out_.w.u64(applied_);
    out_.end();
}

void Client::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    uint16_t me = s_.device;
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Create) index_.add(lo.op.id);
        mark_dirty(lo.op.id);
    }
    for (const Change& c : changes) mark_dirty(c.id);

    for (const LoggedOp& lo : ops) {
        if (lo.author.device != me) continue;
        const StructOp& op = lo.op;
        Id id = op.id;
        uint16_t owner = owner_of(id);
        uint32_t number = 0;
        if (auto it = moved_.find(id.v); it != moved_.end()) number = it->second.number;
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
            if (owner == me) {
                write_op_begin();
                out_.begin(Msg::Destroy);
                out_.w.id(id);
                out_.w.u32(number);
                out_.end();
            } else {
                send_request(ReqOp::Destroy, id, kNoType, Id{}, nullptr, 0, next_req_++);
            }
            moved_.erase(id.v);
            break;
        case Op::Parent:
            if (!s_.alive(id)) break;
            if (owner == me) {
                write_op_begin();
                out_.begin(Msg::Parent);
                out_.w.id(id);
                out_.w.u32(number);
                out_.w.id(s_.parent(id));
                out_.end();
            } else {
                send_request(ReqOp::Parent, id, kNoType, s_.parent(id), nullptr, 0, next_req_++);
            }
            break;
        case Op::Add:
        case Op::Remove: {
            if (!s_.alive(id) || !synced(s_, op.type) || op.type == t_auth_) break;
            const void* v = op.op == Op::Add ? s_.get(id, op.type) : nullptr;
            if (op.op == Op::Add && !v) break;
            if (v) upload(id, op.type);
            if (owner == me) {
                write_op_begin();
                out_.begin(op.op == Op::Add ? Msg::Set : Msg::Remove);
                out_.w.id(id);
                out_.w.u32(op.type);
                out_.w.u32(number);
                if (op.op == Op::Add) out_.w.bytes(v, s_.meta[op.type].size);
                out_.end();
            } else {
                send_request(op.op == Op::Add ? ReqOp::Set : ReqOp::Remove, id, op.type, Id{}, v, v ? s_.meta[op.type].size : 0, next_req_++);
            }
            break;
        }
        }
    }
    for (const Change& c : changes) {
        if (c.author.device != me || !s_.alive(c.id) || !synced(s_, c.type) || c.type == t_auth_) continue;
        if (owner_of(c.id) == me) {
            if ((t_live_ != kNoType && s_.has(c.id, t_live_)) || (t_tr_ != kNoType && s_.has(c.id, t_tr_))) live_pending_.push_back({c.id, c.type});
            else deferred_.push_back({c.id, c.type});
        } else if (const void* v = s_.get(c.id, c.type)) {
            upload(c.id, c.type);
            send_request(ReqOp::Set, c.id, c.type, Id{}, v, s_.meta[c.type].size, next_req_++);
        }
    }

    ++steps_;
    bool tick = steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    bool summary = tick && ++ticks_ % std::max<uint32_t>(1, timing_.summary_every) == 0;
    auto send_sets = [&](std::vector<std::pair<Id, TypeId>>& list, bool rate_limited) {
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.second < b.second; });
        list.erase(std::unique(list.begin(), list.end()), list.end());
        std::vector<std::pair<Id, TypeId>> later;
        for (auto [id, t] : list) {
            if (!owns(id)) continue;
            if (rate_limited) {
                uint64_t& due = live_due_[id.v];
                if (due > steps_) {
                    later.push_back({id, t});
                    continue;
                }
                const LiveSync* ls = t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr;
                float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : 1e9f;
                due = steps_ + uint64_t(timing_.steps_per_second / hz);
            }
            const void* v = s_.get(id, t);
            if (!v) continue;
            uint32_t number = 0;
            if (auto it = moved_.find(id.v); it != moved_.end()) number = it->second.number;
            upload(id, t);
            write_op_begin();
            out_.begin(Msg::Set);
            out_.w.id(id);
            out_.w.u32(t);
            out_.w.u32(number);
            out_.w.bytes(v, s_.meta[t].size);
            out_.end();
        }
        list.swap(later);
    };
    send_sets(live_pending_, !summary);
    if (tick) send_sets(deferred_, false);
    if (batch_open_) {
        out_.begin(Msg::WriteEnd);
        out_.end();
        batch_open_ = false;
    }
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
