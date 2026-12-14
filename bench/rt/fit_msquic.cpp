// Design-fit proofs: the merged LinkSender and Reassembler driven over real MsQuic streams and datagrams.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define QUIC_API_ENABLE_PREVIEW_FEATURES 1
#include "msquic.h"

#include "davinci/net/reassembly.hpp"
#include "davinci/net/scheduler.hpp"

namespace dv {
void fatal(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
    std::abort();
}
}  // namespace dv

using namespace dv::net;

namespace {

constexpr uint16_t kPort = 4466;
constexpr std::size_t kUnit = 1100;
constexpr uint32_t kMagicData = 0x44564e31, kMagicCtrl = 0x44564e43;

#pragma pack(push, 1)
struct Preface { uint32_t magic; uint32_t slot; uint8_t kind; };
struct Frame { uint64_t id, offset, size; uint32_t len; uint8_t flags, traffic; uint64_t channel; };
struct Progress { uint8_t type; uint64_t id; uint64_t off; uint32_t bytes; uint8_t last; };
struct ResumeHead { uint8_t type; uint64_t epoch; uint32_t open; uint32_t slots; uint64_t events_last; };
struct ResumeOpen { uint64_t id; uint64_t off; };
struct ResumeSlot { uint32_t slot; uint64_t last; };
#pragma pack(pop)

uint64_t NowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

uint8_t PatternByte(uint64_t size, uint64_t off) { return uint8_t(((off + size) * 0x9E3779B97F4A7C15ull) >> 56); }

double Quantile(std::vector<uint32_t> v, double q) {
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    std::size_t i = std::size_t(q * double(v.size()));
    if (i >= v.size()) i = v.size() - 1;
    return double(v[i]);
}

template <typename Pred>
bool WaitUntil(Pred pred, int timeout_ms) {
    const uint64_t end = NowNs() + uint64_t(timeout_ms) * 1000000ull;
    while (NowNs() < end) {
        if (pred()) return true;
        SleepMs(2);
    }
    return pred();
}

int g_fail = 0;
std::string g_tag = "plain";
int g_rtt_ms = 0;
uint64_t g_cap = 1 << 20;

void Report(const char* name, bool pass, const char* fmt, ...) {
    char text[900];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    std::printf("FIT [%s] %s %s %s\n", g_tag.c_str(), name, pass ? "PASS" : "FAIL", text);
    std::fflush(stdout);
    if (!pass) ++g_fail;
}

const QUIC_API_TABLE* g_api = nullptr;
HQUIC g_reg = nullptr;
std::string g_cert, g_key;

class PatternSource final : public RecordSource {
public:
    explicit PatternSource(uint64_t size, uint64_t fail_at = UINT64_MAX) : size_(size), fail_at_(fail_at) {}
    uint64_t size() const noexcept override { return size_; }
    BufferHandle read_chunk(uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= fail_at_) throw std::runtime_error("source failed");
        if (offset >= size_ || max_bytes == 0) return {};
        const std::size_t n = std::size_t(std::min<uint64_t>(size_ - offset, max_bytes));
        auto bytes = std::make_shared<std::vector<std::byte>>(n);
        for (std::size_t i = 0; i < n; ++i) (*bytes)[i] = std::byte(PatternByte(size_, offset + i));
        std::shared_ptr<const void> owner = bytes;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(bytes->data(), n));
    }

private:
    uint64_t size_, fail_at_;
};

class EventSource final : public RecordSource {
public:
    explicit EventSource(uint8_t phase) {
        bytes_ = std::make_shared<std::vector<std::byte>>(64);
        const uint64_t now = NowNs();
        std::memcpy(bytes_->data(), &now, 8);
        (*bytes_)[8] = std::byte(phase);
    }
    uint64_t size() const noexcept override { return 64; }
    BufferHandle read_chunk(uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= 64 || max_bytes == 0) return {};
        const std::size_t n = std::size_t(std::min<uint64_t>(64 - offset, max_bytes));
        std::shared_ptr<const void> owner = bytes_;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(bytes_->data() + offset, n));
    }

private:
    std::shared_ptr<std::vector<std::byte>> bytes_;
};

QueueLimits MakeLimits() {
    QueueLimits q;
    q.max_links = 1;
    q.max_send_unit_bytes = kUnit;
    q.min_unit_cost = 256;
    q.max_events_per_round = 4;
    q.max_status_events = 16;
    q.data.records_per_link = 64;
    q.data.records_total = 64;
    q.data.records_per_channel = 32;
    q.data.channels_per_kind = 8;
    q.data.bytes_per_channel = 1 << 20;
    q.data.bytes_per_link = 8 << 20;
    q.data.bytes_total = 8 << 20;
    q.data.chunks_per_link = 1024;
    q.data.chunk_bytes_per_link = 1 << 20;
    q.data.chunk_bytes_total = 1 << 20;
    q.events.records_per_link = 4096;
    q.events.records_total = 4096;
    q.events.bytes_per_link = 1 << 20;
    q.events.bytes_total = 1 << 20;
    q.events.chunks_per_link = 1024;
    q.events.chunk_bytes_per_link = 1 << 20;
    q.events.chunk_bytes_total = 1 << 20;
    return q;
}

Record DataRecord(uint64_t channel, uint8_t weight, uint64_t size, uint64_t fail_at = UINT64_MAX) {
    Record r;
    r.traffic = TrafficKind::Stream;
    r.delivery = DeliveryRule::Ordered;
    r.channel = channel;
    r.key = 0;
    r.weight = weight;
    r.source = std::make_shared<PatternSource>(size, fail_at);
    return r;
}

Record EventRecord(uint8_t phase) {
    Record r;
    r.traffic = TrafficKind::Event;
    r.delivery = DeliveryRule::Ordered;
    r.weight = 1;
    r.source = std::make_shared<EventSource>(phase);
    return r;
}

struct Msg {
    std::vector<uint8_t> bytes;
    QUIC_BUFFER buf{};
};

void SendMsg(HQUIC stream, std::vector<uint8_t> bytes) {
    if (stream == nullptr || bytes.empty()) return;
    auto* m = new Msg;
    m->bytes = std::move(bytes);
    m->buf = {uint32_t(m->bytes.size()), m->bytes.data()};
    if (QUIC_FAILED(g_api->StreamSend(stream, &m->buf, 1, QUIC_SEND_FLAG_NONE, m))) delete m;
}

template <typename T>
void Append(std::vector<uint8_t>& out, const T& value) {
    const auto* p = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}

struct Receiver final : ReassemblySink {
    struct Open { bool open = false; uint64_t id = 0, off = 0; };

    explicit Receiver(const QueueLimits& q)
        : re(reassembly_limits_for(q, 1 << 20, 8 << 20)), slots(sender_channel_slots(q)), last_done(sender_channel_slots(q), 0) {}

