#include "davinci/sync_client.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace dv::sync {

namespace {

constexpr Author kFromNode{kNodeDevice, 0};
constexpr uint32_t kSessionMagic = 0x44565333;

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

bool write_atomic(const std::string& path, const std::vector<std::byte>& data) {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const std::byte* p = data.data();
    size_t n = data.size();
    bool ok = true;
    while (n && ok) {
        ssize_t put = ::write(fd, p, n);
        ok = put > 0;
        if (ok) {
            p += put;
            n -= size_t(put);
        }
    }
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    return ok && ::rename(tmp.c_str(), path.c_str()) == 0;
}

} // namespace

// Writes the session file off the step thread; a newer state replaces one not written yet.
struct Client::Disk {
    std::string path;
    std::mutex m;
    std::condition_variable work, idle;
    std::vector<std::byte> next;
    uint64_t next_mark = 0, written_mark = 0;
    bool has_next = false, busy = false, stop = false;
    std::thread thread;

    explicit Disk(std::string p) : path(std::move(p)) {
        thread = std::thread([this] { loop(); });
    }
    ~Disk() {
        {
            std::lock_guard<std::mutex> g(m);
            stop = true;
            work.notify_all();
        }
        thread.join();
    }
    // mark is what the state acknowledges once on disk: the node messages it has applied.
    void post(std::vector<std::byte> bytes, uint64_t mark) {
        std::lock_guard<std::mutex> g(m);
        next = std::move(bytes);
        next_mark = mark;
        has_next = true;
        work.notify_all();
    }
    uint64_t written() {
        std::lock_guard<std::mutex> g(m);
        return written_mark;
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
            uint64_t mark = next_mark;
            has_next = false;
            busy = true;
            g.unlock();
            bool ok = write_atomic(path, bytes);
            g.lock();
            busy = false;
            if (ok) written_mark = std::max(written_mark, mark);
            idle.notify_all();
        }
    }
};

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

void Client::flush_storage() {
    if (disk_) disk_->flush();
}

// Asked again after a reconnect, resuming from the bytes already here.
void Client::want(Hash128 h) {
    if (!h || w_.payloads().get(h) || !wanted_.emplace(h, steps_).second) return;
    if (joined_ && online()) ask(h);
}

void Client::ask(Hash128 h) {
    Hash128 base;
    uint64_t offset = downloads_.have(h, base);
    if (!offset) {
        Hash128 prev = w_.payloads().previous(h);
        base = w_.payloads().has(prev) ? prev : Hash128{};
    }
    write_want(lanes_.out, h, base, offset);
}

void Client::disconnect() {
    if (link_) link_->close();
    closed_ = true;
    joined_ = false;
    live_q_.clear();
}

void Client::connect(std::unique_ptr<Link> link) {
    if (link_) link_->close();
    link_ = std::move(link);
    closed_ = false;
    refused_ = false;
    joined_ = false;
    in_.clear();
    pending_.clear();
    lanes_.clear();
    live_q_.clear();
    in_step_ = false;
    sent_through_ = msgs_sent_ = 0;
    lanes_.out.begin(Msg::Hello);
    lanes_.out.w.u16(kProtocol);
    lanes_.out.w.u64(key_);
    lanes_.out.w.u64(run_);
    lanes_.out.w.u64(through_);
    node_msgs_acked_ = disk_ ? std::min(node_msgs_, disk_->written()) : node_msgs_;
    lanes_.out.w.u32(capabilities);
    lanes_.out.w.u64(node_msgs_acked_);
    lanes_.out.w.u64(wired_types_);
    lanes_.out.end();
    if (!lanes_.flush(*link_, timing_.bulk_budget)) closed_ = true;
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

void Client::step_begin() {
    if (!link_) return;
    if (!link_->up() && !closed_) disconnect();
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
    case Msg::Live: return on_live(r);
    case Msg::Reliable: return on_reliable(r);
    case Msg::Ack: return on_ack(r);
    case Msg::Summary: return on_summary(r);
    case Msg::GroupHashes: return on_group_hashes(r);
    case Msg::BucketData: return on_bucket_data(r);
    case Msg::WantGroup: return on_want_group(r);
    case Msg::WantBuckets: return on_want_buckets(r);
    case Msg::BlobWant: return on_blob_want(r);
    case Msg::BlobChunk: return on_blob_chunk(r);
    case Msg::Resend: return on_resend(r);
    default: return;
    }
}

