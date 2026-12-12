#include "davinci/sync_client.hpp"

#include "davinci/save.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace dv::sync {

namespace {

constexpr Author kFromNode{kNodeDevice, 0};
constexpr uint32_t kSessionMagic = 0x44565337;
constexpr size_t kReadChunk = size_t(64) << 10;

size_t input_batch_budget(const Timing& timing) {
    return std::max(kHeaderBytes + size_t(1), std::min(timing.input_budget, kInputBatchMax));
}

size_t input_batch_limit(const Timing& timing) { return std::max(input_batch_budget(timing), sizeof(input::Input) * 4); }

bool is_state_op(Msg kind) {
    return kind == Msg::Create || kind == Msg::Destroy || kind == Msg::Parent || kind == Msg::Set || kind == Msg::Remove || kind == Msg::Hide ||
           kind == Msg::Revert;
}

bool read_all(const std::string& path, std::vector<std::byte>& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::byte buf[kReadChunk];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) out.insert(out.end(), buf, buf + n);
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

TypeId bound(TypeId t) { return unbound(t) ? kNoType : t; }

} // namespace

// Writes the session file off the step thread, a newer state replacing one not yet written.
struct Client::Disk {
    std::string path;
    std::mutex m;
    std::condition_variable work, idle;
    std::vector<std::byte> next;
    uint64_t next_mark = 0, written_mark = 0;
    bool has_next = false, busy = false, stop = false;
    int error = 0;
    std::thread thread;

    // mark is what a written state lets this device acknowledge: the node messages it holds.
    Disk(std::string p, uint64_t written) : path(std::move(p)), written_mark(written) {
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
    // The latest write's error, or 0.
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
            uint64_t mark = next_mark;
            has_next = false;
            busy = true;
            g.unlock();
            int err = write_atomic(path, bytes);
            g.lock();
            busy = false;
            error = err;
            if (!err) written_mark = std::max(written_mark, mark);
            idle.notify_all();
        }
    }
};

Client::Client(World& w, uint64_t device_key, Timing timing, std::string storage)
    : w_(w), s_(w.store()), key_(device_key), timing_(timing), storage_(std::move(storage)) {
    w_.follow_registry(true);
    s_.wire_mapped = true;
    each_element(s_, [&](Id id) { index_.add(id); });
    bind_types();
    restore();
    hook_begin_ = w_.on_step_begin([this](World&) { step_begin(); });
    // A payload not in memory comes from this device's own store, else from the node.
    local_backing_ = std::move(w_.payloads().backing);
    w_.payloads().local = local_backing_;
    w_.payloads().backing = [this](Hash128 h, std::vector<std::byte>& out) {
        if (local_backing_ && local_backing_(h, out)) return true;
        want(h);
        return false;
    };
    hook_publish_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
}

Client::~Client() {
    w_.payloads().backing = std::move(local_backing_);
    w_.payloads().local = w_.payloads().backing;
    w_.remove_hook(hook_begin_);
    w_.remove_hook(hook_publish_);
    if (wire_.link) wire_.link->close();
}

void Client::flush_storage() {
    if (disk_) disk_->flush();
}

// Framework types as this world bound them from the registry.
void Client::bind_types() {
    t_auth_ = bound(w_.type<Authority>());
    t_live_ = bound(w_.type<LiveSync>());
    t_place_ = bound(w_.type<Placement>());
}

// Asks now, even for a payload only expected so far.
void Client::want(Hash128 h) {
    if (!h || w_.payloads().get(h) || !payloads_.wanted.emplace(h, Asked{now(), 0}).second) return;
    payloads_.expected.erase(h);
    if (connected()) ask_payload(wire_.lanes.lane(Lane::Messages), payloads_.downloads, w_.payloads(), h);
}

void Client::disconnect() {
    if (wire_.link) wire_.link->close();
    wire_.closed = true;
    session_.joined = false;
    live_q_.clear();
}

bool Client::send_input(const input::Input& record) {
    if (!s_.device || session_.refused || !input::valid(record) || (record.flags & input::kPredicted) ||
        record.kind == input::Kind::NotDelivered)
        return false;
    input::Input local = record;
    local.origin_device = s_.device;
    if (!local.origin_seq) local.origin_seq = local.seq;
    return input_out_.try_push(local, timing_.input_backlog);
}

void Client::connect(std::unique_ptr<Link> link) {
    if (wire_.link) wire_.link->close();
    wire_.link = std::move(link);
    wire_.closed = false;
    wire_.in.clear();
    wire_.step_ops.clear();
    wire_.lanes.clear();
    wire_.in_step = false;
    wire_.batches_sent = wire_.msgs_sent = 0;
    wire_.input_sent = wire_.input_acked = 0;
    session_.refused = false;
    session_.joined = false;
    live_q_.clear();
    from_node_.acked = disk_ ? std::min(from_node_.saved.msgs, disk_->written()) : from_node_.saved.msgs;
    FrameWriter& f = wire_.lanes.lane(Lane::Messages);
    f.begin(Msg::Hello);
    f.w.u16(kProtocol);
    f.w.u64(key_);
    f.w.u64(session_.run);
    f.w.u64(session_.through);
    f.w.u64(session_.resume_base);
    f.w.u32(session_.resume_next);
    f.w.u32(capabilities);
    f.w.u64(from_node_.msgs);
    f.w.u64(from_node_.acked);
    f.w.u64(session_.types_held);
    f.w.u64(world_seal());
    f.w.u64(board());
    f.w.u64(input_in_.applied());
    f.end();
    if (!wire_.lanes.flush(*wire_.link, timing_)) wire_.closed = true;
}

// The element's Authority when it has one, the map answering only for deleted elements.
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
    if (s_.alive(id)) return 0;
    auto it = moved_.find(id.v);
    return it == moved_.end() ? 0 : it->second.number;
}

bool Client::owns(Id id) const { return s_.alive(id) && owner_of(id) == s_.device; }

void Client::mark_dirty(Id id) {
    held_sums_.mark(id);
    owned_sums_.mark(id);
}

uint64_t Client::held_sum(uint32_t b) {
    return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return owner_of(id) != s_.device && !anchors_.has(id); });
}

uint64_t Client::owned_sum(uint32_t b) {
    return bucket_hash(index_, w_, b, scratch_, [&](Id id) { return owner_of(id) == s_.device; });
}

// The node's changes, then the tags of what this iPad may change, before any system runs.
void Client::step_begin() {
    if (wire_.link) receive();
    tags_.note(w_.step_changes(), w_.step_ops());
    tags_.refresh();
}

void Client::receive() {
    if (!wire_.link->up() && !wire_.closed) disconnect();
    wire_.link->recv(wire_.in);
    note_unpublished();
    each_frame(wire_.in, [&](Msg kind, Reader& r) { handle(kind, r); });
    if (session_.types_changed) {
        w_.rebind_types();
        bind_types();
        session_.types_changed = false;
    }
    w_.set_author(Author{});
}

void Client::handle(Msg kind, Reader& r) {
    if (session_.refused) return;
    if (wire_.in_step && (is_state_op(kind) || kind == Msg::Joined)) {
        size_t n = r.left();
        const std::byte* p = r.raw(n);
        wire_.step_ops.push_back({kind, std::vector<std::byte>(p, p + n)});
        return;
    }
    switch (kind) {
    case Msg::Welcome: return on_welcome(r);
    case Msg::TypeDef: return on_typedef(r);
    case Msg::StepBegin: return on_step_begin(r);
    case Msg::StepEnd: return on_step_end(r);
    case Msg::Joined: return on_joined(r);
    case Msg::Create:
    case Msg::Destroy:
    case Msg::Parent:
    case Msg::Set:
    case Msg::Remove:
    case Msg::Hide:
    case Msg::Revert: {
        size_t n = r.left();
        const std::byte* p = r.raw(n);
        std::vector<std::pair<Msg, std::vector<std::byte>>> one{{kind, std::vector<std::byte>(p, p + n)}};
        const std::vector<std::byte>& op = one[0].second;
        if (hold_back(kind, op, session_.applied, held_in(one))) return release_ready();
        Reader body(op);
        w_.set_author(kFromNode);
        apply_remote(kind, body, session_.applied);
        w_.collect(kFromNode);
        w_.set_author(Author{});
        return;
    }
    case Msg::Live: return on_live(r);
    case Msg::Reliable: return on_reliable(r);
    case Msg::Ack: return on_ack(r);
    case Msg::InputBatch: return on_input_batch(r);
    case Msg::InputAck: return on_input_ack(r);
    case Msg::Refused: return on_refused(r);
    case Msg::Summary: return on_summary(r);
    case Msg::GroupHashes: return on_group_hashes(r);
    case Msg::BucketData: return on_bucket_data(r);
    case Msg::WantGroup: return on_want_group(r);
    case Msg::WantBuckets: return on_want_buckets(r);
    case Msg::BlobWant: return on_blob_want(r);
    case Msg::BlobChunk: return on_blob_chunk(r);
    default: return;
    }
}

