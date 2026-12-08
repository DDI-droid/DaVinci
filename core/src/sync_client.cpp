#include "davinci/sync_client.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

namespace dv::sync {

namespace {

constexpr Author kFromNode{kNodeDevice, 0};
constexpr uint32_t kMetaMagic = 0x44564331;

bool is_state_op(Msg kind) {
    return kind == Msg::Create || kind == Msg::Destroy || kind == Msg::Parent || kind == Msg::Set || kind == Msg::Remove || kind == Msg::Hide;
}

bool read_all(const std::string& path, std::vector<std::byte>& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::byte buf[65536];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) out.insert(out.end(), buf, buf + n);
    ::close(fd);
    return n == 0;
}

bool write_fd(int fd, const std::byte* p, size_t n) {
    while (n) {
        ssize_t put = ::write(fd, p, n);
        if (put <= 0) return false;
        p += put;
        n -= size_t(put);
    }
    return ::fsync(fd) == 0;
}

bool write_atomic(const std::string& path, const std::vector<std::byte>& data) {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = write_fd(fd, data.data(), data.size());
    ::close(fd);
    return ok && ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool append(const std::string& path, const std::vector<std::byte>& data) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = write_fd(fd, data.data(), data.size());
    ::close(fd);
    return ok;
}

void write_batch(Writer& w, uint64_t seq, const std::vector<std::byte>& body) {
    w.u64(seq);
    w.u32(uint32_t(body.size()));
    w.raw(body.data(), body.size());
}

} // namespace

Client::Client(World& w, uint64_t device_key, Timing timing, std::string storage)
    : w_(w), s_(w.store()), key_(device_key), timing_(timing), storage_(std::move(storage)) {
    w_.follow_registry(true);
    s_.wire_mapped = true;
    if (s_.index != RecordIndex::Hashed) w_.report("sync: an iPad's world should be created with RecordIndex::Hashed");
    for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
        for (uint32_t r = 0; r < s_.tables[ti].rows; ++r) index_.add(s_.tables[ti].ids[r]);
    restore();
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
    if (!h || w_.payloads().get(h) || !wanted_.emplace(h, steps_).second) return;
    chatter_.begin(Msg::BlobWant);
    chatter_.w.u64(h.lo);
    chatter_.w.u64(h.hi);
    chatter_.end();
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
    chatter_.w.clear();
    in_step_ = false;
    FrameWriter f;
    f.begin(Msg::Hello);
    f.w.u16(kProtocol);
    f.w.u64(key_);
    f.w.u64(run_);
    f.w.u64(applied_);
    f.w.u32(capabilities);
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
    auto r = w_.result(request);
    if (!r) return std::nullopt;
    return r->status;
}

void Client::mark_dirty(Id id) {
    uint32_t b = bucket_of(id);
    held_dirty_[b] = 1;
    owned_dirty_[b] = 1;
}