// The node says what it has applied of this device's batches and messages; numbering continues after that.
void Client::on_welcome(Reader& r) {
    uint16_t device = r.u16();
    uint64_t run = r.u64();
    board_ = r.u64();
    set_applied(r.u64());
    viewer_ = r.id();
    catch_up_ = r.u8() != 0;
    uint64_t next = r.u64(), batches = r.u64(), msgs = r.u64(), epoch = r.u64();
    node_applied_ = r.u64();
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
    epoch_ = epoch;
    batches_.ack(batches);
    batches_.resume(batches);
    msgs_.ack(msgs);
    msgs_.resume(msgs);
    confirmed_.clear();
    persist_dirty_ = true;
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
    wired_types_ = std::max<uint64_t>(wired_types_, uint64_t(wire) + 1);
    if (d.name == "dv::Authority") t_auth_ = got;
    if (d.name == "dv::LiveSync") t_live_ = got;
    if (d.name == "dv::Transient") t_tr_ = got;
    if (d.name == "dv::Placement") t_place_ = got;
    if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_owned(prev, got))
        w_.report("sync: this device's values of %s could not be converted to the board's new layout", d.name.c_str());
    types_changed_ = true;
}

// A node step applies whole; it also says the step through which this device now has every change.
void Client::on_step_end(Reader& r) {
    uint64_t label = r.u64(), through = r.u64();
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
    if (!r.failed()) through_ = through;
}

// The board step library logic runs on, here the node step this iPad last applied.
void Client::set_applied(uint64_t step) {
    applied_ = step;
    w_.set_board_step(step);
}

// Others' elements a snapshot left out are gone; after a node restart all this iPad owns goes up; then the outbox goes.
void Client::on_joined(Reader& r) {
    set_applied(r.u64());
    joined_ = true;
    if (!catch_up_) {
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
    }
    if (fresh_run_)
        for (uint32_t ti = 1; ti < s_.tables.n; ++ti)
            for (uint32_t row = 0; row < s_.tables[ti].rows; ++row) {
                Id id = s_.tables[ti].ids[row];
                if (owner_of(id) != s_.device || id == viewer_) continue;
                batch_.begin(Msg::Create);
                encode_element(w_, id, Id{}, batch_.w);
                batch_.end();
                each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { offer_payloads(s_.type(t), v); });
            }
    batches_.merge_after(node_applied_);
    sent_through_ = node_applied_;
    seal_batch();
    transmit();
    std::vector<Hash128> owed(to_push_.begin(), to_push_.end());
    to_push_.clear();
    for (Hash128 h : owed) push(h);
    for (auto& [h, asked] : wanted_) {
        asked = steps_;
        ask(h);
    }
    w_.emit(viewer_, BoardJoined{applied_});
}

// A numbered message from the node, applied once however often it arrives.
void Client::on_reliable(Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64();
    Msg kind = Msg(r.u8());
    if (r.failed() || epoch != epoch_ || seq <= node_msgs_) return;
    node_msgs_ = seq;
    persist_dirty_ = true;
    switch (kind) {
    case Msg::Request: return on_request(r);
    case Msg::Result: return on_result(r);
    case Msg::MoveAsk: {
        Id id = r.id();
        r.u16();
        uint32_t number = r.u32();
        if (!r.failed()) releases_.push_back({id, number});
        return;
    }
    default: return;
    }
}

// The node has these batches and messages on disk; they leave the outbox.
void Client::on_ack(Reader& r) {
    uint64_t batches = r.u64(), msgs = r.u64();
    if (r.failed()) return;
    batches_.ack(batches);
    msgs_.ack(msgs);
    persist_dirty_ = true;
}

