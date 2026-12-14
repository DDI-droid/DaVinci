// R11b same-library test on MsQuic: one end sends a bulk stream and events, the other echoes events.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/resource.h>

#define QUIC_API_ENABLE_PREVIEW_FEATURES 1
#include "msquic.h"

namespace {

constexpr size_t kRec = 64;
constexpr uint8_t kTagEvent = 1, kTagBulk = 2, kTagEcho = 3;
constexpr uint32_t kChunkMax = 1024 * 1024;
constexpr uint64_t kCapFloor = 262144;

struct Config {
    bool server = false, sender = false, cap_on = false, send_buffering = false;
    std::string host = "127.0.0.1", cert, key, cc = "cubic", samples, exec = "lowlat";
    uint16_t port = 4455;
    uint64_t bulk = 256ull << 20;
    double cap = 30, warmup = 0.5, baseline = 3.0, cap_factor = 1.25;
    uint32_t hz = 200, chunk = 64 * 1024, ideal_mult = 1;
    uint64_t win_stream = 8ull << 20, win_conn = 16ull << 20;
} g_cfg;

uint64_t NowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

uint64_t CpuNs() {
    rusage r{};
    getrusage(RUSAGE_SELF, &r);
    return (uint64_t(r.ru_utime.tv_sec) + uint64_t(r.ru_stime.tv_sec)) * 1000000000ull +
           (uint64_t(r.ru_utime.tv_usec) + uint64_t(r.ru_stime.tv_usec)) * 1000ull;
}

void SleepUntil(uint64_t ns) {
    const uint64_t now = NowNs();
    if (ns <= now) return;
    const uint64_t d = ns - now;
    timespec ts{};
    ts.tv_sec = time_t(d / 1000000000ull);
    ts.tv_nsec = long(d % 1000000000ull);
    nanosleep(&ts, nullptr);
}

const QUIC_API_TABLE* g_api = nullptr;
HQUIC g_reg = nullptr, g_conf = nullptr, g_conn = nullptr, g_listener = nullptr;

std::mutex g_mu;
std::condition_variable g_cv;
bool g_conn_done = false;
std::string g_conn_error;
std::atomic<bool> g_finished{false}, g_printed{false};

uint8_t g_pattern[kChunkMax];

struct Op {
    QUIC_BUFFER buf;
    uint32_t len = 0;
    bool bulk = false;
    uint8_t data[kRec + 1];
};

// receiver state
HQUIC g_echo = nullptr;
std::atomic<uint64_t> rx_bytes{0}, rx_first{0}, rx_last{0}, rx_cpu0{0}, rx_cpu_end{0};
std::atomic<bool> rx_done{false};

// sender state
HQUIC g_e1 = nullptr, g_bulk = nullptr;
std::recursive_mutex g_bulk_mu;
uint64_t g_bulk_sent = 0, g_bulk_out = 0;
bool g_bulk_fin = false;
std::atomic<uint64_t> g_ideal{1}, g_cap_bytes{262144}, g_rtt_min_ns{UINT64_MAX}, g_rtt_base_ns{0};
std::atomic<bool> g_cap_active{false};
std::mutex g_s_mu;
std::vector<std::pair<uint8_t, uint32_t>> g_samples;
std::atomic<uint64_t> p_bytes{0}, p_first{0}, p_now{0}, p_cpu{0};
std::atomic<bool> p_done{false};
uint64_t g_cpu0 = 0;

struct RxStream {
    HQUIC h = nullptr;
    bool bidi = false, echo_tagged = false;
    uint8_t tag = 0;
    uint8_t rec[kRec];
    size_t used = 0;
};

void SendSmall(HQUIC stream, const uint8_t* p, size_t n) {
    if (stream == nullptr) return;
    auto* op = new Op;
    std::memcpy(op->data, p, n);
    op->len = uint32_t(n);
    op->buf = {op->len, op->data};
    if (QUIC_FAILED(g_api->StreamSend(stream, &op->buf, 1, QUIC_SEND_FLAG_NONE, op))) delete op;
}

void Pump() {
    std::lock_guard<std::recursive_mutex> lock(g_bulk_mu);
    if (g_bulk == nullptr || g_bulk_fin) return;
    const uint64_t ideal = g_ideal.load() * g_cfg.ideal_mult;
    const uint64_t limit = (g_cfg.cap_on && g_cap_active.load()) ? std::min(ideal, g_cap_bytes.load()) : ideal;
    while (g_bulk_sent < g_cfg.bulk && (g_bulk_out < limit || g_bulk_out == 0)) {
        const uint64_t left = g_cfg.bulk - g_bulk_sent;
        const uint32_t n = left > g_cfg.chunk ? g_cfg.chunk : uint32_t(left);
        const bool last = n == left;
        auto* op = new Op;
        op->bulk = true;
        op->len = n;
        op->buf = {n, g_pattern};
        if (QUIC_FAILED(g_api->StreamSend(g_bulk, &op->buf, 1, last ? QUIC_SEND_FLAG_FIN : QUIC_SEND_FLAG_NONE, op))) {
            delete op;
            break;
        }
        g_bulk_sent += n;
        g_bulk_out += n;
        if (last) g_bulk_fin = true;
    }
}

QUIC_STATUS QUIC_API TxCb(HQUIC stream, void*, QUIC_STREAM_EVENT* ev) {
    switch (ev->Type) {
    case QUIC_STREAM_EVENT_SEND_COMPLETE: {
        auto* op = static_cast<Op*>(ev->SEND_COMPLETE.ClientContext);
        if (op != nullptr) {
            const bool bulk = op->bulk;
            if (bulk) {
                std::lock_guard<std::recursive_mutex> lock(g_bulk_mu);
                g_bulk_out -= op->len;
            }
            delete op;
            if (bulk) Pump();
        }
        break;
    }
    case QUIC_STREAM_EVENT_IDEAL_SEND_BUFFER_SIZE:
        if (stream == g_bulk) {
            g_ideal.store(ev->IDEAL_SEND_BUFFER_SIZE.ByteCount);
            Pump();
        }
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
        std::lock_guard<std::recursive_mutex> lock(g_bulk_mu);
        if (stream == g_bulk) g_bulk = nullptr;
        g_api->StreamClose(stream);
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

HQUIC OpenUni(uint16_t priority) {
    HQUIC s = nullptr;
    if (QUIC_FAILED(g_api->StreamOpen(g_conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, TxCb, nullptr, &s))) return nullptr;
    g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
    if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
        g_api->StreamClose(s);
        return nullptr;
    }
    g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
    return s;
}

void Put64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }
uint64_t Get64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

void OnEventRecord(RxStream* s, const uint8_t* rec) {
    uint8_t out[kRec];
    HQUIC target = s->bidi ? s->h : g_echo;
    if (s->bidi && !s->echo_tagged) {
        const uint8_t tag = kTagEcho;
        SendSmall(target, &tag, 1);
        s->echo_tagged = true;
    }
    std::memcpy(out, rec, kRec);
    uint32_t flags = rx_done.load() ? 1u : 0u;
    std::memcpy(out + 20, &flags, 4);
    Put64(out + 24, rx_bytes.load());
    Put64(out + 32, rx_first.load());
    Put64(out + 40, rx_done.load() ? rx_last.load() : NowNs());
    const uint64_t first = rx_first.load();
    const uint64_t cpu = first ? (rx_done.load() ? rx_cpu_end.load() : CpuNs()) - rx_cpu0.load() : 0;
    Put64(out + 48, cpu);
    SendSmall(target, out, kRec);
}

void OnEchoRecord(const uint8_t* rec) {
    const uint64_t t_send = Get64(rec + 8);
    uint32_t phase;
    uint32_t flags;
    std::memcpy(&phase, rec + 16, 4);
    std::memcpy(&flags, rec + 20, 4);
    const uint64_t now = NowNs();
    if (now > t_send) {
        uint64_t cur = g_rtt_min_ns.load();
        while (now - t_send < cur && !g_rtt_min_ns.compare_exchange_weak(cur, now - t_send)) {
        }
    }
    if (phase < 2 && now > t_send) {
        std::lock_guard<std::mutex> l(g_s_mu);
        g_samples.emplace_back(uint8_t(phase), uint32_t((now - t_send) / 1000));
    }
    const uint64_t bytes = Get64(rec + 24);
    if (bytes >= p_bytes.load()) {
        p_bytes.store(bytes);
        p_first.store(Get64(rec + 32));
        p_now.store(Get64(rec + 40));
        p_cpu.store(Get64(rec + 48));
    }
    if (flags & 1u) p_done.store(true);
}

void OnData(RxStream* s, const uint8_t* d, size_t n) {
    size_t i = 0;
    if (s->tag == 0 && n > 0) {
        s->tag = d[0];
        i = 1;
    }
    if (s->tag == kTagBulk) {
        if (n > i) {
            uint64_t zero = 0;
            if (rx_first.compare_exchange_strong(zero, NowNs())) rx_cpu0.store(CpuNs());
            rx_bytes.fetch_add(n - i);
        }
    } else if (s->tag == kTagEvent || s->tag == kTagEcho) {
        while (i < n) {
            size_t take = std::min(kRec - s->used, n - i);
            std::memcpy(s->rec + s->used, d + i, take);
            s->used += take;
            i += take;
            if (s->used == kRec) {
                if (s->tag == kTagEvent) OnEventRecord(s, s->rec);
                else OnEchoRecord(s->rec);
                s->used = 0;
            }
        }
    }
}

QUIC_STATUS QUIC_API RxCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
    auto* s = static_cast<RxStream*>(ctx);
    switch (ev->Type) {
    case QUIC_STREAM_EVENT_RECEIVE:
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; ++i) OnData(s, ev->RECEIVE.Buffers[i].Buffer, ev->RECEIVE.Buffers[i].Length);
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        if (s->tag == kTagBulk) {
            rx_last.store(NowNs());
            rx_cpu_end.store(CpuNs());
            rx_done.store(true);
        }
        break;
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        delete static_cast<Op*>(ev->SEND_COMPLETE.ClientContext);
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        g_api->StreamClose(stream);
        delete s;
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

double Quantile(std::vector<uint32_t>& v, double q) {
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    size_t i = size_t(std::ceil(q * double(v.size())));
    if (i == 0) i = 1;
    if (i > v.size()) i = v.size();
    return double(v[i - 1]);
}

void Finish(bool completed) {
    if (g_printed.exchange(true)) return;
    const uint64_t cpu_end = CpuNs();
    const uint64_t bytes = p_bytes.load();
    const uint64_t first = p_first.load();
    const uint64_t last = p_now.load();
    const double secs = (first && last > first) ? double(last - first) / 1e9 : 0.0;
    const double mbit = secs > 0 ? double(bytes) * 8.0 / secs / 1e6 : 0.0;
    std::vector<uint32_t> base, load;
    {
        std::lock_guard<std::mutex> l(g_s_mu);
        for (auto& p : g_samples) (p.first == 0 ? base : load).push_back(p.second);
        if (!g_cfg.samples.empty()) {
            if (FILE* f = std::fopen(g_cfg.samples.c_str(), "w")) {
                for (auto& p : g_samples) std::fprintf(f, "%u,%u\n", unsigned(p.first), unsigned(p.second));
                std::fclose(f);
            }
        }
    }
    if (g_conn != nullptr) {
        QUIC_STATISTICS_V2 st{};
        uint32_t len = sizeof(st);
        if (QUIC_SUCCEEDED(g_api->GetParam(g_conn, QUIC_PARAM_CONN_STATISTICS_V2, &len, &st))) {
            std::fprintf(stderr, "msquic_stats packets=%llu suspected_lost=%llu spurious_lost=%llu congestion_events=%u persistent=%u cwnd=%u rtt_us=%u min_rtt_us=%u\n",
                         (unsigned long long)st.SendTotalPackets, (unsigned long long)st.SendSuspectedLostPackets, (unsigned long long)st.SendSpuriousLostPackets,
                         st.SendCongestionCount, st.SendPersistentCongestionCount, st.SendCongestionWindow, st.Rtt, st.MinRtt);
        }
    }
    std::string err;
    {
        std::lock_guard<std::mutex> l(g_mu);
        err = g_conn_error;
    }
    std::printf("RESULT {\"lib\":\"msquic\",\"duty\":\"sender\",\"completed\":%s,\"bulk_bytes\":%llu,\"bulk_s\":%.4f,\"goodput_mbit_s\":%.2f,"
                "\"sender_cpu_ns\":%llu,\"receiver_cpu_ns\":%llu,\"events_baseline\":%zu,\"events_loaded\":%zu,"
                "\"base_p50_us\":%.0f,\"base_p99_us\":%.0f,\"load_p50_us\":%.0f,\"load_p99_us\":%.0f,\"connection_error\":\"%s\"}\n",
                completed ? "true" : "false", (unsigned long long)bytes, secs, mbit, (unsigned long long)(cpu_end - g_cpu0),
                (unsigned long long)p_cpu.load(), base.size(), load.size(), Quantile(base, 0.5), Quantile(base, 0.99),
                Quantile(load, 0.5), Quantile(load, 0.99), err.c_str());
    std::fflush(stdout);
    g_finished.store(true);
    g_cv.notify_all();
}

struct CapEstimator {
    std::vector<std::pair<uint64_t, uint64_t>> hist;
    std::vector<uint64_t> rates;