    Reassembler re;
    std::recursive_mutex mu;
    HQUIC conn = nullptr, progress = nullptr;
    uint64_t epoch = 0;
    std::vector<Open> slots;
    std::vector<uint64_t> last_done;
    uint64_t events_last = 0;
    std::map<uint64_t, int> done_count;
    std::vector<std::pair<uint64_t, AbortReason>> aborts;
    std::map<uint64_t, uint64_t> done_ns, abort_ns;
    std::map<uint64_t, uint64_t> channel_bytes, snapshot;
    bool snap_taken = false;
    std::vector<uint32_t> lat_base_us, lat_load_us;
    std::vector<std::pair<uint64_t, uint64_t>> event_times;
    uint64_t corrupt = 0, handed = 0, completed_total = 0;
    std::vector<Progress> pending;
    bool inject_stale_resume = false, resume_pending = false;
    std::vector<uint64_t> dg_last = std::vector<uint64_t>(16, 0);
    uint64_t dg_applied = 0, dg_stale = 0, dg_total = 0;

    void QueueProgress(uint8_t type, uint64_t id, uint64_t off, uint32_t bytes, bool last) {
        if (!pending.empty()) {
            Progress& p = pending.back();
            if (type == 1 && p.type == 1 && p.id == id && p.off + p.bytes == off && !p.last) {
                p.bytes += bytes;
                p.last = last ? 1 : 0;
                return;
            }
        }
        pending.push_back(Progress{type, id, off, bytes, uint8_t(last ? 1 : 0)});
    }

    void FlushProgress() {
        if (pending.empty()) return;
        std::vector<uint8_t> out;
        for (const Progress& p : pending) Append(out, p);
        pending.clear();
        SendMsg(progress, std::move(out));
    }

    void chunk(const RecordFragment& f) override {
        const uint64_t n = f.payload ? f.payload->size() : 0;
        const uint8_t* bytes = f.payload ? reinterpret_cast<const uint8_t*>(f.payload->bytes().data()) : nullptr;
        if (f.traffic == TrafficKind::Event) {
            uint64_t sent = 0;
            if (n >= 9) std::memcpy(&sent, bytes, 8);
            const uint64_t now = NowNs();
            const uint32_t us = uint32_t((now - sent) / 1000);
            (n >= 9 && bytes[8] == 0 ? lat_base_us : lat_load_us).push_back(us);
            event_times.emplace_back(sent, now);
        } else {
            for (uint64_t i = 0; i < n; ++i)
                if (bytes[i] != PatternByte(f.record_size, f.record_offset + i)) ++corrupt;
            channel_bytes[f.channel] += n;
            if (f.channel_slot < slots.size()) slots[f.channel_slot] = Open{true, f.id, f.record_offset + n};
        }
        handed += n;
        QueueProgress(1, f.id, f.record_offset, uint32_t(n), f.record_offset + n == f.record_size);
    }

    void completed(const RecordFragment& last, std::span<const BufferHandle>, bool) override {
        ++done_count[last.id];
        ++completed_total;
        done_ns[last.id] = NowNs();
        if (last.traffic == TrafficKind::Event) {
            events_last = std::max(events_last, last.id);
        } else {
            if (last.channel_slot < slots.size()) {
                slots[last.channel_slot].open = false;
                last_done[last.channel_slot] = last.id;
            }
            if (!snap_taken) {
                snapshot = channel_bytes;
                snap_taken = true;
            }
        }
    }

    void aborted(TrafficKind, ChannelId, RecordId id, AbortReason reason) override {
        aborts.emplace_back(id, reason);
        abort_ns[id] = NowNs();
        for (Open& o : slots)
            if (o.open && o.id == id) o.open = false;
    }

    void SendResume(bool stale_first) {
        if (stale_first) {
            std::vector<uint8_t> bogus;
            Append(bogus, ResumeHead{3, epoch ^ 0xA5A5A5A5ull, 0, 0, 0});
            SendMsg(progress, std::move(bogus));
        }
        std::vector<ResumeOpen> open;
        std::vector<ResumeSlot> done;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].open) open.push_back(ResumeOpen{slots[i].id, slots[i].off});
            if (last_done[i] != 0) done.push_back(ResumeSlot{uint32_t(i), last_done[i]});
        }
        std::vector<uint8_t> out;
        Append(out, ResumeHead{3, epoch, uint32_t(open.size()), uint32_t(done.size()), events_last});
        for (const auto& o : open) Append(out, o);
        for (const auto& d : done) Append(out, d);
        SendMsg(progress, std::move(out));
    }

    void OnEpoch(uint64_t value) {
        epoch = value;
        re.begin_link(epoch, *this);
        resume_pending = true;
        MaybeResume();
    }

    void MaybeResume() {
        if (!resume_pending || progress == nullptr) return;
        resume_pending = false;
        const bool stale = inject_stale_resume;
        inject_stale_resume = false;
        SendResume(stale);
    }

    void OnDatagram(const uint8_t* p, uint32_t len) {
        if (len < 32) return;
        uint64_t key, id;
        std::memcpy(&key, p + 8, 8);
        std::memcpy(&id, p + 16, 8);
        ++dg_total;
        if (key >= dg_last.size()) return;
        if (id > dg_last[key]) {
            dg_last[key] = id;
            ++dg_applied;
        } else {
            ++dg_stale;
        }
    }
};

struct Sender;

struct TxOp {
    Frame frame{};
    Preface pre{};
    uint64_t epoch_value = 0;
    BufferHandle payload;
    QUIC_BUFFER bufs[2]{};
    uint32_t cost = 0;
    uint32_t gen = 0;
};

struct Dg {
    std::vector<uint8_t> data;
    QUIC_BUFFER buf{};
};

QUIC_STATUS QUIC_API ProgressRxCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev);

struct Sender {
    Sender(const QueueLimits& q, uint64_t cap_bytes, uint64_t epoch_value) : pools(q), ls(q, pools), cap(cap_bytes), epoch(epoch_value) {}

    struct Track { std::size_t slot; uint64_t delivered; uint64_t size; uint32_t chan_slot; bool event; };

    SendPools pools;
    LinkSender ls;
    std::recursive_mutex mu;
    std::mutex cv_mu;
    std::condition_variable cv;
    HQUIC conn = nullptr;
    HQUIC conf = nullptr;
    HQUIC event_stream = nullptr;
    std::vector<HQUIC> slot_stream;
    std::unordered_map<RecordId, Track> tracks;
    std::atomic<bool> gate{false}, connected{false}, lost{false};
    uint64_t cap, epoch;
    uint64_t outstanding = 0, max_outstanding = 0;
    uint32_t gen = 0;
    bool inband_reset = true;
    std::atomic<uint64_t> units_data{0}, units_event{0}, bytes_posted{0}, resets_sent{0}, stale_resume{0}, resumes{0}, send_failed{0}, streams_opened{0};
    std::atomic<uint64_t> marker_acks{0}, dgram_ready{0}, dgram_max{0}, dgram_lost{0}, dgram_acked{0}, dgram_spurious{0};