uint64_t Client::held_sum(uint32_t b) {
    uint64_t sum = 0;
    index_.each(b, w_, [&](Id id) {
        if (owner_of(id) != s_.device && !anchors_.has(id)) sum += hash_element(w_, id, Id{}, scratch_);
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

// This step's writes become one batch, numbered when it first goes out, kept until the node acknowledges it.
void Client::seal_batch() {
    if (!out_.w.size()) return;
    unacked_.push_back(Batch{0, out_.w.buf()});
    out_.w.clear();
    if (joined_ && online()) transmit(unacked_.back());
}

void Client::transmit(Batch& b) {
    if (!b.seq) b.seq = ++seq_;
    FrameWriter f;
    f.begin(Msg::WriteBegin);
    f.w.u64(b.seq);
    f.w.u64(applied_);
    f.end();
    f.w.raw(b.body.data(), b.body.size());
    f.begin(Msg::WriteEnd);
    f.end();
    if (!link_->send(f.w.buf().data(), f.w.size())) closed_ = true;
}

void Client::transmit_all() {
    for (Batch& b : unacked_) {
        if (!online()) return;
        transmit(b);
    }
}

void Client::acknowledge(uint64_t seq) {
    bool trimmed = false;
    while (!unacked_.empty() && unacked_.front().seq && unacked_.front().seq <= seq) {
        unacked_.pop_front();
        trimmed = true;
    }
    if (!trimmed || storage_.empty()) return;
    file_fresh_ = false;
    if (unacked_.empty()) ::unlink((storage_ + "/outbox").c_str());
}

void Client::send_chatter() {
    if (!chatter_.w.size()) return;
    if (joined_ && online() && !link_->send(chatter_.w.buf().data(), chatter_.w.size())) closed_ = true;
    chatter_.w.clear();
}

void Client::step_begin() {
    if (!link_) return;
    if (!link_->up() && !closed_) {
        closed_ = true;
        joined_ = false;
    }
    link_->recv(in_);
    each_frame(in_, [&](Msg kind, Reader& r) { handle(kind, r); });
    if (types_changed_) {
        w_.rebind_types();
        types_changed_ = false;
    }
    send_chatter();
    w_.set_author(Author{});
}

void Client::handle(Msg kind, Reader& r) {
    if (refused_) return;
    if (in_step_ && is_state_op(kind)) {
        size_t n = r.left();
        const std::byte* p = r.raw(n);
        pending_.push_back({kind, std::vector<std::byte>(p, p + n)});
        return;
    }
    switch (kind) {
    case Msg::Welcome: return on_welcome(r);
    case Msg::TypeDef: return on_typedef(r);
    case Msg::StepBegin:
        r.u64();
        in_step_ = true;
        pending_.clear();
        return;
    case Msg::StepEnd: return on_step_end(r);
    case Msg::Joined: return on_joined(r);
    case Msg::Create:
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove:
    case Msg::Hide:
        w_.set_author(kFromNode);
        apply_remote(kind, r);
        w_.collect(kFromNode);
        w_.set_author(Author{});
        return;
    case Msg::MoveAsk: {
        Id id = r.id();
        r.u16();
        uint32_t number = r.u32();
        releases_.push_back({id, number});
        return;
    }
    case Msg::Request: return on_request(r);
    case Msg::Result: return on_result(r);
    case Msg::Summary: return on_summary(r);
    case Msg::GroupHashes: return on_group_hashes(r);
    case Msg::BucketData: return on_bucket_data(r);
    case Msg::WantGroup: return on_want_group(r);
    case Msg::WantBuckets: return on_want_buckets(r);
    case Msg::Blob: return on_blob(r);
    case Msg::Resend: return on_resend(r);
    default: return;
    }
}

void Client::on_welcome(Reader& r) {
    uint16_t device = r.u16();
    uint64_t run = r.u64();
    board_ = r.u64();
    set_applied(r.u64());
    viewer_ = r.id();
    r.u8();
    uint64_t next = r.u64();
    uint64_t last_seq = r.u64();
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
    seq_ = std::max(seq_, last_seq);
    acknowledge(last_seq);
    confirmed_.clear();
    save_meta();
}

void Client::on_typedef(Reader& r) {
    TypeId wire;
    TypeDesc d = read_typedef(r, wire);
    if (r.failed() || (d.flags & (kTypeNoSync | kTypeDead))) return;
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
    if (d.name == "dv::Placement") t_place_ = got;
    if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_owned(prev, got))
        w_.report("sync: this device's values of %s could not be converted to the board's new layout", d.name.c_str());
    types_changed_ = true;
}

// A node step applies whole; it also says which of this iPad's write batches the node has applied.
void Client::on_step_end(Reader& r) {
    uint64_t label = r.u64();
    uint64_t acked = r.u64();
    in_step_ = false;
    w_.set_author(kFromNode);
    for (auto& [k, bytes] : pending_) {
        Reader pr(bytes);
        apply_remote(k, pr);
    }
    pending_.clear();
    w_.collect(kFromNode);
    w_.set_author(Author{});
    set_applied(label);
    if (!r.failed()) acknowledge(acked);
}

// The board step library logic runs on, here the node step this iPad last applied.
void Client::set_applied(uint64_t step) {
    applied_ = step;
    w_.set_board_step(step);
}

// Others' elements the snapshot left out were deleted meanwhile; after a node restart everything this iPad owns goes up again.
void Client::on_joined(Reader& r) {
    set_applied(r.u64());
    joined_ = true;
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
    if (fresh_run_)
        for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
            for (uint32_t row = 0; row < s_.tables[ti].rows; ++row) {
                Id id = s_.tables[ti].ids[row];
                if (owner_of(id) != s_.device || id == viewer_) continue;
                out_.begin(Msg::Create);
                encode_element(w_, id, Id{}, out_.w);
                out_.end();
            }
    if (out_.w.size()) {
        unacked_.push_back(Batch{0, out_.w.buf()});
        out_.w.clear();
    }
    transmit_all();
    w_.emit(viewer_, BoardJoined{applied_});
}

// A request the node forwarded: the owner's policy decides; a take approved here lets the node move the element.
void Client::on_request(Reader& r) {
    uint64_t fid = r.u64();
    uint16_t requester = r.u16();
    ReqOp op = ReqOp(r.u8());
    Id target = r.id();
    TypeId type = r.u32();
    Id parent = r.id();
    uint32_t number = r.u32();
    uint16_t device = r.u16();
    auto [bytes, size] = r.bytes();
    if (r.failed()) return;
    if (type != kNoType) type = s_.from_wire(type);
    const void* data = bytes;
    std::vector<std::byte> buf;
    if (op == ReqOp::Set && type < s_.meta.n && size == s_.meta[type].size) {
        type = upgrade(s_, type, data, buf);
        if (type != kNoType) size = s_.meta[type].size;
    }
    Status st = Status::Refused;
    if (!s_.alive(target)) st = Status::Gone;
    else if (owns(target)) {
        RequestView v{requester, op, target, type, parent, device, number, static_cast<const std::byte*>(data), size};
        bool ok = !request_policy || request_policy(w_, v);
        w_.set_author(Author{});
        if (ok) {
            switch (op) {
            case ReqOp::Set:
                ok = type < s_.meta.n && size == s_.meta[type].size && synced(s_, type) && type != t_auth_;
                if (ok) s_.add(target, type, size ? data : nullptr);
                break;
            case ReqOp::Remove:
                if (type != t_auth_) s_.remove(target, type);
                break;
            case ReqOp::Destroy: s_.destroy(target); break;
            case ReqOp::Parent: ok = s_.set_parent(target, s_.alive(parent) ? parent : Id{}); break;
            case ReqOp::TakeAuthority: break;
            case ReqOp::Move: ok = false; break;
            }
        }
        w_.collect(Author{});
        st = ok ? Status::Applied : Status::Refused;
    }
    out_.begin(Msg::Result);
    out_.w.u64(fid);
    out_.w.u64(fid);
    out_.w.u8(uint8_t(st));
    out_.w.u64(applied_);
    out_.end();
}

// Answers to this device's requests settle them; answers to its stale writes, which it never asked about, become events.
void Client::on_result(Reader& r) {
    uint64_t first = r.u64(), last = r.u64();
    Status st = Status(r.u8());
    uint64_t step = r.u64();
    Id target = r.id();
    TypeId type = r.u32();
    ReqOp op = ReqOp(r.u8());
    if (r.failed()) return;
    if (!(last & kStaleWrite)) return w_.settle(first, last, st, step);
    WriteResult ev;
    ev.step = step;
    ev.type = type == kNoType ? kNoType : s_.from_wire(type);
    ev.op = op;
    ev.status = st;
    w_.emit(target, ev);
}

void Client::on_summary(Reader& r) {
    refresh(held_sums_, held_dirty_, false);
    for (uint32_t g = 0; g < kGroups; ++g) {
        uint64_t theirs = r.u64(), mine = 0;
        for (uint32_t k = 0; k < 256; ++k) mine += held_sums_[g * 256 + k];
        if (theirs == mine) continue;
        chatter_.begin(Msg::WantGroup);
        chatter_.w.u32(g);
        chatter_.end();
    }
}

void Client::on_group_hashes(Reader& r) {
    uint32_t g = r.u32();
    if (g >= kGroups) return;
    refresh(held_sums_, held_dirty_, false);
    std::vector<uint32_t> want;
    for (uint32_t k = 0; k < 256; ++k)
        if (r.u64() != held_sums_[g * 256 + k]) want.push_back(g * 256 + k);
    if (want.empty()) return;
    chatter_.begin(Msg::WantBuckets);
    chatter_.w.u32(uint32_t(want.size()));
    for (uint32_t b : want) chatter_.w.u32(b);
    chatter_.end();
}

void Client::on_bucket_data(Reader& r) {
    uint32_t b = r.u32(), n = r.u32();
    if (b >= kBuckets) return;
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
        if (owner_of(id) != s_.device && !anchors_.has(id) && std::find(got.begin(), got.end(), id) == got.end()) stale.push_back(id);
    });
    for (Id id : stale) s_.kids(id).empty() ? drop(id) : strip_to_placement(id);
    w_.collect(kFromNode);
    w_.set_author(Author{});
}