// The node says how much of this device's batches and messages it applied and has on disk, and its last seal.
void Client::on_welcome(Reader& r) {
    uint16_t device = r.u16();
    uint64_t run = r.u64();
    session_.board = r.u64();
    set_applied(r.u64());
    session_.viewer = r.id();
    uint64_t next = r.u64();
    session_.epoch = r.u64();
    uint64_t applied = r.u64(), msgs_applied = r.u64(), batches_saved = r.u64(), msgs_saved = r.u64(), node_seal = r.u64();
    if (s_.device != device && s_.index.live) {
        w_.report("sync: this world holds elements of device %u but the node paired it as %u; it cannot join", s_.device, device);
        session_.refused = true;
        disconnect();
        return;
    }
    if (s_.device != device) tags_.mark_all();
    s_.device = device;
    s_.set_next_counter(device, next);
    session_.fresh_run = run != session_.run;
    session_.run = run;
    outbox_.node_applied = applied;
    outbox_.seal = std::max(outbox_.seal, node_seal);
    outbox_.batches.resume(applied);
    outbox_.batches.ack(batches_saved);
    track_outbox();
    outbox_.msgs.resume(msgs_applied);
    outbox_.msgs.ack(msgs_saved);
    wire_.msgs_sent = msgs_applied;
    node_newer_.clear();
    for (uint32_t i = 0, n = r.u32(); i < n && !r.failed(); ++i) node_newer_.set(r.id(), true);
    uint64_t input_applied = r.u64();
    if (r.failed()) return;
    if (session_.fresh_run) input_out_.rebase(input_applied);
    else input_out_.welcomed(input_applied);
    wire_.input_sent = wire_.input_acked = input_applied;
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
        session_.refused = true;
        disconnect();
        return;
    }
    s_.adopt_deliveries(got, d);
    s_.map_wire(got, wire);
    persist_dirty_ = true;
    session_.types_held = std::max<uint64_t>(session_.types_held, uint64_t(wire) + 1);
    if (prev != kNoType && prev != got && s_.type(prev).next_version == got && !w_.convert_owned(prev, got))
        w_.report("sync: this device's values of %s could not be converted to the board's new layout", d.name.c_str());
    session_.types_changed = true;
}

// A node step opens with how many of this device's batches the node has applied.
void Client::on_step_begin(Reader& r) {
    r.u64();
    uint64_t applied = r.u64();
    wire_.in_step = true;
    wire_.step_ops.clear();
    if (r.failed() || applied <= outbox_.node_applied) return;
    outbox_.node_applied = applied;
    track_outbox();
}

// A node step applies whole and says the step through which this device has every change.
void Client::on_step_end(Reader& r) {
    uint64_t label = r.u64(), through = r.u64(), resume_base = r.u64();
    uint32_t resume_next = r.u32();
    wire_.in_step = false;
    set_applied(label);
    w_.set_author(kFromNode);
    HeldElements held = held_in(wire_.step_ops);
    for (auto& [k, bytes] : wire_.step_ops) {
        if (hold_back(k, bytes, label, held)) continue;
        Reader pr(bytes);
        apply_remote(k, pr, label);
    }
    wire_.step_ops.clear();
    release_holders();
    w_.collect(kFromNode);
    w_.set_author(Author{});
    release_ready();
    if (r.failed()) return;
    session_.through = through;
    session_.resume_base = resume_base;
    session_.resume_next = resume_next;
}

// The board step library logic runs on, here the node step this iPad last applied.
void Client::set_applied(uint64_t step) {
    session_.applied = step;
    w_.set_board_step(step);
}

void Client::on_joined(Reader& r) {
    set_applied(r.u64());
    session_.joined = true;
    session_.resume_base = 0;
    session_.resume_next = 0;
    resume_outbox();
    resume_payloads();
    recheck_anchors();
    queue_input_ack();
    if (s_.alive(session_.viewer)) w_.set(session_.viewer, WorldBatch{world_seal(), session_.board});
    w_.emit(session_.viewer, BoardJoined{session_.applied});
}

// Caught up, a placement none of this device's own elements sits under any more goes, as it would have live.
void Client::recheck_anchors() {
    std::vector<Id> unneeded;
    std::erase_if(anchor_list_, [&](Id a) {
        if (!anchors_.has(a) || !s_.alive(a)) return true;
        if (own_below(a)) return false;
        unneeded.push_back(a);
        return true;
    });
    for (Id a : unneeded) hold(a);
}

void Client::set_anchor(Id id) {
    if (!anchors_.has(id)) anchor_list_.push_back(id);
    anchors_.set(id, true);
}

// What the batches the node has not applied yet create, delete and write.
void Client::track_outbox() {
    outbox_.created.clear();
    outbox_.deleted.clear();
    outbox_.queued.clear();
    auto note = [&](Msg kind, Id id) {
        if (kind == Msg::Create) outbox_.created.set(id, true);
        if (kind == Msg::Destroy) outbox_.deleted.set(id, true);
        outbox_.queued.set(id, true);
    };
    outbox_.batches.each_structure(outbox_.node_applied, note);
    Batches::each_structure_in(outbox_.batch.w.buf(), note);
}

// Everything the node has not applied goes as one batch, then the messages after what it applied.
void Client::resume_outbox() {
    outbox_.batches.merge_after(outbox_.node_applied);
    wire_.batches_sent = outbox_.node_applied;
    seal_batch();
    transmit();
}

void Client::resume_payloads() {
    std::vector<Hash128> owed(payloads_.owed.begin(), payloads_.owed.end());
    payloads_.owed.clear();
    for (Hash128 h : owed) push(h);
    for (auto& [h, asked] : payloads_.wanted) {
        asked = Asked{now(), 0};
        ask_payload(wire_.lanes.lane(Lane::Messages), payloads_.downloads, w_.payloads(), h);
    }
}

// A numbered message from the node, applied once however often it arrives.
void Client::on_reliable(Reader& r) {
    uint64_t epoch = r.u64(), seq = r.u64();
    Msg kind = Msg(r.u8());
    if (r.failed() || epoch != session_.epoch || seq <= from_node_.msgs) return;
    from_node_.msgs = seq;
    persist_dirty_ = true;
    switch (kind) {
    case Msg::Request: return on_request(r);
    case Msg::Result: return on_result(r);
    case Msg::MoveAsk: {
        r.u16();
        uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            Id id = r.id();
            uint32_t number = r.u32();
            if (!r.failed()) outbox_.releases.push_back({id, number});
        }
        return;
    }
    default: return;
    }
}

// Batches and messages the node has on disk leave the outbox.
void Client::on_ack(Reader& r) {
    uint64_t batches = r.u64(), msgs = r.u64();
    if (r.failed()) return;
    outbox_.batches.ack(batches);
    outbox_.msgs.ack(msgs);
    track_outbox();
    persist_dirty_ = true;
}

// Node input is decoded as a whole, delivered once in order, then cumulatively acknowledged.
void Client::on_input_batch(Reader& r) {
    if (!session_.joined) return;
    if (r.left() > input_batch_limit(timing_)) return disconnect();
    std::vector<input::Input> records;
    if (!input::decode(r, records) || !r.done()) return;
    for (const input::Input& record : records) {
        if (record.seq <= input_in_.applied()) continue;
        if (record.seq != input_in_.applied() + 1) break;
        if (record.kind == input::Kind::NotDelivered) {
            if (record.origin_device != s_.device) break;
            input::InputNotDelivered event;
            event.origin_device = record.origin_device;
            event.origin_seq = record.origin_seq;
            event.step = record.step;
            event.source = record.source;
            event.target = record.target;
            w_.emit(record.source, event);
        } else {
            if (!on_input) break;
            on_input(w_, record);
        }
        if (!input_in_.accept(record.seq, record)) break;
    }
    queue_input_ack();
}