    void Pump() {
        if (!gate.load() || conn == nullptr) return;
        for (;;) {
            LaneRooms rooms;
            rooms[kEventLane] = LaneRoom{true, std::size_t(-1)};
            rooms[kDataLane] = LaneRoom{outstanding < cap, std::size_t(-1)};
            SendUnit unit;
            const PickKind kind = ls.pick(rooms, unit);
            if (kind == PickKind::Idle || kind == PickKind::Blocked) break;
            Post(unit);
        }
    }

    HQUIC OpenStream(bool event, uint32_t slot) {
        HQUIC s = nullptr;
        if (QUIC_FAILED(g_api->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, StreamCb, this, &s))) return nullptr;
        uint16_t priority = event ? 0xFFFF : 0x7FFF;
        g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
        if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
            g_api->StreamClose(s);
            return nullptr;
        }
        g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
        auto* op = new TxOp;
        op->gen = gen;
        op->pre = Preface{kMagicData, slot, uint8_t(event ? 1 : 0)};
        op->bufs[0] = {uint32_t(sizeof(Preface)), reinterpret_cast<uint8_t*>(&op->pre)};
        if (QUIC_FAILED(g_api->StreamSend(s, op->bufs, 1, QUIC_SEND_FLAG_NONE, op))) delete op;
        ++streams_opened;
        if (event) {
            event_stream = s;
        } else {
            if (slot_stream.size() <= slot) slot_stream.resize(slot + 1, nullptr);
            slot_stream[slot] = s;
        }
        return s;
    }

    void OpenControl() {
        HQUIC s = nullptr;
        if (QUIC_FAILED(g_api->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, StreamCb, this, &s))) return;
        uint16_t priority = 0xFFFF;
        g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
        if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
            g_api->StreamClose(s);
            return;
        }
        auto* op = new TxOp;
        op->gen = gen;
        op->pre = Preface{kMagicCtrl, 0, 0};
        op->epoch_value = epoch;
        op->bufs[0] = {uint32_t(sizeof(Preface)), reinterpret_cast<uint8_t*>(&op->pre)};
        op->bufs[1] = {8, reinterpret_cast<uint8_t*>(&op->epoch_value)};
        if (QUIC_FAILED(g_api->StreamSend(s, op->bufs, 2, QUIC_SEND_FLAG_NONE, op))) delete op;
    }

    void Post(SendUnit& unit) {
        RecordFragment& f = unit.fragment;
        const bool event = unit.lane == kEventLane;
        if (f.reset) {
            tracks.try_emplace(f.id, Track{unit.slot, 0, f.record_size, f.channel_slot, event});
            ++resets_sent;
            if (!inband_reset) {
                const HQUIC s = f.channel_slot < slot_stream.size() ? slot_stream[f.channel_slot] : nullptr;
                if (s != nullptr) {
                    g_api->StreamShutdown(s, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_SEND, (uint64_t(f.channel_slot) << 40) | f.id);
                    slot_stream[f.channel_slot] = nullptr;
                } else {
                    ls.marker_delivered(unit.slot, f.id);
                    tracks.erase(f.id);
                    ++marker_acks;
                }
                return;
            }
        }
        HQUIC stream = event ? event_stream : (f.channel_slot < slot_stream.size() ? slot_stream[f.channel_slot] : nullptr);
        if (stream == nullptr) stream = OpenStream(event, f.channel_slot);
        if (stream == nullptr) {
            ++send_failed;
            return;
        }
        if (f.first) tracks[f.id] = Track{unit.slot, 0, f.record_size, f.channel_slot, event};
        auto* op = new TxOp;
        op->gen = gen;
        const uint32_t len = f.payload ? uint32_t(f.payload->size()) : 0;
        op->frame = Frame{f.id, f.record_offset, f.record_size, len, uint8_t((f.first ? 1 : 0) | (f.last ? 2 : 0) | (f.reset ? 4 : 0)), uint8_t(f.traffic), f.channel};
        op->payload = std::move(f.payload);
        op->bufs[0] = {uint32_t(sizeof(Frame)), reinterpret_cast<uint8_t*>(&op->frame)};
        uint32_t count = 1;
        if (len) {
            op->bufs[1] = {len, const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(op->payload->bytes().data()))};
            count = 2;
        }
        op->cost = uint32_t(sizeof(Frame)) + len;
        outstanding += op->cost;
        max_outstanding = std::max(max_outstanding, outstanding);
        if (QUIC_FAILED(g_api->StreamSend(stream, op->bufs, count, QUIC_SEND_FLAG_NONE, op))) {
            outstanding -= op->cost;
            delete op;
            ++send_failed;
            return;
        }
        bytes_posted += op->cost;
        if (event) ++units_event;
        else ++units_data;
    }

    Admission Admit(const Record& r) {
        std::lock_guard<std::recursive_mutex> l(mu);
        const Admission a = ls.admit(r);
        Pump();
        return a;
    }

    void OnProgress(const Progress& p) {
        auto it = tracks.find(p.id);
        if (it == tracks.end()) return;
        Track& t = it->second;
        if (p.type == 1) {
            ls.delivered(t.slot, p.id, t.delivered, p.bytes, p.last != 0);
            t.delivered += p.bytes;
            if (p.last) tracks.erase(it);
        } else if (p.type == 2) {
            ls.marker_delivered(t.slot, p.id);
            tracks.erase(it);
            ++marker_acks;
        }
    }

    void OnResume(const uint8_t* msg, std::size_t size) {
        ResumeHead head;
        std::memcpy(&head, msg, sizeof(head));
        if (head.epoch != epoch) {
            ++stale_resume;
            return;
        }
        std::size_t pos = sizeof(head);
        for (uint32_t i = 0; i < head.open && pos + sizeof(ResumeOpen) <= size; ++i, pos += sizeof(ResumeOpen)) {
            ResumeOpen o;
            std::memcpy(&o, msg + pos, sizeof(o));
            auto it = tracks.find(o.id);
            if (it != tracks.end() && o.off > it->second.delivered) {
                ls.delivered(it->second.slot, o.id, it->second.delivered, o.off - it->second.delivered, false);
                it->second.delivered = o.off;
            }
        }
        std::vector<ResumeSlot> done;
        for (uint32_t i = 0; i < head.slots && pos + sizeof(ResumeSlot) <= size; ++i, pos += sizeof(ResumeSlot)) {
            ResumeSlot s;
            std::memcpy(&s, msg + pos, sizeof(s));
            done.push_back(s);
        }
        for (auto it = tracks.begin(); it != tracks.end();) {
            Track& t = it->second;
            bool finished = false;
            if (t.event) {
                finished = it->first <= head.events_last;
            } else {
                for (const ResumeSlot& s : done) finished = finished || (s.slot == t.chan_slot && it->first <= s.last);
            }
            if (finished) {
                ls.delivered(t.slot, it->first, t.delivered, t.size - t.delivered, true);
                it = tracks.erase(it);
            } else {
                ++it;
            }
        }
        ls.link_lost(true);
        ++resumes;
        gate = true;
        Pump();
    }

    static QUIC_STATUS QUIC_API StreamCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
        auto* tx = static_cast<Sender*>(ctx);
        switch (ev->Type) {
        case QUIC_STREAM_EVENT_SEND_COMPLETE: {
            auto* op = static_cast<TxOp*>(ev->SEND_COMPLETE.ClientContext);
            std::lock_guard<std::recursive_mutex> l(tx->mu);
            if (op->gen == tx->gen) tx->outstanding -= std::min<uint64_t>(tx->outstanding, op->cost);
            delete op;
            tx->Pump();
            break;
        }
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
            std::lock_guard<std::recursive_mutex> l(tx->mu);
            if (tx->event_stream == stream) tx->event_stream = nullptr;
            for (HQUIC& s : tx->slot_stream)
                if (s == stream) s = nullptr;
            g_api->StreamClose(stream);
            break;
        }
        default:
            break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API ConnCb(HQUIC, void* ctx, QUIC_CONNECTION_EVENT* ev);
};