void Client::on_want_group(Reader& r) {
    uint32_t g = r.u32() % kGroups;
    refresh(owned_sums_, owned_dirty_, true);
    chatter_.begin(Msg::GroupHashes);
    chatter_.w.u32(g);
    for (uint32_t k = 0; k < 256; ++k) chatter_.w.u64(owned_sums_[g * 256 + k]);
    chatter_.end();
}

void Client::on_want_buckets(Reader& r) {
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        uint32_t b = r.u32() % kBuckets;
        std::vector<Id> ids;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) == s_.device) ids.push_back(id);
        });
        chatter_.begin(Msg::BucketData);
        chatter_.w.u32(b);
        chatter_.w.u32(uint32_t(ids.size()));
        for (Id id : ids) encode_element(w_, id, Id{}, chatter_.w);
        chatter_.end();
    }
}

void Client::on_blob(Reader& r) {
    Hash128 h{r.u64(), r.u64()};
    auto [data, size] = r.bytes();
    if (!r.failed() && content_hash(data, size) == h) w_.payloads().put(data, size, applied_);
    wanted_.erase(h);
}

// Wants the node could not answer yet are asked again on later summaries.
void Client::retry_wants() {
    uint32_t wait = uint32_t(std::max(1.0f, timing_.steps_per_second));
    for (auto it = wanted_.begin(); it != wanted_.end();) {
        if (w_.payloads().get(it->first)) {
            it = wanted_.erase(it);
            continue;
        }
        if (steps_ - it->second >= wait) {
            it->second = steps_;
            chatter_.begin(Msg::BlobWant);
            chatter_.w.u64(it->first.lo);
            chatter_.w.u64(it->first.hi);
            chatter_.end();
        }
        ++it;
    }
}