// The node's cumulative mark frees this device's stream; an unchanged mark asks for a resend.
void Client::on_input_ack(Reader& r) {
    if (!session_.joined) return;
    uint64_t upto = r.u64();
    if (r.failed() || !r.done() || upto < wire_.input_acked || upto > wire_.input_sent) return;
    input_out_.ack(upto);
    wire_.input_acked = upto;
    if (upto < wire_.input_sent) wire_.input_sent = upto;
}

void Client::queue_input_ack() {
    if (!session_.joined || !wire_.link || !wire_.link->up()) return;
    FrameWriter& f = wire_.lanes.lane(Lane::Input);
    f.begin(Msg::InputAck);
    f.w.u64(input_in_.applied());
    f.end();
}

// Input records stay numbered in the stream until the node cumulatively acknowledges them.
void Client::transmit_input() {
    if (!connected()) return;
    std::span<const input::Input> records = input_out_.after(wire_.input_sent);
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
    FrameWriter& f = wire_.lanes.lane(Lane::Input);
    f.begin(Msg::InputBatch);
    f.w.raw(body.buf().data(), body.size());
    f.end();
    wire_.input_sent = records[count - 1].seq;
    input_out_.sent(wire_.input_sent);
}

// Latest values between steps, each dropped when older than the one held.
void Client::on_live(Reader& r) {
    Reader frame = r;
    LiveHeader h = read_live(r);
    if (r.failed() || !s_.alive(h.id) || owner_of(h.id) == s_.device || anchors_.has(h.id)) return;
    if (hold_back_live(h.id, frame)) return;
    w_.set_author(kFromNode);
    apply_live(frame);
    w_.collect(kFromNode);
    w_.set_author(Author{});
}

void Client::apply_live(Reader& r) {
    LiveHeader h = read_live(r);
    if (r.failed() || !s_.alive(h.id)) return;
    mark_dirty(h.id);
    for (uint32_t i = 0; i < h.count && !r.failed(); ++i) apply_value(h.id, s_.from_wire(r.u32()), r, h.step, true);
}

bool Client::held_here(Hash128 h) { return w_.payloads().held(h, w_.step_number()) != nullptr; }

// Pushed payloads a value names that are not here yet.
void Client::note_missing(TypeId t, const std::vector<std::byte>& value, Missing& missing) {
    if (t >= s_.meta.n || value.size() != s_.meta[t].size) return;
    for_each_payload(s_.type(t), value.data(), [&](Hash128 h, Delivery d) {
        if (d == Delivery::Pushed && !held_here(h)) missing.insert(h);
    });
}

// The same for a run of encoded components, leaving out parts a later change replaces.
void Client::note_missing_in(Reader r, uint32_t count, Missing& missing, const Parts* replaced) {
    for (uint32_t i = 0; i < count && !r.failed(); ++i) {
        uint32_t wire = r.u32();
        TypeId t = s_.from_wire(wire);
        std::vector<std::byte> value;
        if (t >= s_.meta.n || !unpack_value(r, s_.meta[t].size, value)) return;
        if (!replaced || !replaced->count(wire)) note_missing(t, value, missing);
    }
}

void Client::element_missing(const std::vector<std::byte>& element, Missing& missing, const Parts* replaced) {
    Reader r(element);
    r.id();
    r.id();
    uint32_t count = r.u32();
    note_missing_in(r, count, missing, replaced);
}

void Client::live_missing(const std::vector<std::byte>& frame, Missing& missing) {
    Reader r(frame);
    LiveHeader h = read_live(r);
    note_missing_in(r, h.count, missing);
}

bool Client::waits(Id id) {
    auto it = waiting_.find(id.v);
    if (it == waiting_.end()) return false;
    if (s_.alive(id)) return true;
    waiting_.erase(it);
    return false;
}

// The element a node change is about, adding the pushed payloads a value names that are not here.
Id Client::change_target(Msg kind, const std::vector<std::byte>& op, Missing* missing) {
    if (kind == Msg::Joined) return Id{};
    Reader r(op);
    if (kind == Msg::Hide) r.u8();
    Id id = r.id();
    if (kind != Msg::Set || !missing) return id;
    TypeId t = s_.from_wire(r.u32());
    r.u32();
    std::vector<std::byte> value;
    if (t < s_.meta.n && unpack_value(r, s_.meta[t].size, value)) note_missing(t, value, *missing);
    return id;
}

// Elements whose changes in these ops name a pushed payload not here, so all of them wait.
Client::HeldElements Client::held_in(const std::vector<std::pair<Msg, std::vector<std::byte>>>& ops) {
    HeldElements held;
    for (const auto& [kind, op] : ops) {
        Missing missing;
        Id id = change_target(kind, op, &missing);
        drop_named(id, missing);
        if (!missing.empty() && s_.alive(id) && owner_of(id) != s_.device) held.insert(id.v);
    }
    return held;
}

namespace {
constexpr uint32_t kParentPart = UINT32_MAX;

// The part of an element a change replaces: a component by its wire type, or the parent.
uint32_t part_of(Msg kind, const std::vector<std::byte>& op) {
    Reader r(op);
    r.id();
    return kind == Msg::Parent ? kParentPart : r.u32();
}
} // namespace

// A node change joins its element's held changes, which a delete or hide ends and a copy restarts.
bool Client::hold_back(Msg kind, const std::vector<std::byte>& op, uint64_t step, const HeldElements& held) {
    Id id = change_target(kind, op, nullptr);
    if (!id) return false;
    bool queued = waits(id);
    if (kind == Msg::Create) return hold_back_element(id, Reader(op), step);
    if (kind != Msg::Set && kind != Msg::Remove && kind != Msg::Parent) {
        waiting_.erase(id.v);
        return false;
    }
    if (!queued && !held.count(id.v)) return false;
    Waiting& wt = waiting_[id.v];
    if (!queued) wt.since = now();
    queue_change(wt, {kind, step, op});
    refresh_missing(id, wt);
    return true;
}

// A held change replaces the one before it for the same part, keeping at most one per part.
void Client::queue_change(Waiting& wt, HeldChange change) {
    uint32_t part = part_of(change.kind, change.op);
    std::erase_if(wt.changes, [&](const HeldChange& c) { return c.kind != Msg::Create && part_of(c.kind, c.op) == part; });
    wt.changes.push_back(std::move(change));
}

// Pushed payloads not here that the held element's newest values name and its shown ones do not.
void Client::refresh_missing(Id id, Waiting& wt) {
    Parts replaced;
    for (const HeldChange& c : wt.changes)
        if (c.kind != Msg::Create) replaced.insert(part_of(c.kind, c.op));
    Missing missing;
    for (const HeldChange& c : wt.changes) {
        if (c.kind == Msg::Create) element_missing(c.op, missing, &replaced);
        else if (c.kind == Msg::Set) change_target(c.kind, c.op, &missing);
    }
    if (!wt.live.empty()) live_missing(wt.live, missing);
    drop_named(id, missing);
    expect(missing);
    wt.missing = std::move(missing);
}

// A payload the element already names is not waited for, as keeping it would not show it either.
void Client::drop_named(Id id, Missing& missing) {
    if (missing.empty() || !s_.alive(id)) return;
    each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) {
        for_each_payload(s_.type(t), v, [&](Hash128 h, Delivery) { missing.erase(h); });
    });
}

// A pushed payload that held changes name comes unasked, and is asked for only once late.
void Client::expect(const Missing& missing) {
    for (Hash128 h : missing)
        if (!payloads_.wanted.count(h)) payloads_.expected.emplace(h, now());
}

// The node's whole element, then, on one this device owns, its writes the node has yet to apply, oldest first.
void Client::take_element(Id id, Id parent, Reader& r) {
    Unsent kept = unsent_writes(id);
    place_element(id, parent, r);
    node_newer_.set(id, false);
    if (owner_of(id) != s_.device) return;
    if (outbox_.queued.has(id)) overlay_queued(id);
    restore_unsent(id, kept);
}