    // The in-flight cap is cap_factor times the delivery rate times the minimum round trip.
    void Update(uint64_t now) {
        hist.emplace_back(now, p_bytes.load());
        const uint64_t rtt_min = g_rtt_base_ns.load() != 0 ? g_rtt_base_ns.load() : (g_rtt_min_ns.load() == UINT64_MAX ? 100000000ull : g_rtt_min_ns.load());
        const uint64_t window = std::max<uint64_t>(2 * rtt_min, 200000000ull);
        uint64_t rate = 0;
        for (size_t k = hist.size(); k-- > 0;) {
            if (hist[k].first + window <= now) {
                rate = (hist.back().second - hist[k].second) * 1000000000ull / (now - hist[k].first);
                if (k > 4096) hist.erase(hist.begin(), hist.begin() + long(k - 2048));
                break;
            }
        }
        rates.push_back(rate);
        if (rates.size() > 600) rates.erase(rates.begin(), rates.begin() + 300);
        const uint64_t bw = *std::max_element(rates.begin(), rates.end());
        if (double(bw) > 1.25 * double(bw_ref)) {
            bw_ref = bw;
            last_growth = now;
        }
        if (!g_cap_active.load() && bw_ref > 0 && now - last_growth >= std::max<uint64_t>(3 * window, 300000000ull)) g_cap_active.store(true);
        uint64_t cap = uint64_t(g_cfg.cap_factor * double(bw) * double(rtt_min) / 1e9);
        if (cap < kCapFloor) cap = kCapFloor;
        g_cap_bytes.store(cap);
        if (++ticks % 200 == 0) {
            std::fprintf(stderr, "cap active=%d bytes=%llu bw=%llu rtt_base_us=%llu out=%llu echo_bytes=%llu\n", int(g_cap_active.load()), (unsigned long long)cap,
                         (unsigned long long)bw, (unsigned long long)(rtt_min / 1000), (unsigned long long)g_bulk_out, (unsigned long long)p_bytes.load());
        }
    }
    uint64_t ticks = 0, bw_ref = 0, last_growth = 0;
};

void SenderMain() {
    CapEstimator est;
    g_e1 = OpenUni(0xFFFF);
    if (g_e1 == nullptr) {
        Finish(false);
        return;
    }
    const uint8_t tag_event = kTagEvent;
    SendSmall(g_e1, &tag_event, 1);
    const uint64_t period = 1000000000ull / g_cfg.hz;
    uint64_t next = NowNs();
    const uint64_t t0 = next;
    uint64_t seq = 0, bulk_t0 = 0;
    int state = 1;
    while (!g_finished.load()) {
        SleepUntil(next);
        const uint64_t now = NowNs();
        next += period;
        if (next < now) next = now + period;
        const double el = double(now - t0) / 1e9;
        if (state == 1 && el >= g_cfg.warmup) state = 2;
        if (state == 2 && el >= g_cfg.warmup + g_cfg.baseline) {
            state = 3;
            bulk_t0 = now;
            g_cpu0 = CpuNs();
            {
                std::vector<uint32_t> base;
                std::lock_guard<std::mutex> l(g_s_mu);
                for (auto& p : g_samples) {
                    if (p.first == 0) base.push_back(p.second);
                }
                if (!base.empty()) {
                    std::sort(base.begin(), base.end());
                    g_rtt_base_ns.store(uint64_t(base[base.size() / 2]) * 1000ull);
                }
            }
            g_bulk = OpenUni(0x7FFF);
            if (g_bulk == nullptr) {
                Finish(false);
                return;
            }
            const uint8_t tag_bulk = kTagBulk;
            SendSmall(g_bulk, &tag_bulk, 1);
            Pump();
        }
        if (g_cfg.cap_on && state == 3) est.Update(now);
        if (state == 3) {
            if (p_done.load()) {
                Finish(true);
                break;
            }
            if (double(now - bulk_t0) / 1e9 > g_cfg.cap) {
                Finish(false);
                break;
            }
        }
        uint8_t rec[kRec];
        std::memset(rec, 0, sizeof(rec));
        ++seq;
        Put64(rec, seq);
        Put64(rec + 8, NowNs());
        const uint32_t phase = state == 1 ? 2u : (state == 2 ? 0u : 1u);
        std::memcpy(rec + 16, &phase, 4);
        SendSmall(g_e1, rec, kRec);
    }
}

QUIC_STATUS QUIC_API ConnCb(HQUIC, void*, QUIC_CONNECTION_EVENT* ev) {
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED:
        if (g_cfg.sender) {
            std::thread(SenderMain).detach();
        } else {
            g_echo = OpenUni(0xFFFF);
            const uint8_t tag = kTagEcho;
            SendSmall(g_echo, &tag, 1);
        }
        break;
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        auto* rs = new RxStream;
        rs->h = ev->PEER_STREAM_STARTED.Stream;
        rs->bidi = (ev->PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) == 0;
        g_api->SetCallbackHandler(ev->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(RxCb), rs);
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
        std::lock_guard<std::mutex> l(g_mu);
        g_conn_error = "transport shutdown, status " + std::to_string(ev->SHUTDOWN_INITIATED_BY_TRANSPORT.Status) +
                       ", transport error code " + std::to_string(ev->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
        std::lock_guard<std::mutex> l(g_mu);
        if (!g_finished.load() && ev->SHUTDOWN_INITIATED_BY_PEER.ErrorCode != 0) {
            g_conn_error = "peer closed, application error " + std::to_string(ev->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
        }
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        {
            std::lock_guard<std::mutex> l(g_mu);
            g_conn_done = true;
        }
        g_cv.notify_all();
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ListenerCb(HQUIC, void*, QUIC_LISTENER_EVENT* ev) {
    if (ev->Type == QUIC_LISTENER_EVENT_NEW_CONNECTION) {
        g_conn = ev->NEW_CONNECTION.Connection;
        g_api->SetCallbackHandler(g_conn, reinterpret_cast<void*>(ConnCb), nullptr);
        return g_api->ConnectionSetConfiguration(g_conn, g_conf);
    }
    return QUIC_STATUS_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view a = argv[i];
        const char* v = argv[i + 1];
        if (a == "--role") g_cfg.server = std::string_view(v) == "server";
        else if (a == "--duty") g_cfg.sender = std::string_view(v) == "sender";
        else if (a == "--host") g_cfg.host = v;
        else if (a == "--port") g_cfg.port = uint16_t(std::atoi(v));
        else if (a == "--cert") g_cfg.cert = v;
        else if (a == "--key") g_cfg.key = v;
        else if (a == "--cc") g_cfg.cc = v;
        else if (a == "--bulk-bytes") g_cfg.bulk = std::strtoull(v, nullptr, 10);
        else if (a == "--cap-seconds") g_cfg.cap = std::atof(v);
        else if (a == "--samples") g_cfg.samples = v;
        else if (a == "--warmup") g_cfg.warmup = std::atof(v);
        else if (a == "--baseline") g_cfg.baseline = std::atof(v);
        else if (a == "--win-stream") g_cfg.win_stream = std::strtoull(v, nullptr, 10);
        else if (a == "--win-conn") g_cfg.win_conn = std::strtoull(v, nullptr, 10);
        else if (a == "--socket-buffer") continue;
        else if (a == "--cap") g_cfg.cap_on = std::string_view(v) == "bdp";
        else if (a == "--cap-factor") g_cfg.cap_factor = std::atof(v);
        else if (a == "--chunk") g_cfg.chunk = std::min<uint32_t>(kChunkMax, uint32_t(std::strtoul(v, nullptr, 10)));
        else if (a == "--ideal-mult") g_cfg.ideal_mult = uint32_t(std::strtoul(v, nullptr, 10));
        else if (a == "--send-buffering") g_cfg.send_buffering = std::string_view(v) == "1";
        else if (a == "--exec") g_cfg.exec = v;
        else if (a == "--cap-check" || a == "--poll-us" || a == "--no-gso") continue;
        else return 2;
    }
    std::memset(g_pattern, 0x5a, sizeof(g_pattern));

    if (QUIC_FAILED(MsQuicOpen2(&g_api))) return 20;
    const QUIC_REGISTRATION_CONFIG reg_cfg{"r11b", g_cfg.exec == "maxtput" ? QUIC_EXECUTION_PROFILE_TYPE_MAX_THROUGHPUT : QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    if (QUIC_FAILED(g_api->RegistrationOpen(&reg_cfg, &g_reg))) return 21;
    const uint8_t alpn_bytes[] = {'r', '1', '1', 'b'};
    const QUIC_BUFFER alpn{sizeof(alpn_bytes), const_cast<uint8_t*>(alpn_bytes)};
    QUIC_SETTINGS st{};
    st.IdleTimeoutMs = 120000;
    st.IsSet.IdleTimeoutMs = TRUE;
    st.CongestionControlAlgorithm = g_cfg.cc == "bbr" ? QUIC_CONGESTION_CONTROL_ALGORITHM_BBR : QUIC_CONGESTION_CONTROL_ALGORITHM_CUBIC;
    st.IsSet.CongestionControlAlgorithm = TRUE;
    st.SendBufferingEnabled = g_cfg.send_buffering ? TRUE : FALSE;
    st.IsSet.SendBufferingEnabled = TRUE;
    st.StreamRecvWindowDefault = uint32_t(g_cfg.win_stream);
    st.IsSet.StreamRecvWindowDefault = TRUE;
    st.ConnFlowControlWindow = uint32_t(g_cfg.win_conn);
    st.IsSet.ConnFlowControlWindow = TRUE;
    st.PeerUnidiStreamCount = 8;
    st.IsSet.PeerUnidiStreamCount = TRUE;
    st.PeerBidiStreamCount = 8;
    st.IsSet.PeerBidiStreamCount = TRUE;
    if (QUIC_FAILED(g_api->ConfigurationOpen(g_reg, &alpn, 1, &st, sizeof(st), nullptr, &g_conf))) return 22;
    QUIC_CREDENTIAL_CONFIG cred{};
    QUIC_CERTIFICATE_FILE files{};
    if (g_cfg.server) {
        files.CertificateFile = const_cast<char*>(g_cfg.cert.c_str());
        files.PrivateKeyFile = const_cast<char*>(g_cfg.key.c_str());
        cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        cred.CertificateFile = &files;
    } else {
        cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
        cred.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
    if (QUIC_FAILED(g_api->ConfigurationLoadCredential(g_conf, &cred))) return 23;

    if (g_cfg.server) {
        if (QUIC_FAILED(g_api->ListenerOpen(g_reg, ListenerCb, nullptr, &g_listener))) return 24;
        QUIC_ADDR addr{};
        QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
        QuicAddrSetPort(&addr, g_cfg.port);
        if (QUIC_FAILED(g_api->ListenerStart(g_listener, &alpn, 1, &addr))) return 25;
        std::printf("LISTENING\n");
        std::fflush(stdout);
    } else {
        if (QUIC_FAILED(g_api->ConnectionOpen(g_reg, ConnCb, nullptr, &g_conn))) return 26;
        if (QUIC_FAILED(g_api->ConnectionStart(g_conn, g_conf, QUIC_ADDRESS_FAMILY_INET, g_cfg.host.c_str(), g_cfg.port))) return 27;
    }

    {
        std::unique_lock<std::mutex> lock(g_mu);
        g_cv.wait(lock, [] { return g_finished.load() || g_conn_done; });
    }
    if (g_cfg.sender) {
        Finish(false);
    } else {
        std::string err;
        {
            std::lock_guard<std::mutex> l(g_mu);
            err = g_conn_error;
        }
        std::printf("RECEIVER {\"lib\":\"msquic\",\"bulk_bytes\":%llu,\"done\":%s,\"connection_error\":\"%s\"}\n",
                    (unsigned long long)rx_bytes.load(), rx_done.load() ? "true" : "false", err.c_str());
        std::fflush(stdout);
    }
    if (g_conn != nullptr && g_cfg.sender) {
        g_api->ConnectionShutdown(g_conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
        std::unique_lock<std::mutex> lock(g_mu);
        g_cv.wait_for(lock, std::chrono::seconds(3), [] { return g_conn_done; });
    }
    std::_Exit(0);
}