// Latest values between steps; one older than what the element already holds is dropped.
void Client::on_live(Reader& r) {
    r.u64();
    uint64_t tag = r.u64();
    Id id = r.id();
    r.u32();
    uint32_t n = r.u32();
    if (r.failed() || !s_.alive(id) || owner_of(id) == s_.device || anchors_.has(id)) return;
    uint64_t& last = live_tags_[id.v];
    if (tag < last) return;
    last = tag;
    mark_dirty(id);
    std::vector<std::byte> value, buf;
    w_.set_author(kFromNode);
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId t = s_.from_wire(r.u32());
        if (t >= s_.meta.n) {
            r.bytes();
            continue;
        }
        if (!unpack_value(r, s_.meta[t].size, value)) continue;
        const void* v = value.data();
        TypeId to = upgrade(s_, t, v, buf);
        if (to == kNoType) continue;
        if (to != t) s_.remove(id, t);
        s_.add(id, to, s_.meta[to].size ? v : nullptr);
    }
    w_.collect(kFromNode);
    w_.set_author(Author{});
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
    Writer body;
    body.u64(fid);
    body.u64(fid);
    body.u8(uint8_t(st));
    body.u64(applied_);
    message(Msg::Result, body);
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
        lanes_.out.begin(Msg::WantGroup);
        lanes_.out.w.u32(g);
        lanes_.out.end();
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
    repairs_ += want.size();
    lanes_.out.begin(Msg::WantBuckets);
    lanes_.out.w.u32(uint32_t(want.size()));
    for (uint32_t b : want) lanes_.out.w.u32(b);
    lanes_.out.end();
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
    held_dirty_[b] = 1;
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
    lanes_.out.begin(Msg::GroupHashes);
    lanes_.out.w.u32(g);
    for (uint32_t k = 0; k < 256; ++k) lanes_.out.w.u64(owned_sums_[g * 256 + k]);
    lanes_.out.end();
}

void Client::on_want_buckets(Reader& r) {
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        uint32_t b = r.u32() % kBuckets;
        std::vector<Id> ids;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) == s_.device) ids.push_back(id);
        });
        lanes_.out.begin(Msg::BucketData);
        lanes_.out.w.u32(b);
        lanes_.out.w.u32(uint32_t(ids.size()));
        for (Id id : ids) encode_element(w_, id, Id{}, lanes_.out.w);
        lanes_.out.end();
    }
}

// The node asks for a payload this device announced, from where an interrupted transfer stopped.
void Client::on_blob_want(Reader& r) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t offset = r.u64();
    auto data = r.failed() || !w_.payloads().fetch(h, applied_) ? nullptr : w_.payloads().share(h);
    if (!data) return;
    size_t skip = 0;
    if (base) {
        const auto* b = w_.payloads().get(base);
        if (b && b->size() <= data->size() && std::equal(b->begin(), b->end(), data->begin())) skip = b->size();
        else base = {}, offset = 0;
    }
    lanes_.transfer(h, std::move(data), base, skip, offset);
    known_by_node_.insert(h);
}

void Client::on_blob_chunk(Reader& r) {
    Hash128 done;
    if (!downloads_.add(r, w_.payloads(), applied_, done)) return;
    wanted_.erase(done);
    known_by_node_.insert(done);
}

// Wants the node could not answer yet are asked again after a second without progress.
void Client::retry_wants() {
    uint64_t wait = uint64_t(std::max(1.0f, timing_.steps_per_second));
    for (auto it = wanted_.begin(); it != wanted_.end();) {
        if (w_.payloads().get(it->first)) {
            it = wanted_.erase(it);
            continue;
        }
        Hash128 base;
        if (steps_ - it->second >= wait && !downloads_.have(it->first, base)) {
            it->second = steps_;
            ask(it->first);
        }
        ++it;
    }
}