// What this device wrote to its element that is not in a batch yet: since the last publish, or waiting to send.
Client::Unsent Client::unsent_writes(Id id) const {
    Unsent kept;
    if (!owns(id)) return kept;
    kept.number = number_of(id);
    auto keep = [&](TypeId t) {
        if (t == t_auth_ || t >= s_.meta.n) return;
        for (const auto& v : kept.values)
            if (v.first == t) return;
        const auto* at = static_cast<const std::byte*>(s_.get(id, t));
        kept.values.push_back({t, at ? std::optional(std::vector<std::byte>(at, at + s_.meta[t].size)) : std::nullopt});
    };
    if (auto it = unpublished_.find(id.v); it != unpublished_.end()) {
        for (TypeId t : it->second.types) keep(t);
        if (it->second.parent) kept.parent = s_.parent(id);
    }
    if (const std::vector<TypeId>* waiting = state_q_.waiting(id))
        for (TypeId t : *waiting) keep(t);
    return kept;
}

// Values only this world held go back over the node's copy, unless ownership moved meanwhile.
void Client::restore_unsent(Id id, const Unsent& kept) {
    if (kept.values.empty() && !kept.parent) return;
    if (number_of(id) != kept.number) return;
    for (const auto& [t, value] : kept.values) {
        if (value) s_.add(id, t, s_.meta[t].size ? value->data() : nullptr);
        else s_.remove(id, t);
    }
    if (kept.parent) s_.set_parent(id, s_.alive(*kept.parent) ? *kept.parent : Id{});
}

// This device's queued writes go over the node's copy in order, as the node applies them after it.
void Client::overlay_queued(Id id) {
    uint32_t number = number_of(id);
    auto over = [&](const std::vector<std::byte>& body) {
        each_batch_frame(body, [&](size_t, size_t, Msg kind, Reader& r) {
            Reader peek = r;
            if (peek.id() == id) apply_queued(kind, r, number);
        });
    };
    for (const Batches::Batch& b : outbox_.batches.list())
        if (!b.seq || b.seq > outbox_.node_applied) over(b.body);
    over(outbox_.batch.w.buf());
}

// One queued frame, applied as the node will: not under an authority number older than the element's.
void Client::apply_queued(Msg kind, Reader& r, uint32_t number) {
    if (kind == Msg::Create) return overlay_element(r);
    Id id = r.id();
    if (kind == Msg::Set) {
        TypeId t = s_.from_wire(r.u32());
        std::vector<std::byte> value;
        if (r.u32() >= number && read_value(t, r, value)) put_value(id, t, value);
    } else if (kind == Msg::Remove) {
        TypeId t = s_.from_wire(r.u32());
        if (r.u32() >= number && t < s_.meta.n) s_.remove(id, t);
    } else if (kind == Msg::Parent && r.u32() >= number) {
        Id parent = r.id();
        s_.set_parent(id, s_.alive(parent) ? parent : Id{});
    }
}

// A queued whole element replaces the node's copy, which keeps its Authority as the node does.
void Client::overlay_element(Reader& r) {
    Reader peek = r;
    Id id = peek.id(), parent = peek.id();
    const auto* a = t_auth_ != kNoType ? static_cast<const Authority*>(s_.get(id, t_auth_)) : nullptr;
    std::optional<Authority> node_view = a ? std::optional<Authority>(*a) : std::nullopt;
    place_element(id, parent, r);
    if (t_auth_ == kNoType) return;
    if (node_view) {
        s_.add(id, t_auth_, &*node_view);
        moved_[id.v] = *node_view;
    } else if (s_.has(id, t_auth_)) {
        s_.remove(id, t_auth_);
        moved_.erase(id.v);
    }
}

// A whole element as encoded, with an empty placeholder for a parent not here yet.
void Client::place_element(Id id, Id parent, Reader& r) {
    bool fresh = !s_.alive(id), orphan = parent && !s_.alive(parent);
    apply_element(w_, r, true);
    if (fresh) index_.add(id);
    if (orphan && s_.alive(parent)) {
        index_.add(parent);
        placeholders_.set(parent, true);
    }
    placeholders_.set(id, false);
    value_steps_.forget(id);
    holding_.set(id, false);
    if (const Authority* a = t_auth_ != kNoType ? static_cast<const Authority*>(s_.get(id, t_auth_)) : nullptr) moved_[id.v] = *a;
}

// A node's whole element waits while it names a pushed payload not here, replacing held changes.
bool Client::hold_back_element(Id id, Reader element, uint64_t step) {
    if (!s_.alive(id) || placeholders_.has(id) || owner_of(id) == s_.device) return false;
    Reader end = element;
    skip_element(end);
    size_t n = element.left() - end.left();
    const std::byte* p = element.raw(n);
    Waiting wt;
    wt.changes.push_back({Msg::Create, step, std::vector<std::byte>(p, p + n)});
    refresh_missing(id, wt);
    auto it = waiting_.find(id.v);
    bool queued = it != waiting_.end();
    if (wt.missing.empty()) {
        if (queued) waiting_.erase(it);
        return false;
    }
    wt.since = queued ? it->second.since : now();
    waiting_[id.v] = std::move(wt);
    return true;
}

// A live frame waits as a held element's newest, or holds it back naming a payload not here.
bool Client::hold_back_live(Id id, Reader frame) {
    size_t n = frame.left();
    const std::byte* p = frame.raw(n);
    std::vector<std::byte> live(p, p + n);
    if (!waits(id)) {
        Missing missing;
        live_missing(live, missing);
        drop_named(id, missing);
        if (missing.empty()) return false;
        waiting_[id.v].since = now();
    }
    Waiting& wt = waiting_[id.v];
    wt.live = std::move(live);
    refresh_missing(id, wt);
    return true;
}

// A hold ends without its payloads once none of them has arrived for hold_limit steps.
bool Client::stalled(const Waiting& wt) const {
    uint64_t last = wt.since;
    for (Hash128 h : wt.missing) last = std::max(last, payloads_.downloads.touched(h));
    return now() >= last + timing_.hold_limit;
}

// Held elements take their changes in order once their payloads are here or the hold stalls.
void Client::release_waiting(const std::function<bool(Hash128)>& here) {
    std::vector<uint64_t> ready;
    for (auto& [v, wt] : waiting_) {
        std::erase_if(wt.missing, here);
        if (wt.missing.empty() || stalled(wt)) ready.push_back(v);
    }
    if (ready.empty()) return;
    w_.set_author(kFromNode);
    for (uint64_t v : ready) {
        Waiting wt = std::move(waiting_[v]);
        waiting_.erase(v);
        for (const HeldChange& c : wt.changes) {
            Reader r(c.op);
            apply_remote(c.kind, r, c.step);
        }
        if (wt.live.empty()) continue;
        Reader r(wt.live);
        apply_live(r);
    }
    release_holders();
    w_.collect(kFromNode);
    w_.set_author(Author{});
}

void Client::release_ready() {
    if (!waiting_.empty()) release_waiting([](Hash128) { return false; });
}

size_t Client::held_changes() const {
    size_t n = 0;
    for (const auto& [v, wt] : waiting_) n += wt.changes.size() + !wt.live.empty();
    return n;
}

// One component value from the node, unless a newer one is held.
void Client::apply_value(Id id, TypeId t, Reader& r, uint64_t step, bool live) {
    std::vector<std::byte> value;
    if (!read_value(t, r, value)) return;
    if (live ? !value_steps_.live(id, t, step) : !value_steps_.state(id, t, step)) return;
    put_value(id, t, value);
}

// A packed value of type t, false for a type not here or a value that does not fit it.
bool Client::read_value(TypeId t, Reader& r, std::vector<std::byte>& value) const {
    if (t < s_.meta.n) return unpack_value(r, s_.meta[t].size, value);
    r.bytes();
    return false;
}

// A value in its latest layout; an Authority also says where the element's writes go.
void Client::put_value(Id id, TypeId t, const std::vector<std::byte>& value) {
    std::vector<std::byte> buf;
    const void* data = value.data();
    TypeId to = upgrade(s_, t, data, buf);
    if (to == kNoType) {
        w_.report("sync: a value of %s arrived in an old layout that cannot be converted; skipped", s_.type(t).name.p);
        return;
    }
    if (to != t) s_.remove(id, t);
    s_.add(id, to, s_.meta[to].size ? data : nullptr);
    if (to != t_auth_) return;
    Authority a;
    std::memcpy(&a, data, sizeof(a));
    moved_[id.v] = a;
    if (a.device != s_.device) forget_pending(id);
}