void Client::on_resend(Reader& r) {
    Id id = r.id();
    if (!owns(id)) return;
    out_.begin(Msg::Create);
    encode_element(w_, id, Id{}, out_.w);
    out_.end();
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
    if (kind == Msg::Hide) return apply_hide(r);
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id();
        confirmed_.set(id, true);
        anchors_.set(id, false);
        if (s_.alive(id) && owner_of(id) == s_.device && incoming_owner(r) == s_.device) {
            skip_element(r);
            return;
        }
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
        if (const Authority* a = t_auth_ != kNoType ? static_cast<const Authority*>(s_.get(id, t_auth_)) : nullptr) moved_[id.v] = *a;
        return;
    }
    Id id = r.id();
    if (!s_.alive(id)) return;
    if (kind == Msg::Destroy) {
        s_.destroy(id);
        moved_.erase(id.v);
        anchors_.set(id, false);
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
    if (t != t_auth_) return;
    Authority a;
    std::memcpy(&a, data, sizeof(a));
    moved_[id.v] = a;
    if (a.device != s_.device) forget_pending(id);
}

// A hide never deletes here: the element goes, or stays as a placement while this iPad's own elements sit under it.
void Client::apply_hide(Reader& r) {
    bool keep = r.u8();
    Reader peek = r;
    Id id = peek.id();
    confirmed_.set(id, true);
    bool parent_of_held = s_.alive(id) && !s_.kids(id).empty();
    if (keep) {
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
    } else {
        skip_element(r);
    }
    if (!keep && !parent_of_held) return drop(id);
    if (!keep) strip_to_placement(id);
    anchors_.set(id, true);
}