void Client::on_resend(Reader& r) {
    Id id = r.id();
    if (!owns(id)) return;
    batch_.begin(Msg::Create);
    encode_element(w_, id, Id{}, batch_.w);
    batch_.end();
}

// The owner named inside an encoded element: its Authority component, else the device that created it.
uint16_t Client::incoming_owner(Reader peek) const {
    Id id = peek.id();
    peek.id();
    uint32_t n = peek.u32();
    std::vector<std::byte> value;
    for (uint32_t i = 0; i < n && !peek.failed(); ++i) {
        TypeId t = s_.from_wire(peek.u32());
        if (t == t_auth_ && unpack_value(peek, sizeof(Authority), value)) {
            Authority a;
            std::memcpy(&a, value.data(), sizeof(a));
            return a.device;
        }
        if (t != t_auth_) peek.bytes();
    }
    return id.device();
}

// A node copy of an element this iPad owns is applied only when it names another owner.
void Client::apply_remote(Msg kind, Reader& r) {
    if (kind == Msg::Hide) return apply_hide(r);
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id();
        mark_dirty(id);
        confirmed_.set(id, true);
        anchors_.set(id, false);
        if (s_.alive(id) && owner_of(id) == s_.device && incoming_owner(r) == s_.device) {
            skip_element(r);
            return;
        }
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
        if (auto tag = live_tags_.find(id.v); tag != live_tags_.end()) tag->second = applied_;
        if (const Authority* a = t_auth_ != kNoType ? static_cast<const Authority*>(s_.get(id, t_auth_)) : nullptr) moved_[id.v] = *a;
        return;
    }
    Id id = r.id();
    if (!s_.alive(id)) return;
    mark_dirty(id);
    if (kind == Msg::Destroy) {
        s_.destroy(id);
        moved_.erase(id.v);
        live_tags_.erase(id.v);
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
    std::vector<std::byte> value;
    if (!unpack_value(r, s_.meta[t].size, value)) return;
    const void* data = value.data();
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
    if (auto tag = live_tags_.find(id.v); tag != live_tags_.end()) tag->second = applied_;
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
    mark_dirty(id);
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
    live_tags_.erase(id.v);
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
    state_q_.forget(id);
    live_q_.forget(id);
    lanes_.drop_live(id);
}

// Live when the element is presence, or code gave it a LiveSync policy.
const LiveSync* Client::live_policy(Id id) {
    if (const LiveSync* ls = t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr) return ls;
    static const LiveSync presence{};
    return t_tr_ != kNoType && s_.has(id, t_tr_) ? &presence : nullptr;
}

uint64_t Client::live_gap(Id id) {
    const LiveSync* ls = live_policy(id);
    float hz = ls && ls->rate_hz > 0 ? ls->rate_hz : timing_.steps_per_second;
    return std::max<uint64_t>(1, uint64_t(timing_.steps_per_second / hz));
}

// A payload the node cannot have yet goes along unasked, as the part after one it has when that is a prefix.
void Client::offer_payloads(const TypeInfo& t, const void* value) {
    for_each_hash_in(t, value, [&](Hash128 h) {
        if (known_by_node_.count(h)) return;
        if (joined_ && online()) push(h);
        else to_push_.insert(h);
    });
}

void Client::push(Hash128 h) {
    auto data = w_.payloads().fetch(h, applied_) ? w_.payloads().share(h) : nullptr;
    if (!data || known_by_node_.count(h)) return;
    Hash128 base = w_.payloads().previous(h);
    const auto* b = known_by_node_.count(base) ? w_.payloads().get(base) : nullptr;
    size_t skip = b && b->size() <= data->size() && std::equal(b->begin(), b->end(), data->begin()) ? b->size() : 0;
    lanes_.transfer(h, std::move(data), skip ? base : Hash128{}, skip, 0);
    known_by_node_.insert(h);
}

size_t Client::write_set(Id id, TypeId t) {
    const void* v = s_.get(id, t);
    if (!v) return 0;
    offer_payloads(s_.type(t), v);
    size_t at = batch_.w.size();
    batch_.begin(Msg::Set);
    batch_.w.id(id);
    batch_.w.u32(s_.to_wire(t));
    batch_.w.u32(number_of(id));
    pack_value(batch_.w, v, s_.meta[t].size);
    batch_.end();
    return batch_.w.size() - at;
}