// The answer this device gave the same request, while that answer is not yet on the node's disk.
bool Client::decided_before(uint16_t requester, uint64_t req, uint64_t digest, Status& st) const {
    bool found = false;
    outbox_.msgs.each([&](uint64_t, Msg kind, const std::vector<std::byte>& body) {
        if (found || kind != Msg::Result) return;
        Reader r(body.data(), body.size());
        r.u64();
        r.u64();
        Status s = Status(r.u8());
        r.u64();
        uint16_t who = r.u16();
        uint64_t n = r.u64(), d = r.u64();
        if (r.failed() || who != requester || n != req || d != digest) return;
        st = s;
        found = true;
    });
    return found;
}

// A routed write or event, applied once by this owner however often it comes.
void Client::on_request(Reader& r) {
    uint64_t fid = r.u64();
    uint16_t requester = r.u16();
    uint64_t req = r.u64();
    Reader content = r;
    ReqOp op = ReqOp(r.u8());
    Id target = r.id();
    TypeId type = r.u32();
    Id parent = r.id();
    r.u32();
    r.u16();
    uint64_t sent = r.u64();
    auto [bytes, size] = r.bytes();
    if (r.failed()) return;
    size_t span = content.left() - r.left();
    uint64_t digest = content_hash(content.raw(span), span).lo;
    if (type != kNoType) type = s_.from_wire(type);
    const void* data = bytes;
    std::vector<std::byte> buf;
    if (op == ReqOp::Set && type < s_.meta.n && size == s_.meta[type].size) {
        type = upgrade(s_, type, data, buf);
        if (type != kNoType) size = s_.meta[type].size;
    }
    Status st = Status::Refused;
    bool again = decided_before(requester, req, digest, st);
    if (!again && !s_.alive(target)) st = Status::Gone;
    else if (!again && owns(target)) {
        w_.set_author(Author{});
        bool ok = true;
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
        case ReqOp::Event:
            ok = type < s_.meta.n && size == s_.meta[type].size;
            if (ok) w_.emit_raw(type, target, data, size, sent);
            break;
        // The node runs moves; an operation this build does not know is refused.
        default: ok = false; break;
        }
        w_.collect(Author{});
        st = ok ? Status::Applied : Status::Refused;
    }
    Writer body;
    body.u64(fid);
    body.u64(fid);
    body.u8(uint8_t(st));
    body.u64(session_.applied);
    body.u16(requester);
    body.u64(req);
    body.u64(digest);
    message(Msg::Result, body);
}

// A write the owner applied ends quietly; a dropped one is a notice on its element, and a late move a warning.
void Client::on_result(Reader& r) {
    r.u64();
    r.u64();
    Status st = Status(r.u8());
    uint64_t step = r.u64();
    Id target = r.id();
    TypeId type = r.u32();
    ReqOp op = ReqOp(r.u8());
    if (r.failed() || st == Status::Applied) return;
    if (st == Status::Late) return w_.emit(target, HandoverMissed{step});
    WriteDropped ev;
    ev.step = step;
    ev.type = type == kNoType ? kNoType : s_.from_wire(type);
    ev.op = op;
    ev.status = st;
    w_.emit(target, ev);
}

void Client::on_summary(Reader& r) {
    held_sums_.refresh([&](uint32_t b) { return held_sum(b); });
    answer_summary(r, held_sums_, wire_.lanes.lane(Lane::Messages));
}

void Client::on_group_hashes(Reader& r) {
    held_sums_.refresh([&](uint32_t b) { return held_sum(b); });
    repairs_ += answer_group(r, held_sums_, wire_.lanes.lane(Lane::Messages));
}

// The node's copy of a range of buckets: exactly what this device should hold there.
void Client::on_bucket_data(Reader& r) {
    uint32_t from = r.u32(), end = r.u32();
    bool include_own = r.u8() != 0;
    uint32_t n = r.u32();
    if (r.failed() || from >= end || end > kBuckets) return;
    w_.set_author(kFromNode);
    std::vector<Id> got = take_range(r, n);
    std::vector<Id> gone, upload;
    for (uint32_t b = from; b < end; ++b) reconcile_bucket(b, got, include_own, gone, upload);
    for (Id id : gone) drop(id);
    release_holders();
    w_.collect(kFromNode);
    w_.set_author(Author{});
    for (Id id : upload) write_create(id);
}

// Takes the range's entries unless kept or held back, returning every id they name, sorted.
std::vector<Id> Client::take_range(Reader& r, uint32_t n) {
    std::vector<Id> got;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        auto entry = BucketEntry(r.u8());
        got.push_back(entry == BucketEntry::OwnId ? r.id() : take_entry(r, entry == BucketEntry::Placement));
    }
    std::sort(got.begin(), got.end(), [](Id a, Id b) { return a.v < b.v; });
    return got;
}

// A whole element or an anchor's placement, unless this device keeps its own as it has it.
Id Client::take_entry(Reader& r, bool anchor) {
    Reader peek = r;
    Id id = peek.id(), parent = peek.id();
    if ((!anchor && keeps_own(id, r)) || !accept(id) || (!anchor && hold_back_element(id, r, session_.applied))) {
        skip_element(r);
        return id;
    }
    take_element(id, parent, r);
    if (anchor) strip_to_placement(id);
    else anchors_.set(id, false);
    return id;
}

// Reconciles the bucket's elements the range left out and marks its sums for recompute.
void Client::reconcile_bucket(uint32_t b, const std::vector<Id>& got, bool include_own, std::vector<Id>& gone, std::vector<Id>& upload) {
    held_sums_.dirty[b] = 1;
    owned_sums_.dirty[b] = 1;
    index_.each(b, w_, [&](Id id) {
        if (!std::binary_search(got.begin(), got.end(), id, [](Id a, Id c) { return a.v < c.v; })) reconcile(id, include_own, gone, upload);
    });
}

// An element the range left out goes, stays for the outbox to make again, or resends if unsaved.
void Client::reconcile(Id id, bool include_own, std::vector<Id>& gone, std::vector<Id>& upload) {
    if (owner_of(id) != s_.device) {
        if (include_own || !anchors_.has(id) || !own_below(id)) gone.push_back(id);
        return;
    }
    if (!include_own || id == session_.viewer) return;
    if (outbox_.created.has(id)) {
        if (t_auth_ != kNoType && s_.has(id, t_auth_)) s_.remove(id, t_auth_);
        moved_.erase(id.v);
        return;
    }
    TypeId not_saved = bound(w_.type<save::NotSaved>());
    if (session_.fresh_run && not_saved != kNoType && s_.has(id, not_saved)) upload.push_back(id);
    else gone.push_back(id);
}

// Whether an element of this device sits somewhere under id, so its placement is still needed here.
bool Client::own_below(Id id) const {
    for (Id k : s_.kids(id))
        if (owner_of(k) == s_.device || own_below(k)) return true;
    return false;
}

void Client::on_want_group(Reader& r) {
    uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return;
    owned_sums_.refresh([&](uint32_t b) { return owned_sum(b); });
    write_group(wire_.lanes.lane(Lane::Messages), owned_sums_, g);
}

void Client::on_want_buckets(Reader& r) {
    uint32_t n = r.u32();
    FrameWriter& out = wire_.lanes.lane(Lane::Messages);
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        uint32_t b = r.u32();
        if (b >= kBuckets) continue;
        std::vector<Id> ids;
        index_.each(b, w_, [&](Id id) {
            if (owner_of(id) == s_.device) ids.push_back(id);
        });
        out.begin(Msg::BucketData);
        out.w.u32(b);
        out.w.u32(b + 1);
        out.w.u8(uint8_t(true));
        out.w.u32(uint32_t(ids.size()));
        for (Id id : ids) {
            out.w.u8(uint8_t(BucketEntry::Element));
            encode_element(w_, id, Id{}, out.w, timing_.zero_run);
        }
        out.end();
    }
}

// The node asks for a payload this device announced, from where an interrupted transfer stopped.
void Client::on_blob_want(Reader& r) {
    Hash128 h{r.u64(), r.u64()}, base{r.u64(), r.u64()};
    uint64_t offset = r.u64();
    if (!r.failed() && serve_payload(wire_.lanes, w_.payloads(), h, base, offset, now())) payloads_.known.insert(h);
}