// Only ever called for an element with no children here, so nothing is orphaned.
void Client::drop(Id id) {
    if (s_.alive(id)) s_.destroy(id);
    moved_.erase(id.v);
    anchors_.set(id, false);
}

void Client::strip_to_placement(Id id) {
    std::vector<TypeId> extra;
    each_component(w_, id, Id{}, [&](TypeId t, const void*, size_t) {
        if (t != t_place_) extra.push_back(t);
    });
    for (TypeId t : extra) s_.remove(id, t);
    anchors_.set(id, true);
}

// Writes queued for an element this iPad no longer owns are dropped; the new owner decides from here.
void Client::forget_pending(Id id) {
    auto of = [&](const auto& p) { return p.first == id; };
    deferred_.erase(std::remove_if(deferred_.begin(), deferred_.end(), of), deferred_.end());
    live_pending_.erase(std::remove_if(live_pending_.begin(), live_pending_.end(), of), live_pending_.end());
}

// Live if the element is presence, or its LiveSync covers this component.
bool Client::live(Id id, TypeId t, float& precision) {
    precision = 0;
    if (t_tr_ != kNoType && s_.has(id, t_tr_)) return true;
    const LiveSync* ls = t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr;
    if (!ls || !live_type(s_, lists_.get(w_, ls->types), t)) return false;
    precision = ls->precision;
    return true;
}

// A payload goes out ahead of the write that refers to it, so the node never holds a dangling hash.
void Client::upload(const TypeInfo& t, const void* value) {
    for_each_hash_in(t, value, [&](Hash128 h) {
        if (uploaded_.count(h)) return;
        const auto* data = w_.payloads().get(h);
        if (!data || data->empty()) return;
        out_.begin(Msg::Blob);
        out_.w.u64(h.lo);
        out_.w.u64(h.hi);
        out_.w.bytes(data->data(), data->size());
        out_.end();
        uploaded_.insert(h);
    });
}

void Client::upload(Id id, TypeId t) {
    if (const void* v = s_.get(id, t)) upload(s_.type(t), v);
}

void Client::send_set(Id id, TypeId t, float precision) {
    const void* v = s_.get(id, t);
    if (!v) return;
    upload(id, t);
    uint32_t size = s_.meta[t].size;
    if (precision > 0 && size) {
        scratch_.clear();
        scratch_.raw(v, size);
        round_floats(s_.type(t), scratch_.buf().data(), precision);
        v = scratch_.buf().data();
    }
    out_.begin(Msg::Set);
    out_.w.id(id);
    out_.w.u32(s_.to_wire(t));
    out_.w.u32(number_of(id));
    out_.w.bytes(v, size);
    out_.end();
}

// Every write made to an element goes out before the Release that hands it over, in the same batch.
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
    for (auto [id, number] : releases_) {
        if (!owns(id) || number_of(id) != number) continue;
        out_.begin(Msg::Release);
        out_.w.id(id);
        out_.w.u32(number);
        out_.w.u64(seq_ + 1);
        out_.end();
    }
    releases_.clear();
}