size_t Client::write_values(Id id, const std::vector<TypeId>& types) {
    if (!owns(id)) return 0;
    size_t bytes = 0;
    for (TypeId t : types) bytes += write_set(id, t);
    live_q_.forget(id);
    lanes_.drop_live(id);
    return bytes;
}

// One live frame per element with all its queued changes, tagged with the newest batch number.
size_t Client::send_live(Id id, const std::vector<TypeId>& types) {
    const LiveSync* ls = live_policy(id);
    if (!ls || !owns(id)) return 0;
    const std::vector<uint64_t>* listed = t_tr_ != kNoType && s_.has(id, t_tr_) ? nullptr : lists_.get(w_, ls->types);
    if (std::none_of(types.begin(), types.end(), [&](TypeId t) { return live_type(s_, listed, t); })) return 0;
    FrameWriter f;
    f.begin(Msg::Live);
    f.w.u64(epoch_);
    f.w.u64(batches_.last());
    f.w.id(id);
    f.w.u32(number_of(id));
    size_t count_at = f.w.size();
    f.w.u32(0);
    uint32_t n = 0;
    std::vector<std::byte> rounded;
    for (TypeId t : types) {
        const void* v = s_.get(id, t);
        if (!v) continue;
        offer_payloads(s_.type(t), v);
        size_t size = s_.meta[t].size;
        if (ls->precision > 0 && size && live_type(s_, listed, t)) {
            rounded.assign(static_cast<const std::byte*>(v), static_cast<const std::byte*>(v) + size);
            round_floats(s_.type(t), rounded.data(), ls->precision);
            v = rounded.data();
        }
        f.w.u32(s_.to_wire(t));
        pack_value(f.w, v, size);
        ++n;
    }
    f.w.patch_u32(count_at, n);
    f.end();
    lanes_.live(id, f.w.buf().data(), f.w.size());
    return f.w.size();
}

// A numbered message, kept until the node has it on disk.
void Client::message(Msg kind, const Writer& body) {
    msgs_.add(kind, body.buf().data(), body.size());
    persist_dirty_ = true;
}

// An element handed over: its waiting writes go into this step's batch, and the Release names that batch.
void Client::send_releases() {
    if (releases_.empty() || !joined_ || !online()) return;
    for (auto [id, number] : releases_)
        if (owns(id) && number_of(id) == number) write_values(id, state_q_.take(id, steps_));
    seal_batch();
    for (auto [id, number] : releases_) {
        if (!owns(id) || number_of(id) != number) continue;
        Writer body;
        body.id(id);
        body.u32(number);
        body.u64(batches_.last());
        message(Msg::Release, body);
    }
    releases_.clear();
}

// Requests code made for elements this iPad does not own, each with its id, so its answer finds it.
void Client::send_requests() {
    for (Request& q : w_.take_requests()) {
        if (q.op == ReqOp::Set && q.type < s_.meta.n && q.value.size() == s_.meta[q.type].size) offer_payloads(s_.type(q.type), q.value.data());
        Writer body;
        body.u64(q.id);
        body.u16(s_.device);
        body.u8(uint8_t(q.op));
        body.id(q.target);
        body.u32(q.type == kNoType ? kNoType : s_.to_wire(q.type));
        body.id(q.parent);
        body.u32(q.number);
        body.u16(q.device);
        body.bytes(q.value.data(), q.value.size());
        message(Msg::Request, body);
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
            each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { offer_payloads(s_.type(t), v); });
            batch_.begin(Msg::Create);
            encode_element(w_, id, Id{}, batch_.w);
            batch_.end();
            break;
        case Op::Destroy:
            if (owner_of(id) == me) {
                batch_.begin(Msg::Destroy);
                batch_.w.id(id);
                batch_.w.u32(number_of(id));
                batch_.end();
            }
            moved_.erase(id.v);
            state_q_.forget(id);
            live_q_.forget(id);
            lanes_.drop_live(id);
            break;
        case Op::Parent:
            if (!alive) break;
            batch_.begin(Msg::Parent);
            batch_.w.id(id);
            batch_.w.u32(number_of(id));
            batch_.w.id(s_.parent(id));
            batch_.end();
            break;
        case Op::Add:
        case Op::Remove:
            if (!alive || !synced(s_, op.type) || op.type == t_auth_) break;
            if (op.op == Op::Add) {
                if (!s_.get(id, op.type)) break;
                sent.push_back({id, op.type});
                write_set(id, op.type);
                break;
            }
            batch_.begin(Msg::Remove);
            batch_.w.id(id);
            batch_.w.u32(s_.to_wire(op.type));
            batch_.w.u32(number_of(id));
            batch_.end();
            break;
        }
    }
}

