// Common MsQuic client for the QUICPerf "perf" ALPN: small events interleaved with one big download.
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
#include <vector>

#include "msquic.h"

namespace {

constexpr uint32_t kEventHz = 120;
constexpr uint32_t kEventBytes = 64;

const QUIC_API_TABLE* g_api = nullptr;
HQUIC g_registration = nullptr;
HQUIC g_configuration = nullptr;
HQUIC g_connection = nullptr;

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_connected = false;
bool g_connection_done = false;
std::string g_connection_error;

enum Phase : int { kBaseline = 0, kLoaded = 1 };

std::mutex g_samples_mutex;
std::vector<uint64_t> g_samples[2];
std::atomic<uint64_t> g_events_started[2];
std::atomic<uint64_t> g_events_failed[2];

std::atomic<uint64_t> g_bulk_bytes{0};
std::atomic<bool> g_bulk_fin{false};
std::atomic<bool> g_bulk_failed{false};
std::atomic<bool> g_bulk_closed{false};
std::atomic<bool> g_conn_dead{false};
std::atomic<uint64_t> g_bulk_end_ns{0};
uint64_t g_bulk_start_ns = 0;

uint64_t NowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

void PutBe64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = uint8_t(v);
        v >>= 8;
    }
}

uint64_t Quantile(std::vector<uint64_t> values, double q) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    size_t index = size_t(std::ceil(q * double(values.size())));
    if (index == 0) index = 1;
    if (index > values.size()) index = values.size();
    return values[index - 1];
}

struct EventStream {
    uint64_t start_ns = 0;
    uint64_t received = 0;
    int phase = kBaseline;
    bool finished = false;
    bool failed = false;
    uint8_t request[kEventBytes] = {};
    QUIC_BUFFER buffer{kEventBytes, request};
};