// Requests code made for elements this iPad does not own, each with its id, so its answer finds it.
void Client::send_requests() {
    for (Request& q : w_.take_requests()) {
        if (q.op == ReqOp::Set && q.type < s_.meta.n && !q.value.empty()) upload(s_.type(q.type), q.value.data());
        out_.begin(Msg::Request);
        out_.w.u64(q.id);
        out_.w.u16(s_.device);
        out_.w.u8(uint8_t(q.op));
        out_.w.id(q.target);
        out_.w.u32(q.type == kNoType ? kNoType : s_.to_wire(q.type));
        out_.w.id(q.parent);
        out_.w.u32(q.number);
        out_.w.u16(q.device);
        out_.w.bytes(q.value.data(), q.value.size());
        out_.end();
    }
}

void Client::write_owned_ops(std::span<const LoggedOp> ops, std::vector<std::pair<Id, TypeId>>& sent) {
    uint16_t me = s_.device;
    structural_.clear();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        Id id = op.id;
        if (lo.author.device != me) continue;
        structural_.add(s_, op);
        bool alive = s_.alive(id);
        if (op.op != Op::Destroy && op.op != Op::Create && owner_of(id) != me) continue;
        switch (op.op) {
        case Op::Create:
            if (!alive) break;
            each_component(w_, id, Id{}, [&](TypeId t, const void*, size_t) { upload(id, t); });
            out_.begin(Msg::Create);
            encode_element(w_, id, Id{}, out_.w);
            out_.end();
            break;
        case Op::Destroy:
            if (owner_of(id) == me) {
                out_.begin(Msg::Destroy);
                out_.w.id(id);
                out_.w.u32(number_of(id));
                out_.end();
            }
            moved_.erase(id.v);
            live_due_.erase(id.v);
            break;
        case Op::Parent:
            if (!alive) break;
            out_.begin(Msg::Parent);
            out_.w.id(id);
            out_.w.u32(number_of(id));
            out_.w.id(s_.parent(id));
            out_.end();
            break;
        case Op::Add:
        case Op::Remove:
            if (!alive || !synced(s_, op.type) || op.type == t_auth_) break;
            if (op.op == Op::Add) {
                if (!s_.get(id, op.type)) break;
                sent.push_back({id, op.type});
                send_set(id, op.type);
                break;
            }
            out_.begin(Msg::Remove);
            out_.w.id(id);
            out_.w.u32(s_.to_wire(op.type));
            out_.w.u32(number_of(id));
            out_.end();
            break;
        }
    }
}

void Client::queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent) {
    uint16_t me = s_.device;
    for (const Change& c : changes) {
        if (c.author.device != me || !s_.alive(c.id) || !synced(s_, c.type) || c.type == t_auth_ || owner_of(c.id) != me) continue;
        std::pair<Id, TypeId> k{c.id, c.type};
        if (std::find(sent.begin(), sent.end(), k) != sent.end()) continue;
        float precision;
        bool is_live = live(c.id, c.type, precision);
        if (structural_.covers(s_, c.id)) send_set(c.id, c.type, is_live ? precision : 0);
        else (is_live ? live_pending_ : deferred_).push_back(k);
    }
}

void Client::send_sets(std::vector<std::pair<Id, TypeId>>& list, bool rate_limited) {
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first.v != b.first.v ? a.first.v < b.first.v : a.second < b.second; });
    list.erase(std::unique(list.begin(), list.end()), list.end());
    std::vector<std::pair<Id, TypeId>> later;
    Id cur;
    bool due_now = true;
    for (auto [id, t] : list) {
        if (!owns(id)) continue;
        float precision = 0;
        bool is_live = live(id, t, precision);
        if (rate_limited && is_live && id != cur) {
            cur = id;
            uint64_t& due = live_due_[id.v];
            due_now = due <= steps_;
            if (due_now) {
                const LiveSync* ls = t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr;
                float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : 1e9f;
                due = steps_ + uint64_t(timing_.steps_per_second / hz);
            }
        }
        if (rate_limited && is_live && !due_now) later.push_back({id, t});
        else send_set(id, t, is_live ? precision : 0);
    }
    list.swap(later);
}