// Values that ride with this step's structure go at once; the rest wait in the element's queue, live ones also go live.
void Client::queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent) {
    uint16_t me = s_.device;
    for (const Change& c : changes) {
        if (c.author.device != me || !s_.alive(c.id) || !synced(s_, c.type) || c.type == t_auth_ || owner_of(c.id) != me) continue;
        if (std::find(sent.begin(), sent.end(), std::pair<Id, TypeId>{c.id, c.type}) != sent.end()) continue;
        if (structural_.covers(s_, c.id)) {
            write_set(c.id, c.type);
            continue;
        }
        state_q_.mark(c.id, c.type, steps_);
        if (live_policy(c.id)) live_q_.mark(c.id, c.type, steps_);
    }
}

void Client::send_summary() {
    refresh(owned_sums_, owned_dirty_, true);
    lanes_.out.begin(Msg::Summary);
    for (uint32_t g = 0; g < kGroups; ++g) {
        uint64_t sum = 0;
        for (uint32_t k = 0; k < 256; ++k) sum += owned_sums_[g * 256 + k];
        lanes_.out.w.u64(sum);
    }
    lanes_.out.end();
}

// This step's writes become one batch, kept until the node has it on disk; offline, everything unsent is one batch.
void Client::seal_batch() {
    if (!batch_.w.size()) return;
    batches_.add(std::move(batch_.w.buf()));
    batch_.w.clear();
    persist_dirty_ = true;
    if (joined_ && online()) transmit();
    else batches_.merge_after(batches_.last());
}

// Batches this connection has not sent yet, then messages, each numbered when it first goes out.
void Client::transmit() {
    if (!joined_ || !online()) return;
    for (Batches::Batch& b : batches_.list()) {
        if (b.seq && b.seq <= sent_through_) continue;
        uint64_t seq = batches_.number(b);
        lanes_.out.begin(Msg::WriteBegin);
        lanes_.out.w.u64(epoch_);
        lanes_.out.w.u64(seq);
        lanes_.out.w.u64(applied_);
        lanes_.out.end();
        lanes_.out.w.raw(b.body.data(), b.body.size());
        lanes_.out.begin(Msg::WriteEnd);
        lanes_.out.end();
        sent_through_ = seq;
    }
    msgs_.each([&](uint64_t seq, Msg kind, const std::vector<std::byte>& body) {
        if (seq <= msgs_sent_) return;
        write_reliable(lanes_.out, epoch_, seq, kind, body.data(), body.size());
        msgs_sent_ = seq;
    });
}

// Node messages are acknowledged once what they did is on this device's disk, or at once without storage.
void Client::acknowledge_node() {
    uint64_t upto = disk_ ? std::min(node_msgs_, disk_->written()) : node_msgs_;
    if (upto <= node_msgs_acked_ || !joined_ || !online()) return;
    node_msgs_acked_ = upto;
    lanes_.out.begin(Msg::Ack);
    lanes_.out.w.u64(0);
    lanes_.out.w.u64(upto);
    lanes_.out.end();
}