QUIC_STATUS QUIC_API EventCallback(HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
    auto* e = static_cast<EventStream*>(context);
    switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE:
        e->received += event->RECEIVE.TotalBufferLength;
        if ((event->RECEIVE.Flags & QUIC_RECEIVE_FLAG_FIN) && !e->finished) {
            e->finished = true;
            const uint64_t elapsed = NowNs() - e->start_ns;
            if (e->received == kEventBytes) {
                std::lock_guard<std::mutex> lock(g_samples_mutex);
                g_samples[e->phase].push_back(elapsed);
            } else {
                e->failed = true;
            }
        }
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        e->failed = true;
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        if (!e->finished || e->failed) g_events_failed[e->phase].fetch_add(1);
        g_api->StreamClose(stream);
        delete e;
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

struct BulkStream {
    uint8_t request[kEventBytes] = {};
    QUIC_BUFFER buffer{kEventBytes, request};
};

QUIC_STATUS QUIC_API BulkCallback(HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
    auto* b = static_cast<BulkStream*>(context);
    switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE:
        g_bulk_bytes.fetch_add(event->RECEIVE.TotalBufferLength);
        if (event->RECEIVE.Flags & QUIC_RECEIVE_FLAG_FIN) {
            g_bulk_end_ns.store(NowNs());
            g_bulk_fin.store(true);
        }
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        g_bulk_failed.store(true);
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        g_bulk_closed.store(true);
        g_api->StreamClose(stream);
        delete b;
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ConnectionCallback(HQUIC, void*, QUIC_CONNECTION_EVENT* event) {
    std::lock_guard<std::mutex> lock(g_mutex);
    switch (event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED:
        g_connected = true;
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        g_connection_error = "transport shutdown, status " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status) +
                             ", transport error code " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
        g_conn_dead.store(true);
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
        g_connection_error = "peer shutdown, code " + std::to_string(event->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
        g_conn_dead.store(true);
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        g_connection_done = true;
        g_conn_dead.store(true);
        break;
    default:
        break;
    }
    g_cv.notify_all();
    return QUIC_STATUS_SUCCESS;
}

bool StartEvent(int phase) {
    if (g_conn_dead.load()) {
        g_events_started[phase].fetch_add(1);
        g_events_failed[phase].fetch_add(1);
        return false;
    }
    auto* e = new EventStream;
    e->phase = phase;
    PutBe64(e->request, kEventBytes);
    HQUIC stream = nullptr;
    g_events_started[phase].fetch_add(1);
    if (QUIC_FAILED(g_api->StreamOpen(g_connection, QUIC_STREAM_OPEN_FLAG_NONE, EventCallback, e, &stream))) {
        g_events_failed[phase].fetch_add(1);
        delete e;
        return false;
    }
    if (QUIC_FAILED(g_api->StreamStart(stream, QUIC_STREAM_START_FLAG_NONE))) {
        g_events_failed[phase].fetch_add(1);
        g_api->StreamClose(stream);
        delete e;
        return false;
    }
    e->start_ns = NowNs();
    if (QUIC_FAILED(g_api->StreamSend(stream, &e->buffer, 1, QUIC_SEND_FLAG_FIN, nullptr))) {
        g_api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        return false;
    }
    return true;
}

HQUIC StartBulk(uint64_t bytes) {
    auto* b = new BulkStream;
    PutBe64(b->request, bytes);
    HQUIC stream = nullptr;
    if (QUIC_FAILED(g_api->StreamOpen(g_connection, QUIC_STREAM_OPEN_FLAG_NONE, BulkCallback, b, &stream))) {
        delete b;
        return nullptr;
    }
    if (QUIC_FAILED(g_api->StreamStart(stream, QUIC_STREAM_START_FLAG_NONE))) {
        g_api->StreamClose(stream);
        delete b;
        return nullptr;
    }
    g_bulk_start_ns = NowNs();
    if (QUIC_FAILED(g_api->StreamSend(stream, &b->buffer, 1, QUIC_SEND_FLAG_FIN, nullptr))) {
        g_api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        return nullptr;
    }
    return stream;
}

void SleepUntil(uint64_t target_ns) {
    timespec ts{};
    ts.tv_sec = time_t(target_ns / 1000000000ull);
    ts.tv_nsec = long(target_ns % 1000000000ull);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

void FailJson(const std::string& error) {
    std::printf("{\"ok\":false,\"mode\":\"perf-interleave\",\"error\":\"%s\"}\n", error.c_str());
}

void PrintStats(const char* name, int phase) {
    std::vector<uint64_t> samples;
    {
        std::lock_guard<std::mutex> lock(g_samples_mutex);
        samples = g_samples[phase];
    }
    std::printf("\"%s\":{\"started\":%llu,\"completed\":%zu,\"failed\":%llu,\"p50_us\":%.1f,\"p99_us\":%.1f,\"max_us\":%.1f}",
                name, (unsigned long long)g_events_started[phase].load(), samples.size(),
                (unsigned long long)g_events_failed[phase].load(),
                double(Quantile(samples, 0.50)) / 1000.0, double(Quantile(samples, 0.99)) / 1000.0,
                samples.empty() ? 0.0 : double(*std::max_element(samples.begin(), samples.end())) / 1000.0);
}

}  // namespace

int main(int argc, char** argv) {
    std::string host = "localhost";
    uint16_t port = 4433;
    uint64_t bulk_bytes = uint64_t(256) << 20;
    double baseline_seconds = 4;
    double max_bulk_seconds = 120;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string_view arg = argv[i];
        const char* value = argv[i + 1];
        if (arg == "--host") host = value;
        else if (arg == "--port") port = uint16_t(std::atoi(value));
        else if (arg == "--bulk-bytes") bulk_bytes = std::strtoull(value, nullptr, 10);
        else if (arg == "--baseline-seconds") baseline_seconds = std::atof(value);
        else if (arg == "--max-bulk-seconds") max_bulk_seconds = std::atof(value);
        else { FailJson("unknown option"); return 2; }
    }

    if (QUIC_FAILED(MsQuicOpen2(&g_api))) { FailJson("MsQuicOpen2 failed"); return 1; }
    const QUIC_REGISTRATION_CONFIG registration_config{"perf-interleave", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    if (QUIC_FAILED(g_api->RegistrationOpen(&registration_config, &g_registration))) { FailJson("RegistrationOpen failed"); return 1; }

    const uint8_t alpn_bytes[] = {'p', 'e', 'r', 'f'};
    const QUIC_BUFFER alpn{sizeof(alpn_bytes), const_cast<uint8_t*>(alpn_bytes)};
    QUIC_SETTINGS settings{};
    settings.IdleTimeoutMs = 120000;
    settings.IsSet.IdleTimeoutMs = TRUE;
    settings.CongestionControlAlgorithm = QUIC_CONGESTION_CONTROL_ALGORITHM_CUBIC;
    settings.IsSet.CongestionControlAlgorithm = TRUE;
    settings.StreamRecvWindowDefault = 64u << 20;
    settings.IsSet.StreamRecvWindowDefault = TRUE;
    settings.ConnFlowControlWindow = 128u << 20;
    settings.IsSet.ConnFlowControlWindow = TRUE;
    settings.PeerBidiStreamCount = 0;
    settings.IsSet.PeerBidiStreamCount = TRUE;
    if (QUIC_FAILED(g_api->ConfigurationOpen(g_registration, &alpn, 1, &settings, sizeof(settings), nullptr, &g_configuration))) {
        FailJson("ConfigurationOpen failed");
        return 1;
    }
    QUIC_CREDENTIAL_CONFIG credential{};
    credential.Type = QUIC_CREDENTIAL_TYPE_NONE;
    credential.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    if (QUIC_FAILED(g_api->ConfigurationLoadCredential(g_configuration, &credential))) { FailJson("ConfigurationLoadCredential failed"); return 1; }

    if (QUIC_FAILED(g_api->ConnectionOpen(g_registration, ConnectionCallback, nullptr, &g_connection))) { FailJson("ConnectionOpen failed"); return 1; }
    if (QUIC_FAILED(g_api->ConnectionStart(g_connection, g_configuration, QUIC_ADDRESS_FAMILY_INET, host.c_str(), port))) {
        FailJson("ConnectionStart failed");
        return 1;
    }
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        if (!g_cv.wait_for(lock, std::chrono::seconds(20), [] { return g_connected || g_connection_done; }) || !g_connected) {
            FailJson("connection did not complete: " + g_connection_error);
            return 1;
        }
    }

    const uint64_t period_ns = 1000000000ull / kEventHz;
    uint64_t next = NowNs();
    const uint64_t baseline_end = next + uint64_t(baseline_seconds * 1e9);
    while (next < baseline_end) {
        SleepUntil(next);
        StartEvent(kBaseline);
        next += period_ns;
    }

    HQUIC bulk = StartBulk(bulk_bytes);
    if (bulk == nullptr) { FailJson("could not start bulk stream"); return 1; }
    const uint64_t loaded_start = NowNs();
    const uint64_t loaded_deadline = loaded_start + uint64_t(max_bulk_seconds * 1e9);
    bool timed_out = false;
    while (!g_bulk_fin.load() && !g_bulk_failed.load() && !g_conn_dead.load()) {
        const uint64_t now = NowNs();
        if (now >= loaded_deadline) {
            timed_out = true;
            break;
        }
        SleepUntil(next);
        StartEvent(kLoaded);
        next += period_ns;
    }
    const uint64_t bulk_stop_ns = g_bulk_fin.load() ? g_bulk_end_ns.load() : NowNs();
    const uint64_t bulk_received = g_bulk_bytes.load();
    if (timed_out && !g_bulk_closed.load() && !g_conn_dead.load()) g_api->StreamShutdown(bulk, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
    SleepUntil(NowNs() + 1500000000ull);

    const double bulk_ms = double(bulk_stop_ns - g_bulk_start_ns) / 1e6;
    const double goodput_mbit = bulk_ms > 0 ? double(bulk_received) * 8.0 / (bulk_ms * 1000.0) : 0.0;
    std::vector<uint64_t> base, load;
    {
        std::lock_guard<std::mutex> lock(g_samples_mutex);
        base = g_samples[kBaseline];
        load = g_samples[kLoaded];
    }
    const double added_p50 = (double(Quantile(load, 0.50)) - double(Quantile(base, 0.50))) / 1000.0;
    const double added_p99 = (double(Quantile(load, 0.99)) - double(Quantile(base, 0.99))) / 1000.0;
    std::printf("{\"ok\":%s,\"mode\":\"perf-interleave\",", (!g_bulk_failed.load() && !g_conn_dead.load() && !base.empty() && !load.empty()) ? "true" : "false");
    PrintStats("baseline", kBaseline);
    std::printf(",");
    PrintStats("loaded", kLoaded);
    std::printf(",\"added_p50_us\":%.1f,\"added_p99_us\":%.1f,\"bulk_requested_bytes\":%llu,\"bulk_received_bytes\":%llu,"
                "\"bulk_completed\":%s,\"bulk_ms\":%.1f,\"bulk_goodput_mbit_s\":%.2f,\"connection_error\":\"%s\"}\n",
                added_p50, added_p99, (unsigned long long)bulk_bytes, (unsigned long long)bulk_received,
                g_bulk_fin.load() ? "true" : "false", bulk_ms, goodput_mbit, g_connection_error.c_str());
    std::fflush(stdout);

    g_api->ConnectionShutdown(g_connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        g_cv.wait_for(lock, std::chrono::seconds(5), [] { return g_connection_done; });
    }
    g_api->ConnectionClose(g_connection);
    g_api->ConfigurationClose(g_configuration);
    g_api->RegistrationClose(g_registration);
    MsQuicClose(g_api);
    return 0;
}