void Client::send_summary() {
    refresh(owned_sums_, owned_dirty_, true);
    chatter_.begin(Msg::Summary);
    for (uint32_t g = 0; g < kGroups; ++g) {
        uint64_t sum = 0;
        for (uint32_t k = 0; k < 256; ++k) sum += owned_sums_[g * 256 + k];
        chatter_.w.u64(sum);
    }
    chatter_.end();
}

void Client::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Create) index_.add(lo.op.id);
        mark_dirty(lo.op.id);
    }
    for (const Change& c : changes) mark_dirty(c.id);
    std::vector<std::pair<Id, TypeId>> sent;
    write_owned_ops(ops, sent);
    queue_owned_changes(changes, sent);
    send_requests();
    ++steps_;
    bool tick = steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    bool summary = tick && ++ticks_ % std::max<uint32_t>(1, timing_.summary_every) == 0;
    send_sets(live_pending_, !summary);
    if (tick) send_sets(deferred_, false);
    send_releases();
    seal_batch();
    if (summary && joined_) {
        send_summary();
        retry_wants();
        w_.payloads().sweep(w_.step_number(), payload_grace);
    }
    send_chatter();
    persist_offline();
}

// The session and unsent batches from the last run, so a relaunched iPad continues where it stopped.
void Client::restore() {
    if (storage_.empty()) return;
    ::mkdir(storage_.c_str(), 0755);
    std::vector<std::byte> meta;
    if (read_all(storage_ + "/client.meta", meta)) {
        Reader r(meta);
        if (r.u32() == kMetaMagic) {
            uint16_t device = r.u16();
            uint64_t run = r.u64(), board = r.u64(), applied = r.u64(), seq = r.u64();
            Id viewer = r.id();
            uint64_t next_request = r.u64();
            if (!r.failed()) {
                s_.device = device;
                run_ = run;
                board_ = board;
                set_applied(applied);
                seq_ = seq;
                viewer_ = viewer;
                w_.resume_requests(next_request);
            }
        }
    }
    std::vector<std::byte> outbox;
    if (!read_all(storage_ + "/outbox", outbox)) return;
    Reader r(outbox);
    while (r.left() >= 12) {
        uint64_t seq = r.u64();
        uint32_t n = r.u32();
        if (r.failed() || r.left() < n) break;
        const std::byte* p = r.raw(n);
        unacked_.push_back(Batch{seq, std::vector<std::byte>(p, p + n)});
    }
    file_fresh_ = true;
}

void Client::save_meta() {
    if (storage_.empty()) return;
    Writer w;
    w.u32(kMetaMagic);
    w.u16(s_.device);
    w.u64(run_);
    w.u64(board_);
    w.u64(applied_);
    w.u64(seq_);
    w.id(viewer_);
    w.u64(w_.next_request());
    write_atomic(storage_ + "/client.meta", w.buf());
}

// While not joined, every batch reaches the disk before the step ends.
void Client::persist_offline() {
    if (storage_.empty() || joined_ || unacked_.empty()) return;
    Writer w;
    std::string path = storage_ + "/outbox";
    if (!file_fresh_) {
        for (const Batch& b : unacked_) write_batch(w, b.seq, b.body);
        file_fresh_ = write_atomic(path, w.buf());
    } else if (persisted_ < unacked_.size()) {
        for (size_t i = persisted_; i < unacked_.size(); ++i) write_batch(w, unacked_[i].seq, unacked_[i].body);
        file_fresh_ = append(path, w.buf());
    }
    persisted_ = unacked_.size();
    save_meta();
}

} // namespace dv::sync