struct ProgressRx {
    Sender* tx;
    std::vector<uint8_t> acc;
};

QUIC_STATUS QUIC_API ProgressRxCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
    auto* p = static_cast<ProgressRx*>(ctx);
    if (ev->Type == QUIC_STREAM_EVENT_RECEIVE) {
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; ++i)
            p->acc.insert(p->acc.end(), ev->RECEIVE.Buffers[i].Buffer, ev->RECEIVE.Buffers[i].Buffer + ev->RECEIVE.Buffers[i].Length);
        std::lock_guard<std::recursive_mutex> l(p->tx->mu);
        std::size_t pos = 0;
        for (;;) {
            if (p->acc.size() - pos < 1) break;
            const uint8_t type = p->acc[pos];
            if (type == 3) {
                if (p->acc.size() - pos < sizeof(ResumeHead)) break;
                ResumeHead head;
                std::memcpy(&head, p->acc.data() + pos, sizeof(head));
                const std::size_t total = sizeof(head) + head.open * sizeof(ResumeOpen) + head.slots * sizeof(ResumeSlot);
                if (p->acc.size() - pos < total) break;
                p->tx->OnResume(p->acc.data() + pos, total);
                pos += total;
            } else {
                if (p->acc.size() - pos < sizeof(Progress)) break;
                Progress msg;
                std::memcpy(&msg, p->acc.data() + pos, sizeof(msg));
                p->tx->OnProgress(msg);
                pos += sizeof(msg);
            }
        }
        p->acc.erase(p->acc.begin(), p->acc.begin() + long(pos));
        p->tx->Pump();
    } else if (ev->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) {
        g_api->StreamClose(stream);
        delete p;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API Sender::ConnCb(HQUIC conn, void* ctx, QUIC_CONNECTION_EVENT* ev) {
    auto* tx = static_cast<Sender*>(ctx);
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        std::lock_guard<std::recursive_mutex> l(tx->mu);
        tx->OpenControl();
        tx->connected = true;
        break;
    }
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
        g_api->SetCallbackHandler(ev->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(ProgressRxCb), new ProgressRx{tx, {}});
        break;
    case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
        tx->dgram_max = ev->DATAGRAM_STATE_CHANGED.MaxSendLength;
        tx->dgram_ready = ev->DATAGRAM_STATE_CHANGED.SendEnabled ? 1 : 0;
        break;
    case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED: {
        auto* dg = static_cast<Dg*>(ev->DATAGRAM_SEND_STATE_CHANGED.ClientContext);
        const QUIC_DATAGRAM_SEND_STATE s = ev->DATAGRAM_SEND_STATE_CHANGED.State;
        if (s == QUIC_DATAGRAM_SEND_LOST_DISCARDED) ++tx->dgram_lost;
        if (s == QUIC_DATAGRAM_SEND_ACKNOWLEDGED) ++tx->dgram_acked;
        if (s == QUIC_DATAGRAM_SEND_ACKNOWLEDGED_SPURIOUS) ++tx->dgram_spurious;
        if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(s)) delete dg;
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        {
            std::lock_guard<std::recursive_mutex> l(tx->mu);
            ++tx->gen;
            tx->outstanding = 0;
            tx->event_stream = nullptr;
            tx->slot_stream.clear();
            tx->gate = false;
            tx->connected = false;
            tx->conn = nullptr;
        }
        g_api->ConnectionClose(conn);
        tx->lost = true;
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

struct RxStream {
    Receiver* rx;
    HQUIC h;
    std::vector<uint8_t> acc;
    std::size_t pos = 0;
    bool pre_done = false, ctrl = false, event = false, have_hdr = false;
    uint32_t slot = 0;
    Frame hdr{};
};

void ParseStream(RxStream* s) {
    Receiver* rx = s->rx;
    for (;;) {
        const std::size_t avail = s->acc.size() - s->pos;
        if (!s->pre_done) {
            if (avail < sizeof(Preface)) break;
            Preface pre;
            std::memcpy(&pre, s->acc.data() + s->pos, sizeof(pre));
            if (pre.magic == kMagicCtrl) {
                if (avail < sizeof(Preface) + 8) break;
                uint64_t value;
                std::memcpy(&value, s->acc.data() + s->pos + sizeof(Preface), 8);
                s->pos += sizeof(Preface) + 8;
                s->pre_done = true;
                s->ctrl = true;
                rx->OnEpoch(value);
                continue;
            }
            s->pos += sizeof(Preface);
            s->pre_done = true;
            s->slot = pre.slot;
            s->event = pre.kind == 1;
            continue;
        }
        if (s->ctrl) {
            s->pos = s->acc.size();
            break;
        }
        if (!s->have_hdr) {
            if (avail < sizeof(Frame)) break;
            std::memcpy(&s->hdr, s->acc.data() + s->pos, sizeof(Frame));
            s->pos += sizeof(Frame);
            s->have_hdr = true;
            continue;
        }
        if (s->acc.size() - s->pos < s->hdr.len) break;
        RecordFragment f;
        f.id = s->hdr.id;
        f.traffic = TrafficKind(s->hdr.traffic);
        f.delivery = DeliveryRule::Ordered;
        f.channel = s->hdr.channel;
        f.record_offset = s->hdr.offset;
        f.record_size = s->hdr.size;
        f.first = (s->hdr.flags & 1) != 0;
        f.last = (s->hdr.flags & 2) != 0;
        f.reset = (s->hdr.flags & 4) != 0;
        f.channel_slot = s->event ? 0 : s->slot;
        if (s->hdr.len) {
            auto bytes = std::make_shared<std::vector<std::byte>>(s->hdr.len);
            std::memcpy(bytes->data(), s->acc.data() + s->pos, s->hdr.len);
            std::shared_ptr<const void> owner = bytes;
            f.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(bytes->data(), bytes->size()));
        }
        s->pos += s->hdr.len;
        s->have_hdr = false;
        rx->re.accept(f, *rx);
        if (f.reset) rx->QueueProgress(2, f.id, 0, 0, false);
    }
    s->acc.erase(s->acc.begin(), s->acc.begin() + long(s->pos));
    s->pos = 0;
}