void Client::on_blob_chunk(Reader& r) {
    Hash128 done;
    if (!payloads_.downloads.add(r, w_.payloads(), now(), timing_, done)) return;
    payloads_.wanted.erase(done);
    payloads_.expected.erase(done);
    payloads_.known.insert(done);
    release_waiting([&](Hash128 h) { return h == done; });
}

// Asks for late payloads, again ever more slowly, and lets go of those nothing here names.
void Client::retry_wants() {
    release_waiting([&](Hash128 h) { return held_here(h); });
    Missing waited;
    for (const auto& [v, wt] : waiting_) waited.insert(wt.missing.begin(), wt.missing.end());
    std::vector<Hash128> late;
    std::erase_if(payloads_.expected, [&](const auto& e) {
        if (held_here(e.first) || !needed(e.first, waited)) return true;
        if (now() < e.second + timing_.pull_wait) return false;
        late.push_back(e.first);
        return true;
    });
    for (Hash128 h : late) want(h);
    std::erase_if(payloads_.wanted, [&](const auto& e) { return w_.payloads().get(e.first) || !needed(e.first, waited); });
    for (auto& [h, asked] : payloads_.wanted) {
        Hash128 base;
        uint64_t wait = uint64_t(timing_.pull_wait) << std::min(asked.tries, timing_.ask_backoff);
        bool arriving = payloads_.downloads.have(h, base) && now() < payloads_.downloads.touched(h) + timing_.pull_wait;
        if (now() < asked.at + wait || arriving) continue;
        asked = Asked{now(), asked.tries + 1};
        ask_payload(wire_.lanes.lane(Lane::Messages), payloads_.downloads, w_.payloads(), h);
    }
}

// A payload is still wanted while an element here, or one held back, names it.
bool Client::needed(Hash128 h, const Missing& waited) const { return w_.payloads().refs(h) || waited.count(h); }

// The authority inside an encoded element: its Authority, else its creator at number 0.
Authority Client::incoming_authority(Reader peek) const {
    std::vector<std::byte> value;
    if (t_auth_ == kNoType || !encoded_component(s_, peek, t_auth_, value) || value.size() != sizeof(Authority)) return Authority{peek.id().device(), 0, 0};
    Authority a;
    std::memcpy(&a, value.data(), sizeof(a));
    return a;
}

// An element this device owns stays as its world has it unless ownership moved since or the node's copy is newer.
bool Client::keeps_own(Id id, const Reader& element) {
    if (!s_.alive(id) || owner_of(id) != s_.device || node_newer_.has(id)) return false;
    Authority theirs = incoming_authority(element);
    if (theirs.device != s_.device || theirs.number > number_of(id)) return false;
    adopt_authority(id, element);
    return true;
}

// An id this device deleted never comes back, and an iPad sees too little to bound counters.
bool Client::accept(Id id) const {
    auto it = unpublished_.find(id.v);
    bool deleted_now = it != unpublished_.end() && it->second.deleted;
    return acceptable_new_id(s_, id, 0) && !outbox_.deleted.has(id) && !deleted_now;
}

// An element kept as this device has it still takes the node's Authority.
void Client::adopt_authority(Id id, const Reader& element) {
    std::vector<std::byte> v;
    if (t_auth_ != kNoType && encoded_component(s_, element, t_auth_, v) && v.size() == sizeof(Authority)) {
        Authority a;
        std::memcpy(&a, v.data(), sizeof(a));
        s_.add(id, t_auth_, &a);
        moved_[id.v] = a;
    } else if (t_auth_ != kNoType && s_.has(id, t_auth_)) {
        s_.remove(id, t_auth_);
        moved_.erase(id.v);
    }
}

// A node copy of an element this iPad owns is applied only when it names another owner, or follows a revert.
void Client::apply_remote(Msg kind, Reader& r, uint64_t step) {
    if (kind == Msg::Revert) {
        node_newer_.set(r.id(), true);
        return;
    }
    if (kind == Msg::Hide) return apply_hide(r);
    if (kind == Msg::Joined) return on_joined(r);
    if (kind == Msg::Create) {
        Reader peek = r;
        Id id = peek.id(), parent = peek.id();
        mark_dirty(id);
        anchors_.set(id, false);
        if (keeps_own(id, r) || !accept(id)) {
            skip_element(r);
            return;
        }
        return take_element(id, parent, r);
    }
    Id id = r.id();
    mark_dirty(id);
    if (kind == Msg::Destroy) return drop(id);
    if (!s_.alive(id)) return;
    if (kind == Msg::Parent) {
        Id parent = r.id();
        s_.set_parent(id, s_.alive(parent) ? parent : Id{});
        return;
    }
    TypeId t = s_.from_wire(r.u32());
    r.u32();
    if (t >= s_.meta.n || (t != t_auth_ && owner_of(id) == s_.device)) return;
    if (kind == Msg::Remove) {
        s_.remove(id, t);
        if (t == t_auth_) moved_.erase(id.v);
        return;
    }
    apply_value(id, t, r, step, false);
}

// A hide never deletes here: the element goes, or stays as a placement over this iPad's own.
void Client::apply_hide(Reader& r) {
    bool keep = r.u8();
    Reader peek = r;
    Id id = peek.id();
    mark_dirty(id);
    bool parent_of_held = s_.alive(id) && !s_.kids(id).empty();
    if (keep && accept(id)) {
        bool fresh = !s_.alive(id);
        apply_element(w_, r);
        if (fresh) index_.add(id);
        holding_.set(id, false);
    } else {
        skip_element(r);
    }
    if (!keep && !parent_of_held) return drop(id);
    if (!keep) return hold(id);
    set_anchor(id);
}

// An element the node no longer has goes, its children here left without a parent as there.
void Client::drop(Id id) {
    if (s_.alive(id)) s_.destroy(id);
    placeholders_.set(id, false);
    waiting_.erase(id.v);
    moved_.erase(id.v);
    value_steps_.forget(id);
    anchors_.set(id, false);
    holding_.set(id, false);
    std::erase_if(outbox_.releases, [&](const auto& ask) { return ask.first == id; });
}

// An element no longer given to this device stays a placement while something here sits under it.
void Client::hold(Id id) {
    strip_to_placement(id);
    if (!holding_.has(id)) holders_.push_back(id);
    holding_.set(id, true);
}

void Client::release_holders() {
    for (bool again = true; again;) {
        again = false;
        std::erase_if(holders_, [&](Id id) {
            if (!holding_.has(id) || !s_.alive(id)) return true;
            if (!s_.kids(id).empty()) return false;
            drop(id);
            return again = true;
        });
    }
}

void Client::strip_to_placement(Id id) {
    std::vector<TypeId> extra;
    each_component(w_, id, Id{}, [&](TypeId t, const void*, size_t) {
        if (t != t_place_) extra.push_back(t);
    });
    for (TypeId t : extra) s_.remove(id, t);
    set_anchor(id);
}

// Drops writes queued for an element this iPad no longer owns.
void Client::forget_pending(Id id) {
    state_q_.forget(id);
    live_q_.forget(id);
    wire_.lanes.drop_live(id);
}

const LiveSync* Client::live_policy(Id id) { return t_live_ != kNoType ? static_cast<const LiveSync*>(s_.get(id, t_live_)) : nullptr; }

// Pushed payloads go to the node unasked, and the node pulls the rest from this device.
void Client::offer_payloads(const TypeInfo& t, const void* value, bool every_field) {
    for_each_payload(t, value, [&](Hash128 h, Delivery d) {
        if ((d != Delivery::Pushed && !every_field) || payloads_.known.count(h)) return;
        if (connected()) push(h);
        else payloads_.owed.insert(h);
    });
}

void Client::push(Hash128 h) {
    if (payloads_.known.count(h)) return;
    Hash128 base = w_.payloads().previous(h);
    if (serve_payload(wire_.lanes, w_.payloads(), h, payloads_.known.count(base) ? base : Hash128{}, 0, now())) payloads_.known.insert(h);
}

size_t Client::write_set(Id id, TypeId t) {
    const void* v = s_.get(id, t);
    if (!v) return 0;
    offer_payloads(s_.type(t), v);
    return write_set_frame(outbox_.batch, id, s_.to_wire(t), number_of(id), v, s_.meta[t].size, timing_.zero_run);
}

// The whole element into the open batch, with the payloads it pushes.
void Client::write_create(Id id) {
    each_component(w_, id, Id{}, [&](TypeId t, const void* v, size_t) { offer_payloads(s_.type(t), v); });
    outbox_.batch.begin(Msg::Create);
    encode_element(w_, id, Id{}, outbox_.batch.w, timing_.zero_run);
    outbox_.batch.end();
    outbox_.created.set(id, true);
}