void Client::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    ++steps_;
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Create) index_.add(lo.op.id);
        mark_dirty(lo.op.id);
    }
    for (const Change& c : changes) mark_dirty(c.id);
    std::vector<std::pair<Id, TypeId>> sent;
    write_owned_ops(ops, sent);
    queue_owned_changes(changes, sent);
    send_requests();
    bool connected = joined_ && online();
    uint64_t gap = connected ? std::max<uint32_t>(1, timing_.state_ticks) : 1;
    state_q_.flush(steps_, timing_.frame_budget, [&](Id) { return gap; }, [&](Id id, const std::vector<TypeId>& types) { return write_values(id, types); });
    send_releases();
    seal_batch();
    transmit();
    if (connected)
        live_q_.flush(steps_, timing_.frame_budget, [&](Id id) { return live_gap(id); }, [&](Id id, const std::vector<TypeId>& types) { return send_live(id, types); });
    uint64_t summary_every = uint64_t(std::max<uint32_t>(1, timing_.state_ticks)) * std::max<uint32_t>(1, timing_.summary_every);
    if (connected && steps_ % summary_every == 0) {
        send_summary();
        retry_wants();
        Payloads& pl = w_.payloads();
        pl.sweep(w_.step_number(), payload_grace);
        std::erase_if(known_by_node_, [&](Hash128 h) { return !pl.has(h) && !pl.refs(h); });
    }
    persist();
    acknowledge_node();
    if (link_ && !closed_ && !lanes_.flush(*link_, timing_.bulk_budget)) disconnect();
}

// The session file: who this device is, where it is in the node's steps, and everything not yet on the node's disk.
void Client::persist() {
    if (storage_.empty()) return;
    bool cursor_moved = through_ != persisted_through_ && steps_ % std::max<uint32_t>(1, timing_.state_ticks) == 0;
    if (!persist_dirty_ && !cursor_moved) return;
    persist_dirty_ = false;
    persisted_through_ = through_;
    Writer w;
    w.u32(kSessionMagic);
    w.u16(s_.device);
    w.u64(run_);
    w.u64(board_);
    w.u64(applied_);
    w.u64(through_);
    w.id(viewer_);
    w.u64(w_.next_request());
    w.u64(node_msgs_);
    w.u32(uint32_t(releases_.size()));
    for (auto [id, number] : releases_) {
        w.id(id);
        w.u32(number);
    }
    batches_.save(w);
    msgs_.save(w);
    disk_->post(std::move(w.buf()), node_msgs_);
}

// The session and unsent changes from the last run, so a relaunched iPad continues where it stopped.
void Client::restore() {
    if (storage_.empty()) return;
    ::mkdir(storage_.c_str(), 0755);
    std::string path = storage_ + "/session";
    disk_ = std::make_unique<Disk>(path);
    std::vector<std::byte> data;
    if (!read_all(path, data)) return;
    Reader r(data);
    if (r.u32() != kSessionMagic) return;
    uint16_t device = r.u16();
    uint64_t run = r.u64(), board = r.u64(), applied = r.u64(), through = r.u64();
    Id viewer = r.id();
    uint64_t next_request = r.u64(), node_msgs = r.u64();
    uint32_t n = r.u32();
    std::vector<std::pair<Id, uint32_t>> releases;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        Id id = r.id();
        releases.push_back({id, r.u32()});
    }
    Batches batches;
    MessageLog msgs;
    if (r.failed() || !batches.load(r) || !msgs.load(r)) {
        w_.report("sync: the session file in %s is damaged; this device rejoins from scratch", storage_.c_str());
        return;
    }
    s_.device = device;
    run_ = run;
    board_ = board;
    set_applied(applied);
    through_ = persisted_through_ = through;
    viewer_ = viewer;
    w_.resume_requests(next_request);
    node_msgs_ = node_msgs_acked_ = node_msgs;
    disk_->written_mark = node_msgs;
    releases_ = std::move(releases);
    batches_ = std::move(batches);
    msgs_ = std::move(msgs);
}

} // namespace dv::sync