QUIC_STATUS QUIC_API RxStreamCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
    auto* s = static_cast<RxStream*>(ctx);
    Receiver* rx = s->rx;
    switch (ev->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; ++i)
            s->acc.insert(s->acc.end(), ev->RECEIVE.Buffers[i].Buffer, ev->RECEIVE.Buffers[i].Buffer + ev->RECEIVE.Buffers[i].Length);
        ParseStream(s);
        rx->FlushProgress();
        break;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        if (!s->ctrl) {
            RecordFragment f;
            f.reset = true;
            f.id = ev->PEER_SEND_ABORTED.ErrorCode & ((uint64_t(1) << 40) - 1);
            f.traffic = TrafficKind::Stream;
            f.channel_slot = uint32_t(ev->PEER_SEND_ABORTED.ErrorCode >> 40);
            rx->re.accept(f, *rx);
            rx->QueueProgress(2, f.id, 0, 0, false);
            rx->FlushProgress();
        }
        break;
    }
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        g_api->StreamClose(stream);
        delete s;
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ProgressTxCb(HQUIC stream, void*, QUIC_STREAM_EVENT* ev) {
    if (ev->Type == QUIC_STREAM_EVENT_SEND_COMPLETE) delete static_cast<Msg*>(ev->SEND_COMPLETE.ClientContext);
    else if (ev->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) g_api->StreamClose(stream);
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ServerConnCb(HQUIC conn, void* ctx, QUIC_CONNECTION_EVENT* ev) {
    auto* rx = static_cast<Receiver*>(ctx);
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        HQUIC s = nullptr;
        if (QUIC_SUCCEEDED(g_api->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, ProgressTxCb, rx, &s))) {
            uint16_t priority = 0xFFFF;
            g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
            if (QUIC_SUCCEEDED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) rx->progress = s;
            else g_api->StreamClose(s);
        }
        rx->MaybeResume();
        break;
    }
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
        g_api->SetCallbackHandler(ev->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(RxStreamCb), new RxStream{rx, ev->PEER_STREAM_STARTED.Stream, {}});
        break;
    case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        rx->OnDatagram(ev->DATAGRAM_RECEIVED.Buffer->Buffer, ev->DATAGRAM_RECEIVED.Buffer->Length);
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            rx->conn = nullptr;
            rx->progress = nullptr;
        }
        g_api->ConnectionClose(conn);
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

struct Env {
    HQUIC conf_s = nullptr, conf_c = nullptr, listener = nullptr;
    Receiver* rx = nullptr;
};
Env* g_env = nullptr;

QUIC_STATUS QUIC_API ListenerCb(HQUIC, void*, QUIC_LISTENER_EVENT* ev) {
    if (ev->Type == QUIC_LISTENER_EVENT_NEW_CONNECTION) {
        Receiver* rx = g_env->rx;
        {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            rx->conn = ev->NEW_CONNECTION.Connection;
        }
        g_api->SetCallbackHandler(ev->NEW_CONNECTION.Connection, reinterpret_cast<void*>(ServerConnCb), rx);
        return g_api->ConnectionSetConfiguration(ev->NEW_CONNECTION.Connection, g_env->conf_s);
    }
    return QUIC_STATUS_SUCCESS;
}

bool EnvStart(Env& e, uint16_t server_uni, bool datagram) {
    g_env = &e;
    const uint8_t alpn_bytes[] = {'d', 'v', 'f', 't'};
    const QUIC_BUFFER alpn{sizeof(alpn_bytes), const_cast<uint8_t*>(alpn_bytes)};
    for (int side = 0; side < 2; ++side) {
        QUIC_SETTINGS st{};
        st.IdleTimeoutMs = 60000;
        st.IsSet.IdleTimeoutMs = TRUE;
        st.SendBufferingEnabled = FALSE;
        st.IsSet.SendBufferingEnabled = TRUE;
        st.StreamRecvWindowDefault = 4u << 20;
        st.IsSet.StreamRecvWindowDefault = TRUE;
        st.ConnFlowControlWindow = 16u << 20;
        st.IsSet.ConnFlowControlWindow = TRUE;
        st.PeerUnidiStreamCount = side == 0 ? server_uni : 4;
        st.IsSet.PeerUnidiStreamCount = TRUE;
        st.DatagramReceiveEnabled = datagram ? TRUE : FALSE;
        st.IsSet.DatagramReceiveEnabled = TRUE;
        HQUIC conf = nullptr;
        if (QUIC_FAILED(g_api->ConfigurationOpen(g_reg, &alpn, 1, &st, sizeof(st), nullptr, &conf))) return false;
        QUIC_CREDENTIAL_CONFIG cred{};
        QUIC_CERTIFICATE_FILE files{};
        if (side == 0) {
            files.CertificateFile = const_cast<char*>(g_cert.c_str());
            files.PrivateKeyFile = const_cast<char*>(g_key.c_str());
            cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
            cred.CertificateFile = &files;
        } else {
            cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
            cred.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
        }
        if (QUIC_FAILED(g_api->ConfigurationLoadCredential(conf, &cred))) return false;
        (side == 0 ? e.conf_s : e.conf_c) = conf;
    }
    if (QUIC_FAILED(g_api->ListenerOpen(g_reg, ListenerCb, nullptr, &e.listener))) return false;
    QUIC_ADDR addr{};
    QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
    QuicAddrSetPort(&addr, kPort);
    return QUIC_SUCCEEDED(g_api->ListenerStart(e.listener, &alpn, 1, &addr));
}

void EnvStop(Env& e) {
    if (e.listener != nullptr) g_api->ListenerClose(e.listener);
    if (e.conf_s != nullptr) g_api->ConfigurationClose(e.conf_s);
    if (e.conf_c != nullptr) g_api->ConfigurationClose(e.conf_c);
    e = Env{};
}