size_t Client::write_values(Id id, const std::vector<TypeId>& types) {
    if (!owns(id)) return 0;
    size_t bytes = 0;
    for (TypeId t : types) bytes += write_set(id, t);
    live_q_.forget(id);
    wire_.lanes.drop_live(id);
    return bytes;
}

// A live frame per element, stepped after the newest batch so the node orders it against batches.
size_t Client::send_live(Id id, const std::vector<TypeId>& types) {
    const LiveSync* ls = live_policy(id);
    if (!ls || !owns(id)) return 0;
    const std::vector<uint64_t>* listed = lists_.get(w_, ls->types);
    if (!any_live(s_, listed, types)) return 0;
    for (TypeId t : types)
        if (const void* v = s_.get(id, t)) offer_payloads(s_.type(t), v);
    if (outbox_.live_base != outbox_.batches.last()) {
        outbox_.live_base = outbox_.batches.last();
        outbox_.live_count = 0;
    }
    LiveHeader h{session_.epoch, write_step(outbox_.live_base, ++outbox_.live_count), id, number_of(id), 0};
    return queue_live(wire_.lanes, h, w_, types, listed, ls->precision, timing_.zero_run);
}

// A numbered message, kept until the node has it on disk.
void Client::message(Msg kind, const Writer& body) {
    outbox_.msgs.add(kind, body.buf().data(), body.size());
    persist_dirty_ = true;
}

// A handover sends waiting writes in the batch the Release names, or waits until it can.
void Client::send_releases() {
    if (outbox_.releases.empty() || !connected()) return;
    auto ready = [&](Id id, uint32_t number) { return owns(id) && number_of(id) == number; };
    for (auto [id, number] : outbox_.releases)
        if (ready(id, number)) write_values(id, state_q_.take(id, now()));
    seal_batch();
    std::erase_if(outbox_.releases, [&](const auto& ask) {
        auto [id, number] = ask;
        if (!ready(id, number)) return s_.alive(id) && (number_of(id) > number || (number_of(id) == number && !owns(id)));
        Writer body;
        body.id(id);
        body.u32(number);
        body.u64(outbox_.batches.last());
        message(Msg::Release, body);
        return true;
    });
}

// Requests code made for elements this iPad does not own, pushing every payload they name.
void Client::send_requests() {
    for (Request& q : w_.take_requests()) {
        if (q.op == ReqOp::Set && q.type < s_.meta.n && q.value.size() == s_.meta[q.type].size) offer_payloads(s_.type(q.type), q.value.data(), true);
        Writer body;
        write_request(body, q, s_.device, q.type == kNoType ? kNoType : s_.to_wire(q.type));
        message(Msg::Request, body);
    }
}

void Client::write_owned_ops(std::span<const LoggedOp> ops, std::vector<std::pair<Id, TypeId>>& sent) {
    uint16_t me = s_.device;
    FrameWriter& f = outbox_.batch;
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
            if (alive) write_create(id);
            break;
        case Op::Destroy:
            if (owner_of(id) == me) {
                write_destroy(f, id, number_of(id));
                outbox_.deleted.set(id, true);
            }
            moved_.erase(id.v);
            forget_pending(id);
            break;
        case Op::Parent:
            if (!alive) break;
            f.begin(Msg::Parent);
            f.w.id(id);
            f.w.u32(number_of(id));
            f.w.id(s_.parent(id));
            f.end();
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
            write_remove(f, id, s_.to_wire(op.type), number_of(id));
            break;
        }
    }
}

// Values riding with this step's structure go now, the rest wait in the element's queues.
void Client::queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent) {
    uint16_t me = s_.device;
    for (const Change& c : changes) {
        if (c.author.device != me || !s_.alive(c.id) || !synced(s_, c.type) || c.type == t_auth_ || owner_of(c.id) != me) continue;
        if (std::find(sent.begin(), sent.end(), std::pair<Id, TypeId>{c.id, c.type}) != sent.end()) continue;
        if (structural_.covers(s_, c.id)) {
            write_set(c.id, c.type);
            continue;
        }
        state_q_.mark(c.id, c.type, now());
        if (live_policy(c.id)) live_q_.mark(c.id, c.type, now());
    }
}

// The last batch this device's world holds the changes of, as its saved copy will say.
uint64_t Client::world_seal() {
    const WorldBatch* wb = session_.viewer ? w_.get<WorldBatch>(session_.viewer) : nullptr;
    return wb ? wb->seal : 0;
}

// The session file's board, else the one the world names.
uint64_t Client::board() {
    if (session_.board) return session_.board;
    uint64_t found = 0;
    if (bound(w_.type<WorldBatch>()) != kNoType) w_.query<const WorldBatch>().each([&](Id, const WorldBatch& wb) { found = found ? found : wb.board; });
    return found;
}

void Client::on_refused(Reader& r) {
    Refusal why = Refusal(r.u8());
    uint64_t serves = r.u64();
    if (why == Refusal::OtherBoard)
        w_.report("sync: this iPad's world belongs to board %llx, but the node serves board %llx; start that board fresh", (unsigned long long)board(), (unsigned long long)serves);
    session_.refused = true;
    disconnect();
}

// This step's writes become one batch, kept until on the node's disk, all unsent as one offline.
void Client::seal_batch() {
    if (!outbox_.batch.w.size()) return;
    Batches::each_structure_in(outbox_.batch.w.buf(), [&](Msg, Id id) { outbox_.queued.set(id, true); });
    outbox_.seal = std::max(outbox_.seal, world_seal()) + 1;
    outbox_.batches.add(std::move(outbox_.batch.w.buf()), outbox_.seal);
    outbox_.sealed.push_back({outbox_.seal, now()});
    if (session_.viewer && s_.alive(session_.viewer)) w_.set(session_.viewer, WorldBatch{outbox_.seal, session_.board});
    outbox_.batch.w.clear();
    persist_dirty_ = true;
    if (connected()) transmit();
    else outbox_.batches.merge_after(outbox_.batches.last());
}

// Batches this connection has not sent yet, then messages, each numbered when it first goes out.
void Client::transmit() {
    if (!connected()) return;
    FrameWriter& f = wire_.lanes.lane(Lane::Messages);
    for (Batches::Batch& b : outbox_.batches.list()) {
        if (b.seq && b.seq <= wire_.batches_sent) continue;
        uint64_t seq = outbox_.batches.number(b);
        f.begin(Msg::WriteBegin);
        f.w.u64(session_.epoch);
        f.w.u64(seq);
        f.w.u64(b.seal);
        f.w.u64(outbox_.saved_seal);
        f.end();
        f.w.raw(b.body.data(), b.body.size());
        f.begin(Msg::WriteEnd);
        f.end();
        wire_.batches_sent = seq;
    }
    outbox_.msgs.number_new();
    outbox_.msgs.each([&](uint64_t seq, Msg kind, const std::vector<std::byte>& body) {
        if (seq <= wire_.msgs_sent) return;
        write_reliable(f, session_.epoch, seq, kind, body.data(), body.size());
        wire_.msgs_sent = seq;
    });
}

// Where this step leaves the device, a mark counting once its world has the step on disk.
void Client::mark_step() {
    FromNode::Mark here{now() + 1, from_node_.msgs, session_.through, session_.applied, session_.resume_base, session_.resume_next};
    const FromNode::Mark* last = from_node_.marks.empty() ? &from_node_.saved : &from_node_.marks.back();
    if (last->msgs != here.msgs || last->through != here.through || last->resume_next != here.resume_next || last->resume_base != here.resume_base)
        from_node_.marks.push_back(here);
    uint64_t durable = w_.durable_step();
    while (!outbox_.sealed.empty() && outbox_.sealed.front().second <= durable) {
        outbox_.saved_seal = outbox_.sealed.front().first;
        outbox_.sealed.pop_front();
    }
    while (!from_node_.marks.empty() && from_node_.marks.front().step <= durable) {
        from_node_.saved = from_node_.marks.front();
        from_node_.marks.pop_front();
        persist_dirty_ = true;
    }
}

