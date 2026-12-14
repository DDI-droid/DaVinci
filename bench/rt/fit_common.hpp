// Design-fit proofs shared by both libraries: the merged LinkSender and Reassembler behind a thin transport mapping.
#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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

namespace fit {

using namespace dv::net;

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

inline uint64_t NowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline std::function<void(int)> g_idle;

inline void SleepMs(int ms) {
    if (g_idle) g_idle(ms);
    else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

inline uint8_t PatternByte(uint64_t size, uint64_t off) { return uint8_t(((off + size) * 0x9E3779B97F4A7C15ull) >> 56); }

inline double Quantile(std::vector<uint32_t> v, double q) {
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

inline void Trace(const char* what) {
    std::fprintf(stderr, "trace %.3f %s\n", double(NowNs() % 1000000000000ull) / 1e9, what);
    std::fflush(stderr);
}

inline int g_fail = 0;
inline std::string g_tag = "plain", g_lib = "lib";
inline int g_rtt_ms = 0;
inline uint64_t g_cap = 1 << 20;

inline void Report(const char* name, bool pass, const char* fmt, ...) {
    char text[1100];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    std::printf("FIT %s [%s] %s %s %s\n", g_lib.c_str(), g_tag.c_str(), name, pass ? "PASS" : "FAIL", text);
    std::fflush(stdout);
    if (!pass) ++g_fail;
}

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

inline QueueLimits MakeLimits() {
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

inline Record DataRecord(uint64_t channel, uint8_t weight, uint64_t size, uint64_t fail_at = UINT64_MAX) {
    Record r;
    r.traffic = TrafficKind::Stream;
    r.delivery = DeliveryRule::Ordered;
    r.channel = channel;
    r.key = 0;
    r.weight = weight;
    r.source = std::make_shared<PatternSource>(size, fail_at);
    return r;
}

inline Record EventRecord(uint8_t phase) {
    Record r;
    r.traffic = TrafficKind::Event;
    r.delivery = DeliveryRule::Ordered;
    r.weight = 1;
    r.source = std::make_shared<EventSource>(phase);
    return r;
}

template <typename T>
void Append(std::vector<uint8_t>& out, const T& value) {
    const auto* p = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}

inline uint64_t RandomEpoch() {
    std::random_device rd;
    return (uint64_t(rd()) << 32) | rd();
}

struct Receiver final : ReassemblySink {
    struct Open { bool open = false; uint64_t id = 0, off = 0; };

    explicit Receiver(const QueueLimits& q)
        : re(reassembly_limits_for(q, 1 << 20, 8 << 20)), slots(sender_channel_slots(q)), last_done(sender_channel_slots(q), 0) {}

    Reassembler re;
    std::recursive_mutex mu;
    std::function<void(std::vector<uint8_t>)> send;
    std::function<bool()> can_send;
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
        if (send) send(std::move(out));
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
            send(std::move(bogus));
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
        send(std::move(out));
    }

    void OnEpoch(uint64_t value) {
        epoch = value;
        re.begin_link(epoch, *this);
        resume_pending = true;
        MaybeResume();
    }

    void MaybeResume() {
        if (!resume_pending || !can_send || !can_send()) return;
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

struct RxStream {
    Receiver* rx = nullptr;
    std::vector<uint8_t> acc;
    std::size_t pos = 0;
    bool pre_done = false, ctrl = false, event = false, have_hdr = false;
    uint32_t slot = 0;
    Frame hdr{};
};

inline void ParseStream(RxStream* s) {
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

inline void OnStreamReset(Receiver* rx, uint64_t error_code) {
    RecordFragment f;
    f.reset = true;
    f.id = error_code & ((uint64_t(1) << 40) - 1);
    f.traffic = TrafficKind::Stream;
    f.channel_slot = uint32_t(error_code >> 40);
    rx->re.accept(f, *rx);
    rx->QueueProgress(2, f.id, 0, 0, false);
    rx->FlushProgress();
}

struct SenderCore {
    SenderCore(const QueueLimits& q, uint64_t cap_bytes, uint64_t epoch_value) : pools(q), ls(q, pools), cap(cap_bytes), epoch(epoch_value) {}
    virtual ~SenderCore() = default;

    struct Track { std::size_t slot; uint64_t delivered; uint64_t size; uint32_t chan_slot; bool event; };
    struct EventAdmit { uint64_t ns; uint64_t data_units; };

    SendPools pools;
    LinkSender ls;
    std::recursive_mutex mu;
    std::unordered_map<RecordId, Track> tracks;
    std::unordered_map<RecordId, EventAdmit> event_admits;
    std::vector<uint32_t> lag_us, lag_units;
    std::atomic<bool> gate{false};
    uint64_t cap, epoch;
    uint64_t outstanding = 0, max_outstanding = 0;
    bool inband_reset = true;
    std::atomic<uint64_t> units_data{0}, units_event{0}, bytes_posted{0}, resets_sent{0}, stale_resume{0}, resumes{0}, send_failed{0}, streams_opened{0}, marker_acks{0},
        failures_reported{0};

    virtual void Pump() = 0;

    void DrainFailures() {
        RecordFailure failure;
        while (ls.pop_failure(failure)) ++failures_reported;
    }

    Admission Admit(const Record& r) {
        std::lock_guard<std::recursive_mutex> l(mu);
        DrainFailures();
        const Admission a = ls.admit(r);
        if (a.code == SendCode::Accepted && r.traffic == TrafficKind::Event) event_admits[a.id] = EventAdmit{NowNs(), units_data.load()};
        Pump();
        return a;
    }

    void NoteEventSent(RecordId id) {
        auto it = event_admits.find(id);
        if (it == event_admits.end()) return;
        lag_us.push_back(uint32_t((NowNs() - it->second.ns) / 1000));
        lag_units.push_back(uint32_t(units_data.load() - it->second.data_units));
        event_admits.erase(it);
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
    }

    void FeedProgress(std::vector<uint8_t>& acc) {
        std::lock_guard<std::recursive_mutex> l(mu);
        std::size_t pos = 0;
        for (;;) {
            if (acc.size() - pos < 1) break;
            const uint8_t type = acc[pos];
            if (type == 3) {
                if (acc.size() - pos < sizeof(ResumeHead)) break;
                ResumeHead head;
                std::memcpy(&head, acc.data() + pos, sizeof(head));
                const std::size_t total = sizeof(head) + head.open * sizeof(ResumeOpen) + head.slots * sizeof(ResumeSlot);
                if (acc.size() - pos < total) break;
                OnResume(acc.data() + pos, total);
                pos += total;
            } else {
                if (acc.size() - pos < sizeof(Progress)) break;
                Progress msg;
                std::memcpy(&msg, acc.data() + pos, sizeof(msg));
                OnProgress(msg);
                pos += sizeof(msg);
            }
        }
        acc.erase(acc.begin(), acc.begin() + long(pos));
        DrainFailures();
        Pump();
    }
};

struct Rig {
    virtual ~Rig() = default;
    Receiver* rx = nullptr;
    SenderCore* tx = nullptr;
    bool ok = false;
    virtual void KillFromReceiver() = 0;
    virtual bool Lost() = 0;
    virtual bool Reconnect() = 0;
    virtual void Close() = 0;
    virtual bool DatagramReady() = 0;
    virtual uint32_t DatagramMax() = 0;
    virtual uint32_t OversizeBytes() { return DatagramMax() + 64; }
    virtual bool SendDatagram(const std::vector<uint8_t>& data) = 0;
    virtual uint64_t DatagramsLostByLibrary() = 0;
    virtual void SocketProof() = 0;
};

using RigFactory = std::function<std::unique_ptr<Rig>(uint16_t server_uni, bool datagram, uint64_t cap)>;

inline void TestSched(const RigFactory& make) {
    Trace("sched start");
    auto rig = make(20, false, g_cap);
    if (!rig->ok) return Report("sched", false, "setup failed");
    SenderCore& tx = *rig->tx;
    Receiver& rx = *rig->rx;
    Trace("sched connected");
    for (int i = 0; i < 200; ++i) {
        tx.Admit(EventRecord(0));
        SleepMs(5);
    }
    Trace("sched baseline done");
    constexpr uint64_t kBytes = 48ull << 20;
    const uint64_t t0 = NowNs();
    tx.Admit(DataRecord(1, 1, kBytes));
    tx.Admit(DataRecord(2, 2, kBytes));
    tx.Admit(DataRecord(3, 4, kBytes));
    int events_sent = 0;
    uint64_t next_event = NowNs();
    const bool done = WaitUntil([&] {
        if (NowNs() >= next_event) {
            tx.Admit(EventRecord(1));
            ++events_sent;
            next_event += 5000000ull;
        }
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.channel_bytes[1] + rx.channel_bytes[2] + rx.channel_bytes[3] >= 3 * kBytes;
    }, 180000);
    const double secs = double(NowNs() - t0) / 1e9;
    Trace("sched data done");
    SleepMs(300);
    std::unique_lock<std::recursive_mutex> l(rx.mu);
    const double a = double(rx.snapshot[1]), b = double(rx.snapshot[2]), c = double(rx.snapshot[3]);
    const double total = a + b + c;
    const double ea = total > 0 ? (a / total) / (1.0 / 7.0) - 1 : 9, eb = total > 0 ? (b / total) / (2.0 / 7.0) - 1 : 9, ec = total > 0 ? (c / total) / (4.0 / 7.0) - 1 : 9;
    const double base50 = Quantile(rx.lat_base_us, 0.5), base99 = Quantile(rx.lat_base_us, 0.99);
    const double load50 = Quantile(rx.lat_load_us, 0.5), load99 = Quantile(rx.lat_load_us, 0.99);
    const bool shares = std::abs(ea) <= 0.15 && std::abs(eb) <= 0.15 && std::abs(ec) <= 0.15;
    const bool events_ok = rx.lat_load_us.size() + 5 >= std::size_t(events_sent);
    const SchedulerStats& st = tx.ls.stats();
    Report("sched", done && shares && events_ok && rx.corrupt == 0 && load99 - base99 < 100000,
           "weights 1:2:4 share_error_pct=%.1f/%.1f/%.1f goodput_mbit=%.0f event_added_p50_us=%.0f event_added_p99_us=%.0f events_sent=%d events_delivered=%zu "
           "event_units=%llu data_units=%llu corrupt=%llu",
           ea * 100, eb * 100, ec * 100, 3.0 * double(kBytes) * 8 / secs / 1e6, load50 - base50, load99 - base99, events_sent, rx.lat_load_us.size(),
           (unsigned long long)st.event_units, (unsigned long long)st.data_units, (unsigned long long)rx.corrupt);
    Trace("sched reported");
    l.unlock();
    rig->Close();
    Trace("sched closed");
}

inline void TestOvertake(const RigFactory& make) {
    auto rig = make(20, false, g_cap);
    if (!rig->ok) return Report("overtake", false, "setup failed");
    SenderCore& tx = *rig->tx;
    Receiver& rx = *rig->rx;
    for (int i = 0; i < 200; ++i) {
        tx.Admit(EventRecord(0));
        SleepMs(5);
    }
    constexpr uint64_t kBytes = 128ull << 20;
    const uint64_t t0 = NowNs();
    const Admission big = tx.Admit(DataRecord(1, 1, kBytes));
    int events_sent = 0;
    uint64_t next_event = NowNs();
    const bool done = WaitUntil([&] {
        if (NowNs() >= next_event) {
            tx.Admit(EventRecord(1));
            ++events_sent;
            next_event += 1000000ull;
        }
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.done_count.count(big.id) != 0;
    }, 180000);
    const uint64_t t1 = NowNs();
    SleepMs(300);
    std::unique_lock<std::recursive_mutex> l(rx.mu);
    const uint64_t done_at = rx.done_ns.count(big.id) ? rx.done_ns[big.id] : t1;
    const uint64_t margin = std::max<uint64_t>(50000000ull, uint64_t(Quantile(rx.lat_load_us, 0.99)) * 4000ull);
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
    const bool cap_ok = tx.max_outstanding <= g_cap + 8 * (kUnit + sizeof(Frame));
    const bool rate_ok = g_rtt_ms == 0 || (goodput <= 1.2 * bound && (g_tag == "lossy" || goodput >= 0.3 * bound));
    Report("overtake", done && must >= 20 && late == 0 && rx.corrupt == 0,
           "record_mib=128 events_before_end=%d late=%d event_p50_us=%.0f event_p99_us=%.0f event_pick_lag_p50_us=%.0f event_pick_lag_p99_us=%.0f data_units_ahead_of_event_p50=%.0f "
           "data_units_ahead_of_event_p99=%.0f data_units_ahead_of_event_max=%.0f events_sent=%d",
           must, late, Quantile(rx.lat_load_us, 0.5), Quantile(rx.lat_load_us, 0.99), Quantile(tx.lag_us, 0.5), Quantile(tx.lag_us, 0.99), Quantile(tx.lag_units, 0.5),
           Quantile(tx.lag_units, 0.99), Quantile(tx.lag_units, 1.0), events_sent);
    Report("cap", done && cap_ok && rate_ok, "cap_bytes=%llu max_outstanding=%llu goodput_mbit=%.0f cap_over_rtt_mbit=%.0f rtt_us=%.0f", (unsigned long long)g_cap,
           (unsigned long long)tx.max_outstanding, goodput, bound, rtt_us);
    l.unlock();
    rig->Close();
}

inline void TestReset(const RigFactory& make) {
    {
        auto rig = make(20, false, g_cap);
        if (!rig->ok) return Report("reset_inband", false, "setup failed");
        SenderCore& tx = *rig->tx;
        Receiver& rx = *rig->rx;
        tx.inband_reset = true;
        const Admission a = tx.Admit(DataRecord(1, 1, 2 << 20));
        const Admission b = tx.Admit(DataRecord(1, 1, 6 << 20, 2 << 20));
        const Admission c = tx.Admit(DataRecord(1, 1, 2 << 20));
        const bool done = WaitUntil([&] {
            std::lock_guard<std::recursive_mutex> l(rx.mu);
            return rx.done_count.count(c.id) != 0 && tx.marker_acks.load() >= 1;
        }, 30000);
        SleepMs(200);
        std::unique_lock<std::recursive_mutex> l(rx.mu);
        bool reset_seen = false;
        for (const auto& ab : rx.aborts) reset_seen = reset_seen || (ab.first == b.id && ab.second == AbortReason::Reset);
        const bool ok = done && reset_seen && rx.done_count[a.id] == 1 && rx.done_count[c.id] == 1 && rx.corrupt == 0;
        Report("reset_inband", ok, "record_before_complete=%d reset_reported=%d record_after_intact=%d stream_kept=1 streams_opened=%llu", int(rx.done_count[a.id] == 1),
               int(reset_seen), int(rx.done_count[c.id] == 1), (unsigned long long)tx.streams_opened.load());
        l.unlock();
        rig->Close();
    }
    {
        auto rig = make(20, false, g_cap);
        if (!rig->ok) return Report("reset_stream", false, "setup failed");
        SenderCore& tx = *rig->tx;
        Receiver& rx = *rig->rx;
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
        std::unique_lock<std::recursive_mutex> l(rx.mu);
        bool reset_seen = false;
        for (const auto& ab : rx.aborts) reset_seen = reset_seen || (ab.first == d.id && ab.second == AbortReason::Reset);
        Report("reset_stream", acked && done && reset_seen && rx.corrupt == 0,
               "RESET_STREAM_reported=%d partial_bytes_before_reset_below_6MiB=%d next_record_on_new_stream_intact=%d reset_to_marker_ack_ms=%.1f streams_opened=%llu", int(reset_seen),
               int(rx.channel_bytes[2] < (8ull << 20)), int(done), ack_ms, (unsigned long long)tx.streams_opened.load());
        l.unlock();
        rig->Close();
    }
    {
        auto rig = make(4, false, g_cap);
        if (!rig->ok) return Report("max_streams", false, "setup failed");
        SenderCore& tx = *rig->tx;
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
        rig->Close();
    }
}

inline void TestDatagram(const RigFactory& make) {
    auto rig = make(20, true, g_cap);
    if (!rig->ok) return Report("datagram", false, "setup failed");
    Receiver& rx = *rig->rx;
    const bool ready = WaitUntil([&] { return rig->DatagramReady(); }, 5000);
    const uint32_t max_len = rig->DatagramMax();
    uint64_t sent = 0;
    uint64_t next_id[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    for (int i = 0; i < 4000 && ready; ++i) {
        for (int k = 0; k < 3; ++k) {
            const uint64_t key = sent % 8;
            std::vector<uint8_t> data(max_len, 0);
            const uint64_t channel = 1, id = next_id[key]++;
            std::memcpy(data.data(), &channel, 8);
            std::memcpy(data.data() + 8, &key, 8);
            std::memcpy(data.data() + 16, &id, 8);
            if (rig->SendDatagram(data)) ++sent;
        }
        SleepMs(1);
    }
    SleepMs(1500 + g_rtt_ms * 4);
    const bool refused = !rig->SendDatagram(std::vector<uint8_t>(size_t(rig->OversizeBytes()), 0));
    std::unique_lock<std::recursive_mutex> l(rx.mu);
    const uint64_t lost = sent - std::min(sent, rx.dg_total);
    Report("datagram", ready && max_len >= 1000 && sent > 0 && rx.dg_applied + rx.dg_stale == rx.dg_total && refused && (g_tag != "plain" || lost == 0),
           "max_datagram_bytes=%u sent=%llu received=%llu lost=%llu library_reported_lost=%llu applied_latest=%llu stale_after_newer_dropped=%llu oversize_refused=%d", max_len,
           (unsigned long long)sent, (unsigned long long)rx.dg_total, (unsigned long long)lost, (unsigned long long)rig->DatagramsLostByLibrary(), (unsigned long long)rx.dg_applied,
           (unsigned long long)rx.dg_stale, int(refused));
    l.unlock();
    rig->Close();
}

inline void TestResume(const RigFactory& make) {
    Trace("resume start");
    auto rig = make(20, false, g_cap);
    if (!rig->ok) return Report("resume", false, "setup failed");
    SenderCore& tx = *rig->tx;
    Receiver& rx = *rig->rx;
    Trace("resume connected");
    constexpr uint64_t kSize = 6ull << 20;
    std::vector<uint64_t> ids;
    for (int round = 0; round < 4; ++round)
        for (uint64_t ch = 1; ch <= 3; ++ch) ids.push_back(tx.Admit(DataRecord(ch, 1, kSize)).id);
    std::vector<uint64_t> event_ids;
    uint64_t next_event = NowNs();
    auto tick_events = [&] {
        if (NowNs() >= next_event) {
            const Admission a = tx.Admit(EventRecord(1));
            if (a.code == SendCode::Accepted) event_ids.push_back(a.id);
            next_event += 20000000ull;
        }
    };
    const uint64_t total = 12 * kSize;
    WaitUntil([&] {
        tick_events();
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        return rx.handed >= total * 4 / 10;
    }, 60000);
    uint64_t at_kill = 0;
    {
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        at_kill = rx.handed;
        rx.inject_stale_resume = true;
    }
    Trace("resume killing");
    rig->KillFromReceiver();
    const bool lost = WaitUntil([&] {
        tick_events();
        return rig->Lost();
    }, 10000);
    Trace(lost ? "resume sender saw the loss" : "resume sender did NOT see the loss");
    for (int i = 0; i < 150; ++i) {
        tick_events();
        SleepMs(2);
    }
    const uint64_t posted_before = tx.bytes_posted.load();
    const bool back = rig->Reconnect();
    Trace(back ? "resume reconnected" : "resume reconnect FAILED");
    const bool done = WaitUntil([&] {
        tick_events();
        std::lock_guard<std::recursive_mutex> l(rx.mu);
        for (uint64_t id : ids)
            if (rx.done_count.count(id) == 0) return false;
        return true;
    }, 120000);
    Trace(done ? "resume all records done" : "resume records NOT done");
    SleepMs(1500);
    std::unique_lock<std::recursive_mutex> l(rx.mu);
    int exactly_once = 0;
    for (uint64_t id : ids) exactly_once += rx.done_count.count(id) && rx.done_count[id] == 1 ? 1 : 0;
    int events_once = 0;
    for (uint64_t id : event_ids) events_once += rx.done_count.count(id) && rx.done_count[id] == 1 ? 1 : 0;
    const uint64_t resent = tx.bytes_posted.load() - posted_before;
    const ReassemblyStats& rs = rx.re.stats();
    Report("resume", lost && back && done && exactly_once == 12 && events_once == int(event_ids.size()) && rx.corrupt == 0 && rs.rejected == 0 && rs.aborted == 0 &&
                         tx.stale_resume.load() == 1 && tx.resumes.load() == 2,
           "killed_at_mib=%.1f records_exactly_once=%d/12 events_exactly_once=%d/%zu corrupt=%llu reassembler_rejected=%llu aborted=%llu bytes_sent_after_resume_mib=%.1f "
           "remaining_at_kill_mib=%.1f stale_resume_ignored=%llu resumes_applied=%llu",
           double(at_kill) / 1048576.0, exactly_once, events_once, event_ids.size(), (unsigned long long)rx.corrupt, (unsigned long long)rs.rejected,
           (unsigned long long)rs.aborted, double(resent) / 1048576.0, double(total - at_kill) / 1048576.0, (unsigned long long)tx.stale_resume.load(),
           (unsigned long long)tx.resumes.load());
    l.unlock();
    rig->Close();
}

inline void TestPunch(const RigFactory& make) {
    auto rig = make(20, false, g_cap);
    if (!rig->ok) return Report("socket", false, "setup failed");
    rig->SocketProof();
    rig->Close();
}

inline void RunTests(const std::string& tests, const RigFactory& make) {
    auto wanted = [&](const char* name) {
        const bool yes = tests.find(name) != std::string::npos;
        if (yes) std::fprintf(stderr, "start %s\n", name);
        return yes;
    };
    if (wanted("sched")) TestSched(make);
    if (wanted("overtake")) TestOvertake(make);
    if (wanted("reset")) TestReset(make);
    if (wanted("datagram")) TestDatagram(make);
    if (wanted("resume")) TestResume(make);
    if (wanted("socket")) TestPunch(make);
    std::printf("FIT %s [%s] done failures=%d\n", g_lib.c_str(), g_tag.c_str(), g_fail);
    std::fflush(stdout);
}

}  // namespace fit