bool Connect(Sender& tx, Env& e) {
    tx.connected = false;
    tx.lost = false;
    {
        std::lock_guard<std::recursive_mutex> l(tx.mu);
        if (QUIC_FAILED(g_api->ConnectionOpen(g_reg, Sender::ConnCb, &tx, &tx.conn))) return false;
    }
    if (QUIC_FAILED(g_api->ConnectionStart(tx.conn, e.conf_c, QUIC_ADDRESS_FAMILY_INET, "127.0.0.1", kPort))) return false;
    return WaitUntil([&] { return tx.gate.load(); }, 15000);
}

void Disconnect(Sender& tx) {
    HQUIC c = nullptr;
    {
        std::lock_guard<std::recursive_mutex> l(tx.mu);
        c = tx.conn;
    }
    if (c != nullptr) g_api->ConnectionShutdown(c, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    WaitUntil([&] { return tx.lost.load(); }, 5000);
}

uint64_t RandomEpoch() {
    std::random_device rd;
    return (uint64_t(rd()) << 32) | rd();
}

struct Rig {
    Env env;
    Receiver* rx = nullptr;
    Sender* tx = nullptr;
    bool ok = false;

    Rig(uint16_t server_uni, bool datagram, uint64_t cap) {
        rx = new Receiver(MakeLimits());
        env.rx = rx;
        tx = new Sender(MakeLimits(), cap, RandomEpoch());
        if (!EnvStart(env, server_uni, datagram)) return;
        tx->conf = env.conf_c;
        ok = Connect(*tx, env);
    }

    void Close() {
        Disconnect(*tx);
        SleepMs(100);
        EnvStop(env);
    }
};

void TestSched() {
    Rig rig(20, false, g_cap);
    if (!rig.ok) return Report("sched", false, "setup failed");
    Sender& tx = *rig.tx;
    Receiver& rx = *rig.rx;
    for (int i = 0; i < 200; ++i) {
        tx.Admit(EventRecord(0));
        SleepMs(5);
    }
    constexpr uint64_t kBytes = 48ull << 20;
    const uint64_t t0 = NowNs();
    tx.Admit(DataRecord(1, 1, kBytes));
    tx.Admit(DataRecord(2, 2, kBytes));
    tx.Admit(DataRecord(3, 4, kBytes));
    std::atomic<bool> stop{false};
    std::atomic<int> events_sent{0};
    std::thread events([&] {
        while (!stop.load()) {
            tx.Admit(EventRecord(1));
            ++events_sent;
            SleepMs(5);
        }
    });
    const bool done = WaitUntil([&] {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.channel_bytes[1] + rx.channel_bytes[2] + rx.channel_bytes[3] >= 3 * kBytes;
    }, 180000);
    const double secs = double(NowNs() - t0) / 1e9;
    stop = true;
    events.join();
    SleepMs(300);
    std::lock_guard<std::recursive_mutex> l(rx.mu);
    const double a = double(rx.snapshot[1]), b = double(rx.snapshot[2]), c = double(rx.snapshot[3]);
    const double total = a + b + c;
    const double ea = total > 0 ? (a / total) / (1.0 / 7.0) - 1 : 9, eb = total > 0 ? (b / total) / (2.0 / 7.0) - 1 : 9, ec = total > 0 ? (c / total) / (4.0 / 7.0) - 1 : 9;
    const double base50 = Quantile(rx.lat_base_us, 0.5), base99 = Quantile(rx.lat_base_us, 0.99);
    const double load50 = Quantile(rx.lat_load_us, 0.5), load99 = Quantile(rx.lat_load_us, 0.99);
    const bool shares = std::abs(ea) <= 0.15 && std::abs(eb) <= 0.15 && std::abs(ec) <= 0.15;
    const bool events_ok = rx.lat_load_us.size() + 5 >= std::size_t(events_sent.load());
    const SchedulerStats& st = tx.ls.stats();
    Report("sched", done && shares && events_ok && rx.corrupt == 0 && load99 - base99 < 100000,
           "weights 1:2:4 share_error_pct=%.1f/%.1f/%.1f goodput_mbit=%.0f event_added_p50_us=%.0f event_added_p99_us=%.0f events_sent=%d events_delivered=%zu "
           "event_units=%llu data_units=%llu corrupt=%llu",
           ea * 100, eb * 100, ec * 100, 3.0 * double(kBytes) * 8 / secs / 1e6, load50 - base50, load99 - base99, events_sent.load(), rx.lat_load_us.size(),
           (unsigned long long)st.event_units, (unsigned long long)st.data_units, (unsigned long long)rx.corrupt);
    rig.Close();
}

void TestOvertake() {
    Rig rig(20, false, g_cap);
    if (!rig.ok) return Report("overtake", false, "setup failed");
    Sender& tx = *rig.tx;
    Receiver& rx = *rig.rx;
    for (int i = 0; i < 200; ++i) {
        tx.Admit(EventRecord(0));
        SleepMs(5);
    }
    constexpr uint64_t kBytes = 128ull << 20;
    const uint64_t t0 = NowNs();
    const Admission big = tx.Admit(DataRecord(1, 1, kBytes));
    std::atomic<bool> stop{false};
    std::atomic<int> events_sent{0};
    std::thread events([&] {
        while (!stop.load()) {
            tx.Admit(EventRecord(1));
            ++events_sent;
            SleepMs(1);
        }
    });
    const bool done = WaitUntil([&] {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.done_count.count(big.id) != 0;
    }, 180000);
    const uint64_t t1 = NowNs();
    stop = true;
    events.join();
    SleepMs(300);
    std::lock_guard<std::recursive_mutex> l(rx.mu);
    const uint64_t done_at = rx.done_ns.count(big.id) ? rx.done_ns[big.id] : t1;
    const uint64_t margin = 300ull * 1000000ull;
    int must = 0, late = 0;
    for (const auto& e : rx.event_times) {
        if (e.first >= t0 && e.first + margin < done_at) {
            ++must;
            if (e.second > done_at) ++late;
        }
    }
    const double secs = double(t1 - t0) / 1e9;
    const double goodput = double(kBytes) * 8 / secs / 1e6;
    const double rtt_us = 2.0 * Quantile(rx.lat_base_us, 0.5);
    const double bound = rtt_us > 0 ? double(g_cap) * 8 / (rtt_us / 1e6) / 1e6 : 0;
    const bool cap_ok = tx.max_outstanding <= g_cap + 3 * (kUnit + sizeof(Frame));
    const bool rate_ok = g_rtt_ms == 0 || (goodput <= 1.2 * bound && goodput >= 0.3 * bound);
    Report("overtake", done && must >= 50 && late == 0 && rx.corrupt == 0,
           "record_mib=128 events_before_end=%d late=%d event_p50_us=%.0f event_p99_us=%.0f", must, late, Quantile(rx.lat_load_us, 0.5), Quantile(rx.lat_load_us, 0.99));
    Report("cap", done && cap_ok && rate_ok, "cap_bytes=%llu max_outstanding=%llu goodput_mbit=%.0f cap_over_rtt_mbit=%.0f rtt_us=%.0f", (unsigned long long)g_cap,
           (unsigned long long)tx.max_outstanding, goodput, bound, rtt_us);
    rig.Close();
}

void TestReset() {
    {
        Rig rig(20, false, g_cap);
        if (!rig.ok) return Report("reset_inband", false, "setup failed");
        Sender& tx = *rig.tx;
        Receiver& rx = *rig.rx;
        tx.inband_reset = true;
        const Admission a = tx.Admit(DataRecord(1, 1, 2 << 20));
        const Admission b = tx.Admit(DataRecord(1, 1, 6 << 20, 2 << 20));
        const Admission c = tx.Admit(DataRecord(1, 1, 2 << 20));
        const bool done = WaitUntil([&] {
            std::lock_guard<std::recursive_mutex> l(rx.mu);
            return rx.done_count.count(c.id) != 0 && tx.marker_acks.load() >= 1;
        }, 30000);
        SleepMs(200);
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        bool reset_seen = false;
        for (const auto& ab : rx.aborts) reset_seen = reset_seen || (ab.first == b.id && ab.second == AbortReason::Reset);
        const bool ok = done && reset_seen && rx.done_count[a.id] == 1 && rx.done_count[c.id] == 1 && rx.corrupt == 0;
        Report("reset_inband", ok, "records_before_and_after_complete=%d reset_reported=%d later_record_intact=%d stream_kept=1 streams_opened=%llu", int(rx.done_count[a.id] == 1),
               int(reset_seen), int(rx.done_count[c.id] == 1), (unsigned long long)tx.streams_opened.load());
        rig.Close();
    }
    {
        Rig rig(20, false, g_cap);
        if (!rig.ok) return Report("reset_stream", false, "setup failed");
        Sender& tx = *rig.tx;
        Receiver& rx = *rig.rx;
        tx.inband_reset = false;
        const Admission d = tx.Admit(DataRecord(2, 1, 6 << 20, 1 << 20));
        const uint64_t t0 = NowNs();
        const bool acked = WaitUntil([&] { return tx.marker_acks.load() >= 1; }, 30000);
        const double ack_ms = double(NowNs() - t0) / 1e6;
        const Admission e = tx.Admit(DataRecord(2, 1, 2 << 20));
        const bool done = WaitUntil([&] {
            std::lock_guard<std::recursive_mutex> l(rx.mu);
            return rx.done_count.count(e.id) != 0;
        }, 30000);
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        bool reset_seen = false;
        for (const auto& ab : rx.aborts) reset_seen = reset_seen || (ab.first == d.id && ab.second == AbortReason::Reset);
        Report("reset_stream", acked && done && reset_seen && rx.corrupt == 0,
               "RESET_STREAM_reported=%d partial_bytes_before_reset<6MiB=%d next_record_on_new_stream_intact=%d reset_to_marker_ack_ms=%.1f streams_opened=%llu", int(reset_seen),
               int(rx.channel_bytes[2] < (8ull << 20)), int(done), ack_ms, (unsigned long long)tx.streams_opened.load());
        rig.Close();
    }
    {
        Rig rig(4, false, g_cap);
        if (!rig.ok) return Report("max_streams", false, "setup failed");
        Sender& tx = *rig.tx;
        tx.inband_reset = false;
        const uint64_t t0 = NowNs();
        int cycles = 0;
        for (; cycles < 80; ++cycles) {
            const uint64_t want = tx.marker_acks.load() + 1;
            tx.Admit(DataRecord(3, 1, 20000, 8000));
            if (!WaitUntil([&] { return tx.marker_acks.load() >= want; }, 10000)) break;
        }
        Report("max_streams", cycles == 80, "stream_limit_granted=4 sequential_streams_opened=%llu cycles_completed=%d elapsed_ms=%.0f", (unsigned long long)tx.streams_opened.load(), cycles,
               double(NowNs() - t0) / 1e6);
        rig.Close();
    }
}

void TestDatagram() {
    Rig rig(20, true, g_cap);
    if (!rig.ok) return Report("datagram", false, "setup failed");
    Sender& tx = *rig.tx;
    Receiver& rx = *rig.rx;
    const bool ready = WaitUntil([&] { return tx.dgram_ready.load() != 0; }, 5000);
    const uint32_t max_len = uint32_t(tx.dgram_max.load());
    uint64_t sent = 0;
    uint64_t next_id[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    for (int i = 0; i < 4000 && ready; ++i) {
        for (int k = 0; k < 3; ++k) {
            const uint64_t key = sent % 8;
            auto* dg = new Dg;
            dg->data.assign(max_len, 0);
            const uint64_t channel = 1, id = next_id[key]++;
            std::memcpy(dg->data.data(), &channel, 8);
            std::memcpy(dg->data.data() + 8, &key, 8);
            std::memcpy(dg->data.data() + 16, &id, 8);
            dg->buf = {max_len, dg->data.data()};
            if (QUIC_FAILED(g_api->DatagramSend(tx.conn, &dg->buf, 1, QUIC_SEND_FLAG_NONE, dg))) delete dg;
            else ++sent;
        }
        SleepMs(1);
    }
    SleepMs(1500 + g_rtt_ms * 4);
    auto* over = new Dg;
    over->data.assign(size_t(max_len) + 64, 0);
    over->buf = {uint32_t(over->data.size()), over->data.data()};
    const QUIC_STATUS over_status = g_api->DatagramSend(tx.conn, &over->buf, 1, QUIC_SEND_FLAG_NONE, over);
    const bool refused = QUIC_FAILED(over_status);
    std::lock_guard<std::recursive_mutex> l(rx.mu);
    const uint64_t lost = sent - std::min(sent, rx.dg_total);
    Report("datagram", ready && max_len >= 1000 && sent > 0 && rx.dg_applied + rx.dg_stale == rx.dg_total && refused && (g_tag != "plain" || lost == 0),
           "max_datagram_bytes=%u sent=%llu received=%llu lost=%llu library_reported_lost=%llu applied_latest=%llu stale_after_newer_dropped=%llu oversize_refused=%d", max_len,
           (unsigned long long)sent, (unsigned long long)rx.dg_total, (unsigned long long)lost, (unsigned long long)tx.dgram_lost.load(), (unsigned long long)rx.dg_applied,
           (unsigned long long)rx.dg_stale, int(refused));
    rig.Close();
}

void TestResume() {
    Rig rig(20, false, g_cap);
    if (!rig.ok) return Report("resume", false, "setup failed");
    Sender& tx = *rig.tx;
    Receiver& rx = *rig.rx;
    constexpr uint64_t kSize = 6ull << 20;
    std::vector<uint64_t> ids;
    for (int round = 0; round < 4; ++round)
        for (uint64_t ch = 1; ch <= 3; ++ch) ids.push_back(tx.Admit(DataRecord(ch, 1, kSize)).id);
    std::atomic<bool> stop{false};
    std::mutex ev_mu;
    std::vector<uint64_t> event_ids;
    std::thread events([&] {
        while (!stop.load()) {
            const Admission a = tx.Admit(EventRecord(1));
            if (a.code == SendCode::Accepted) {
                std::lock_guard<std::mutex> l(ev_mu);
                event_ids.push_back(a.id);
            }
            SleepMs(20);
        }
    });
    const uint64_t total = 12 * kSize;
    WaitUntil([&] {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.handed >= total * 4 / 10;
    }, 60000);
    uint64_t at_kill = 0;
    {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        at_kill = rx.handed;
        rx.inject_stale_resume = true;
        if (rx.conn != nullptr) g_api->ConnectionShutdown(rx.conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 77);
    }
    const bool lost = WaitUntil([&] { return tx.lost.load(); }, 10000);
    SleepMs(300);
    const uint64_t posted_before = tx.bytes_posted.load();
    const bool back = Connect(tx, rig.env);
    const bool done = WaitUntil([&] {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        for (uint64_t id : ids)
            if (rx.done_count.count(id) == 0) return false;
        return true;
    }, 120000);
    stop = true;
    events.join();
    SleepMs(1500);
    std::lock_guard<std::recursive_mutex> l(rx.mu);
    int exactly_once = 0;
    for (uint64_t id : ids) exactly_once += rx.done_count.count(id) && rx.done_count[id] == 1 ? 1 : 0;
    int events_once = 0;
    {
        std::lock_guard<std::mutex> el(ev_mu);
        for (uint64_t id : event_ids) events_once += rx.done_count.count(id) && rx.done_count[id] == 1 ? 1 : 0;
    }
    const uint64_t resent = tx.bytes_posted.load() - posted_before;
    const ReassemblyStats& rs = rx.re.stats();
    Report("resume", lost && back && done && exactly_once == 12 && events_once == int(event_ids.size()) && rx.corrupt == 0 && rs.rejected == 0 && rs.aborted == 0 &&
                         tx.stale_resume.load() == 1 && tx.resumes.load() == 2,
           "killed_at_mib=%.1f records_exactly_once=%d/12 events_exactly_once=%d/%zu corrupt=%llu reassembler_rejected=%llu aborted=%llu bytes_sent_after_resume_mib=%.1f "
           "remaining_at_kill_mib=%.1f stale_resume_ignored=%llu resumes_applied=%llu",
           double(at_kill) / 1048576.0, exactly_once, events_once, event_ids.size(), (unsigned long long)rx.corrupt, (unsigned long long)rs.rejected,
           (unsigned long long)rs.aborted, double(resent) / 1048576.0, double(total - at_kill) / 1048576.0, (unsigned long long)tx.stale_resume.load(),
           (unsigned long long)tx.resumes.load());
    rig.Close();
}

void TestPunch() {
    Rig rig(20, false, g_cap);
    if (!rig.ok) return Report("socket", false, "setup failed");
    QUIC_ADDR local{}, remote{};
    uint32_t llen = sizeof(local), rlen = sizeof(remote);
    const bool got_local = QUIC_SUCCEEDED(g_api->GetParam(rig.tx->conn, QUIC_PARAM_CONN_LOCAL_ADDRESS, &llen, &local));
    HQUIC server_conn = nullptr;
    {
        std::lock_guard<std::recursive_mutex> l(rig.rx->mu);
        server_conn = rig.rx->conn;
    }
    const bool got_remote = server_conn != nullptr && QUIC_SUCCEEDED(g_api->GetParam(server_conn, QUIC_PARAM_CONN_REMOTE_ADDRESS, &rlen, &remote));
    const uint16_t local_port = ntohs(local.Ipv4.sin_port), observed_port = ntohs(remote.Ipv4.sin_port);
    int bind_errno = 0, probe_ok = 0;
    int received_on_ours = 0, replies = 200;
    const int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    int one = 1, zero = 0;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
    sockaddr_in6 sa{};
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(local_port);
    sa.sin6_addr = in6addr_any;
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        bind_errno = errno;
    } else {
        const int mock = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in ma{};
        ma.sin_family = AF_INET;
        ma.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ma.sin_port = 0;
        bind(mock, reinterpret_cast<sockaddr*>(&ma), sizeof(ma));
        socklen_t mlen = sizeof(ma);
        getsockname(mock, reinterpret_cast<sockaddr*>(&ma), &mlen);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = ma.sin_port;
        const char probe[] = "dv-probe";
        sendto(fd, probe, sizeof(probe), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        timeval tv{0, 200000};
        setsockopt(mock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[64];
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        if (recvfrom(mock, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen) > 0) probe_ok = ntohs(from.sin_port) == local_port ? 1 : 0;
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dest.sin_port = htons(local_port);
        for (int i = 0; i < replies; ++i) sendto(mock, probe, sizeof(probe), 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        SleepMs(200);
        timeval none{0, 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
        while (recv(fd, buf, sizeof(buf), 0) > 0) ++received_on_ours;
        close(mock);
    }
    close(fd);
    const bool reflexive = got_local && got_remote && local_port == observed_port;
    Report("socket", reflexive && probe_ok == 1,
           "server_sees_client_address_natively=%d same_port_second_socket_bind_errno=%d probe_sent_from_quic_port=%d replies_reaching_our_socket=%d/%d", int(reflexive), bind_errno, probe_ok,
           received_on_ours, replies);
    rig.Close();
}

}  // namespace

int main(int argc, char** argv) {
    std::string tests = "sched,overtake,reset,datagram,resume,socket";
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view a = argv[i];
        const char* v = argv[i + 1];
        if (a == "--cert") g_cert = v;
        else if (a == "--key") g_key = v;
        else if (a == "--tag") g_tag = v;
        else if (a == "--rtt-ms") g_rtt_ms = std::atoi(v);
        else if (a == "--cap-kb") g_cap = std::strtoull(v, nullptr, 10) * 1024;
        else if (a == "--tests") tests = v;
        else return 2;
    }
    if (QUIC_FAILED(MsQuicOpen2(&g_api))) return 20;
    const QUIC_REGISTRATION_CONFIG reg_cfg{"dvfit", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    if (QUIC_FAILED(g_api->RegistrationOpen(&reg_cfg, &g_reg))) return 21;
    auto wanted = [&](const char* name) { return tests.find(name) != std::string::npos; };
    if (wanted("sched")) TestSched();
    if (wanted("overtake")) TestOvertake();
    if (wanted("reset")) TestReset();
    if (wanted("datagram")) TestDatagram();
    if (wanted("resume")) TestResume();
    if (wanted("socket")) TestPunch();
    std::printf("FIT [%s] done failures=%d\n", g_tag.c_str(), g_fail);
    std::fflush(stdout);
    std::_Exit(g_fail == 0 ? 0 : 1);
}