// Node messages are acknowledged once in this device's saved world and its session file.
void Client::acknowledge_node() {
    uint64_t upto = disk_ ? std::min(from_node_.saved.msgs, disk_->written()) : from_node_.saved.msgs;
    if (upto <= from_node_.acked || !connected()) return;
    from_node_.acked = upto;
    FrameWriter& f = wire_.lanes.lane(Lane::Messages);
    f.begin(Msg::Ack);
    f.w.u64(0);
    f.w.u64(upto);
    f.end();
}

void Client::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    note_step(changes, ops);
    std::vector<std::pair<Id, TypeId>> sent;
    write_owned_ops(ops, sent);
    queue_owned_changes(changes, sent);
    if (!holders_.empty()) {
        w_.set_author(kFromNode);
        release_holders();
        w_.collect(kFromNode);
        w_.set_author(Author{});
    }
    send_requests();
    flush_state();
    send_releases();
    seal_batch();
    transmit();
    transmit_input();
    if (connected()) flush_live();
    if (connected() && summary_due(now(), timing_)) backstop();
    mark_step();
    persist();
    acknowledge_node();
    if (wire_.link && !wire_.closed && !wire_.lanes.flush(*wire_.link, timing_)) disconnect();
}

// What this step touched, remembering owners past a delete.
void Client::note_step(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    unpublished_.clear();
    tags_.note(changes, ops);
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Create) index_.add(lo.op.id);
        mark_dirty(lo.op.id);
    }
    for (const Change& c : changes) {
        mark_dirty(c.id);
        if (c.type == t_auth_ && t_auth_ != kNoType)
            if (const auto* a = static_cast<const Authority*>(s_.get(c.id, t_auth_))) moved_[c.id.v] = *a;
    }
}

// This device's writes to its own elements since the last step, which a node copy taken before publish must not undo.
void Client::note_unpublished() {
    unpublished_.clear();
    uint16_t me = s_.device;
    for (const Change& c : w_.step_changes())
        if (c.author.device == me && owner_of(c.id) == me) unpublished_[c.id.v].types.push_back(c.type);
    for (const LoggedOp& lo : w_.step_ops()) {
        const StructOp& op = lo.op;
        if (lo.author.device != me || owner_of(op.id) != me) continue;
        Unpublished& u = unpublished_[op.id.v];
        if (op.op == Op::Parent) u.parent = true;
        if (op.op == Op::Add || op.op == Op::Remove) u.types.push_back(op.type);
        if (op.op == Op::Destroy) u.deleted = true;
    }
}

// Waiting exact values go into the batch, paced only while online.
void Client::flush_state() {
    uint64_t gap = connected() ? state_gap(timing_) : 1;
    size_t budget = connected() ? std::min(timing_.frame_budget, link_room(*wire_.link, wire_.lanes, timing_)) : timing_.frame_budget;
    state_q_.flush(now(), budget, [&](Id) { return gap; }, [&](Id id, const std::vector<TypeId>& types) { return write_values(id, types); });
}

void Client::flush_live() {
    float rate = steps_per_second(w_, timing_.steps_per_second);
    live_q_.flush(now(), timing_.live_budget,
                  [&](Id id) {
                      const LiveSync* ls = live_policy(id);
                      return ls ? live_gap(*ls, rate) : 1;
                  },
                  [&](Id id, const std::vector<TypeId>& types) { return send_live(id, types); });
}

// The hash summary of what this device owns, then late payloads asked for and unneeded ones freed.
void Client::backstop() {
    // Own changes still waiting would differ from the node's copy harmlessly, so the summary waits.
    if (state_q_.idle()) {
        owned_sums_.refresh([&](uint32_t b) { return owned_sum(b); });
        write_summary(wire_.lanes.lane(Lane::Messages), owned_sums_);
    }
    retry_wants();
    Payloads& pl = w_.payloads();
    Assembly* downloads[] = {&payloads_.downloads};
    sweep_payloads(pl, now(), timing_, downloads);
    std::erase_if(payloads_.known, [&](Hash128 h) { return payload_gone(pl, h); });
}

// The session file: who this device is, where its saved world stands, and what the node lacks.
void Client::persist() {
    if (storage_.empty()) return;
    report_disk_failure();
    if (!persist_dirty_) return;
    persist_dirty_ = false;
    const FromNode::Mark& saved = from_node_.saved;
    Writer w;
    w.u32(kSessionMagic);
    w.u16(s_.device);
    w.u64(session_.run);
    w.u64(session_.board);
    w.u64(saved.applied);
    w.u64(saved.through);
    w.u64(saved.resume_base);
    w.u32(saved.resume_next);
    w.id(session_.viewer);
    w.u64(w_.next_request());
    w.u64(saved.msgs);
    w.u64(outbox_.seal);
    w.u32(uint32_t(outbox_.releases.size()));
    for (auto [id, number] : outbox_.releases) {
        w.id(id);
        w.u32(number);
    }
    outbox_.batches.save(w);
    outbox_.msgs.save(w);
    save_wire_names(w);
    disk_->post(std::move(w.buf()), saved.msgs);
}

// The board's number for each type here, so writes made before the next Welcome still name their types.
void Client::save_wire_names(Writer& w) const {
    std::vector<std::pair<TypeId, TypeId>> names;
    for (TypeId t = 0; t < s_.wire_of.n; ++t)
        if (s_.wire_of[t] != kNoType) names.push_back({t, s_.wire_of[t]});
    w.u32(uint32_t(names.size()));
    for (auto [local, wire] : names) {
        w.u32(local);
        w.u32(wire);
    }
}

bool Client::load_wire_names(Reader& r, std::vector<std::pair<TypeId, TypeId>>& names) {
    for (uint32_t i = 0, n = r.u32(); i < n && !r.failed(); ++i) {
        TypeId local = r.u32();
        names.push_back({local, r.u32()});
    }
    return !r.failed();
}

// Reported once when writing starts to fail, acknowledging nothing new until a write succeeds.
void Client::report_disk_failure() {
    int err = disk_->failure();
    if (err && !disk_failing_)
        w_.report("sync: the session file %s/session could not be written (%s); the node keeps what this iPad has not acknowledged", storage_.c_str(),
                  std::strerror(err));
    disk_failing_ = err != 0;
}

// Restores the last run's session and unsent changes, continuing where the saved world stopped.
void Client::restore() {
    if (storage_.empty()) return;
    ::mkdir(storage_.c_str(), 0755);
    std::string path = storage_ + "/session";
    std::vector<std::byte> data;
    uint64_t node_msgs = 0;
    if (read_all(path, data)) {
        Reader r(data);
        bool ok = r.u32() == kSessionMagic;
        uint16_t device = r.u16();
        uint64_t run = r.u64(), board = r.u64(), applied = r.u64(), through = r.u64(), resume_base = r.u64();
        uint32_t resume_next = r.u32();
        Id viewer = r.id();
        uint64_t next_request = r.u64();
        node_msgs = r.u64();
        uint64_t seal = r.u64();
        uint32_t n = r.u32();
        std::vector<std::pair<Id, uint32_t>> releases;
        for (uint32_t i = 0; i < n && !r.failed(); ++i) {
            Id id = r.id();
            releases.push_back({id, r.u32()});
        }
        Batches batches;
        MessageLog msgs;
        std::vector<std::pair<TypeId, TypeId>> wire_names;
        ok = ok && !r.failed() && batches.load(r) && msgs.load(r) && load_wire_names(r, wire_names);
        if (ok) {
            for (auto [local, wire] : wire_names)
                if (local < s_.type_count()) s_.map_wire(local, wire);
            s_.device = device;
            session_.run = run;
            session_.board = board;
            set_applied(applied);
            session_.through = through;
            session_.resume_base = resume_base;
            session_.resume_next = resume_next;
            session_.viewer = viewer;
            w_.resume_requests(next_request);
            from_node_.msgs = from_node_.acked = node_msgs;
            from_node_.saved = FromNode::Mark{0, node_msgs, through, applied, resume_base, resume_next};
            outbox_.releases = std::move(releases);
            outbox_.seal = seal;
            outbox_.saved_seal = world_seal();
            outbox_.batches = std::move(batches);
            outbox_.msgs = std::move(msgs);
            track_outbox();
        } else {
            node_msgs = 0;
            w_.report("sync: the session file in %s is damaged; this device rejoins from scratch", storage_.c_str());
        }
    }
    disk_ = std::make_unique<Disk>(path, node_msgs);
}

} // namespace dv::sync
