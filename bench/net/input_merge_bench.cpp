// MsQuic benchmark of distinct versus merged unsent input records, using the core dv::input::Stream and encoding.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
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
#include "davinci/bytes.hpp"
#include "davinci/input.hpp"

namespace {

constexpr uint32_t kTickHz = 240;
constexpr uint32_t kTicksPerFlush = 4;
constexpr size_t kLanes = 4;
constexpr size_t kMaxRecordsPerLaneFrame = 10;
constexpr uint64_t kMinOutstandingBytes = 4096;
constexpr uint32_t kMagic = 0x44564946u;
constexpr size_t kHeaderBytes = 16;
constexpr uint64_t kDrainTimeoutNs = 120ull * 1000000000ull;

const QUIC_API_TABLE* g_api = nullptr;
HQUIC g_registration = nullptr;
HQUIC g_configuration = nullptr;
volatile std::sig_atomic_t g_stop = 0;

uint64_t NowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

void SleepUntil(uint64_t target_ns) {
    timespec ts{};
    ts.tv_sec = time_t(target_ns / 1000000000ull);
    ts.tv_nsec = long(target_ns % 1000000000ull);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

uint64_t Quantile(std::vector<uint64_t> values, double q) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    size_t index = size_t(std::ceil(q * double(values.size())));
    if (index == 0) index = 1;
    if (index > values.size()) index = values.size();
    return values[index - 1];
}

void PutU32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
void PutU64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }
uint32_t GetU32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

struct Result {
    uint64_t frames = 0;
    uint64_t records = 0;
    uint64_t decode_errors = 0;
    uint64_t hover = 0, axis = 0, motion = 0, edges = 0;
    double motion_x = 0, motion_y = 0;
    double last_hover_x = 0, last_axis_x = 0;
    uint64_t frame_age_p50_ns = 0, frame_age_p99_ns = 0, frame_age_max_ns = 0, last_frame_age_ns = 0;
    uint64_t record_age_p50_ns = 0, record_age_p99_ns = 0;
    uint64_t app_bytes = 0;
};

const dv::Id kTarget{0, 1};
const dv::Id kSources[kLanes] = {{1, 1}, {1, 2}, {1, 3}, {1, 4}};

float MotionDx(uint64_t tick) { return float((tick % 11) + 1) * 0.001f; }
float MotionDy(uint64_t tick) { return -float((tick % 7) + 1) * 0.002f; }
double HoverX(uint64_t tick) { return double((tick * 17) % 1000) / 1000.0; }
double AxisX(uint64_t tick) { return double(int(tick % 17) - 8) / 8.0; }

// ---- Server ----

struct ServerStream {
    std::vector<uint8_t> buffer;
    Result result;
    std::vector<uint64_t> frame_ages;
    std::vector<uint64_t> record_ages;
    QUIC_BUFFER reply{sizeof(Result), nullptr};
};

void ParseServerFrames(ServerStream* s) {
    size_t used = 0;
    while (s->buffer.size() - used >= kHeaderBytes) {
        const uint8_t* head = s->buffer.data() + used;
        if (GetU32(head) != kMagic) {
            ++s->result.decode_errors;
            s->buffer.clear();
            return;
        }
        const uint32_t payload = GetU32(head + 4);
        if (s->buffer.size() - used < kHeaderBytes + payload) break;
        const uint64_t arrival = NowNs();
        const uint8_t* body = head + kHeaderBytes;
        uint64_t newest = 0;
        size_t at = 0;
        bool bad = payload < 4;
        uint32_t runs = bad ? 0 : GetU32(body);
        at = 4;
        for (uint32_t i = 0; i < runs && !bad; ++i) {
            if (payload - at < 4) { bad = true; break; }
            const uint32_t length = GetU32(body + at);
            at += 4;
            if (payload - at < length) { bad = true; break; }
            dv::Reader reader(reinterpret_cast<const std::byte*>(body + at), length);
            std::vector<dv::input::Input> records;
            if (!dv::input::decode(reader, records) || !reader.done()) { bad = true; break; }
            at += length;
            for (const dv::input::Input& in : records) {
                ++s->result.records;
                newest = std::max(newest, in.time_ns);
                s->record_ages.push_back(arrival - in.time_ns);
                if (in.kind == dv::input::Kind::Pointer && in.phase == dv::input::Phase::Hover) {
                    ++s->result.hover;
                    s->result.last_hover_x = in.at.x;
                } else if (in.kind == dv::input::Kind::Axis) {
                    ++s->result.axis;
                    s->result.last_axis_x = in.at.x;
                } else if (in.kind == dv::input::Kind::Motion) {
                    ++s->result.motion;
                    s->result.motion_x += in.delta.x;
                    s->result.motion_y += in.delta.y;
                } else {
                    ++s->result.edges;
                }
            }
        }
        if (bad) {
            ++s->result.decode_errors;
        } else {
            ++s->result.frames;
            s->frame_ages.push_back(arrival - newest);
            s->result.last_frame_age_ns = arrival - newest;
        }
        used += kHeaderBytes + payload;
    }
    s->buffer.erase(s->buffer.begin(), s->buffer.begin() + std::ptrdiff_t(used));
}

QUIC_STATUS QUIC_API ServerStreamCallback(HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
    auto* s = static_cast<ServerStream*>(context);
    switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE:
        for (uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
            const QUIC_BUFFER& b = event->RECEIVE.Buffers[i];
            s->buffer.insert(s->buffer.end(), b.Buffer, b.Buffer + b.Length);
            s->result.app_bytes += b.Length;
        }
        ParseServerFrames(s);
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        s->result.frame_age_p50_ns = Quantile(s->frame_ages, 0.50);
        s->result.frame_age_p99_ns = Quantile(s->frame_ages, 0.99);
        s->result.frame_age_max_ns = s->frame_ages.empty() ? 0 : *std::max_element(s->frame_ages.begin(), s->frame_ages.end());
        s->result.record_age_p50_ns = Quantile(s->record_ages, 0.50);
        s->result.record_age_p99_ns = Quantile(s->record_ages, 0.99);
        s->reply.Buffer = reinterpret_cast<uint8_t*>(&s->result);
        g_api->StreamSend(stream, &s->reply, 1, QUIC_SEND_FLAG_FIN, nullptr);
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

QUIC_STATUS QUIC_API ServerConnectionCallback(HQUIC connection, void*, QUIC_CONNECTION_EVENT* event) {
    switch (event->Type) {
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
        g_api->SetCallbackHandler(event->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(ServerStreamCallback), new ServerStream);
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        g_api->ConnectionClose(connection);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ServerListenerCallback(HQUIC, void*, QUIC_LISTENER_EVENT* event) {
    if (event->Type == QUIC_LISTENER_EVENT_NEW_CONNECTION) {
        g_api->SetCallbackHandler(event->NEW_CONNECTION.Connection, reinterpret_cast<void*>(ServerConnectionCallback), nullptr);
        return g_api->ConnectionSetConfiguration(event->NEW_CONNECTION.Connection, g_configuration);
    }
    return QUIC_STATUS_SUCCESS;
}

void StopHandler(int) { g_stop = 1; }

bool OpenRuntime(const QUIC_BUFFER& alpn, bool server, const std::string& certificate, const std::string& key) {
    if (QUIC_FAILED(MsQuicOpen2(&g_api))) return false;
    const QUIC_REGISTRATION_CONFIG registration_config{"input-merge-bench", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    if (QUIC_FAILED(g_api->RegistrationOpen(&registration_config, &g_registration))) return false;
    QUIC_SETTINGS settings{};
    settings.IdleTimeoutMs = 120000;
    settings.IsSet.IdleTimeoutMs = TRUE;
    settings.CongestionControlAlgorithm = QUIC_CONGESTION_CONTROL_ALGORITHM_CUBIC;
    settings.IsSet.CongestionControlAlgorithm = TRUE;
    settings.SendBufferingEnabled = FALSE;
    settings.IsSet.SendBufferingEnabled = TRUE;
    if (server) {
        settings.PeerBidiStreamCount = 4;
        settings.IsSet.PeerBidiStreamCount = TRUE;
    }
    if (QUIC_FAILED(g_api->ConfigurationOpen(g_registration, &alpn, 1, &settings, sizeof(settings), nullptr, &g_configuration))) return false;
    QUIC_CREDENTIAL_CONFIG credential{};
    QUIC_CERTIFICATE_FILE files{};
    if (server) {
        files.CertificateFile = const_cast<char*>(certificate.c_str());
        files.PrivateKeyFile = const_cast<char*>(key.c_str());
        credential.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        credential.CertificateFile = &files;
    } else {
        credential.Type = QUIC_CREDENTIAL_TYPE_NONE;
        credential.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
    return QUIC_SUCCEEDED(g_api->ConfigurationLoadCredential(g_configuration, &credential));
}

const uint8_t kAlpnBytes[] = {'d', 'v', '-', 'i', 'n', 'p', 'u', 't', '-', 'b', 'e', 'n', 'c', 'h'};
const QUIC_BUFFER kAlpn{sizeof(kAlpnBytes), const_cast<uint8_t*>(kAlpnBytes)};

int RunServer(uint16_t port, const std::string& certificate, const std::string& key) {
    if (!OpenRuntime(kAlpn, true, certificate, key)) {
        std::fprintf(stderr, "{\"server\":\"error\",\"error\":\"MsQuic setup failed\"}\n");
        return 1;
    }
    HQUIC listener = nullptr;
    if (QUIC_FAILED(g_api->ListenerOpen(g_registration, ServerListenerCallback, nullptr, &listener))) return 1;
    QUIC_ADDR address{};
    QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_UNSPEC);
    QuicAddrSetPort(&address, port);
    if (QUIC_FAILED(g_api->ListenerStart(listener, &kAlpn, 1, &address))) {
        std::fprintf(stderr, "{\"server\":\"error\",\"error\":\"ListenerStart failed\"}\n");
        return 1;
    }
    std::signal(SIGTERM, StopHandler);
    std::signal(SIGINT, StopHandler);
    std::printf("{\"server\":\"listening\",\"port\":%u}\n", unsigned(port));
    std::fflush(stdout);
    while (!g_stop) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g_api->ListenerClose(listener);
    g_api->ConfigurationClose(g_configuration);
    g_api->RegistrationClose(g_registration);
    MsQuicClose(g_api);
    return 0;
}

// ---- Client ----

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_connected = false;
bool g_connection_done = false;
bool g_result_ready = false;
std::vector<uint8_t> g_reply;
std::atomic<uint64_t> g_outstanding{0};
std::atomic<bool> g_stream_closed{false};
std::string g_connection_error;
std::atomic<uint64_t> g_ideal{kMinOutstandingBytes};

struct SendContext {
    std::vector<uint8_t> bytes;
    QUIC_BUFFER buffer{};
};

QUIC_STATUS QUIC_API ClientStreamCallback(HQUIC stream, void*, QUIC_STREAM_EVENT* event) {
    switch (event->Type) {
    case QUIC_STREAM_EVENT_SEND_COMPLETE: {
        auto* send = static_cast<SendContext*>(event->SEND_COMPLETE.ClientContext);
        if (send != nullptr) {
            g_outstanding.fetch_sub(send->bytes.size());
            delete send;
        }
        break;
    }
    case QUIC_STREAM_EVENT_IDEAL_SEND_BUFFER_SIZE:
        g_ideal.store(event->IDEAL_SEND_BUFFER_SIZE.ByteCount);
        break;
    case QUIC_STREAM_EVENT_RECEIVE: {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
            const QUIC_BUFFER& b = event->RECEIVE.Buffers[i];
            g_reply.insert(g_reply.end(), b.Buffer, b.Buffer + b.Length);
        }
        if (g_reply.size() >= sizeof(Result)) g_result_ready = true;
        g_cv.notify_all();
        break;
    }
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        g_stream_closed.store(true);
        g_api->StreamClose(stream);
        g_cv.notify_all();
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ClientConnectionCallback(HQUIC, void*, QUIC_CONNECTION_EVENT* event) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (event->Type == QUIC_CONNECTION_EVENT_CONNECTED) g_connected = true;
    if (event->Type == QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT) {
        g_connection_error = "transport shutdown, status " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status) +
                             ", transport error code " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
    }
    if (event->Type == QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE) g_connection_done = true;
    g_cv.notify_all();
    return QUIC_STATUS_SUCCESS;
}

struct Lane {
    dv::input::Stream stream;
    uint64_t cursor = 0;
};

dv::input::Input MakeRecord(size_t lane, uint64_t tick, uint64_t time_ns) {
    dv::input::Input in{};
    in.target = kTarget;
    in.source = kSources[lane];
    in.step = tick + 1;
    in.time_ns = time_ns;
    if (lane == 0) {
        in.kind = dv::input::Kind::Pointer;
        in.phase = dv::input::Phase::Hover;
        in.pointer = 1;
        in.at.x = HoverX(tick);
        in.at.y = double((tick * 29) % 1000) / 1000.0;
        in.screen.x = float((tick * 3) % 200) * 0.5f;
        in.screen.y = float((tick * 5) % 160) * 0.5f;
    } else if (lane == 1) {
        in.kind = dv::input::Kind::Axis;
        in.phase = dv::input::Phase::Move;
        in.code = 3;
        in.at.x = AxisX(tick);
    } else if (lane == 2) {
        in.kind = dv::input::Kind::Motion;
        in.phase = dv::input::Phase::Move;
        in.delta.x = MotionDx(tick);
        in.delta.y = MotionDy(tick);
    }
    return in;
}

bool EdgeRecord(uint64_t tick, uint64_t time_ns, dv::input::Input& in) {
    const uint64_t phase = tick % 48;
    if (phase > 3) return false;
    in = {};
    in.target = kTarget;
    in.source = kSources[3];
    in.step = tick + 1;
    in.time_ns = time_ns;
    if (phase < 2) {
        in.kind = dv::input::Kind::Pointer;
        in.phase = phase == 0 ? dv::input::Phase::Down : dv::input::Phase::Up;
        in.pointer = 2;
        in.at.x = 0.5;
        in.at.y = 0.5;
    } else {
        in.kind = dv::input::Kind::Key;
        in.phase = phase == 2 ? dv::input::Phase::Down : dv::input::Phase::Up;
        in.code = 30;
    }
    return true;
}

struct ClientStats {
    uint64_t generated = 0;
    uint64_t serialized = 0;
    uint64_t encoded_bytes = 0;
    uint64_t stream_bytes = 0;
    uint64_t frames = 0;
    uint64_t edges_generated = 0;
    uint64_t skipped_flushes = 0;
    double motion_x = 0, motion_y = 0;
};

bool Flush(HQUIC stream, std::vector<Lane>& lanes, bool merge, ClientStats& stats, uint64_t& batch) {
    bool pending = false;
    for (Lane& lane : lanes) pending = pending || !lane.stream.after(lane.cursor).empty();
    if (!pending) return false;
    if (g_stream_closed.load()) return false;
    if (g_outstanding.load() > std::max(g_ideal.load(), kMinOutstandingBytes)) {
        ++stats.skipped_flushes;
        return true;
    }
    std::vector<uint8_t> payload(4);
    uint32_t runs = 0;
    for (Lane& lane : lanes) {
        auto records = lane.stream.after(lane.cursor);
        const size_t count = std::min(records.size(), kMaxRecordsPerLaneFrame);
        if (count == 0) continue;
        dv::Writer writer;
        dv::input::encode(writer, records.first(count));
        const uint32_t length = uint32_t(writer.size());
        const size_t at = payload.size();
        payload.resize(at + 4 + length);
        PutU32(payload.data() + at, length);
        std::memcpy(payload.data() + at + 4, writer.buf().data(), length);
        ++runs;
        stats.serialized += count;
        stats.encoded_bytes += length;
        lane.cursor = records[count - 1].seq;
        lane.stream.sent(lane.cursor);
        lane.stream.ack(lane.cursor);
    }
    PutU32(payload.data(), runs);
    auto* send = new SendContext;
    send->bytes.resize(kHeaderBytes + payload.size());
    PutU32(send->bytes.data(), kMagic);
    PutU32(send->bytes.data() + 4, uint32_t(payload.size()));
    PutU64(send->bytes.data() + 8, batch++);
    std::memcpy(send->bytes.data() + kHeaderBytes, payload.data(), payload.size());
    send->buffer = {uint32_t(send->bytes.size()), send->bytes.data()};
    stats.stream_bytes += send->bytes.size();
    ++stats.frames;
    g_outstanding.fetch_add(send->bytes.size());
    if (QUIC_FAILED(g_api->StreamSend(stream, &send->buffer, 1, QUIC_SEND_FLAG_NONE, send))) {
        g_outstanding.fetch_sub(send->bytes.size());
        delete send;
        return false;
    }
    (void)merge;
    return true;
}

int RunClient(const std::string& host, uint16_t port, bool merge, double seconds) {
    if (!OpenRuntime(kAlpn, false, "", "")) {
        std::printf("{\"ok\":false,\"error\":\"MsQuic setup failed\"}\n");
        return 1;
    }
    HQUIC connection = nullptr;
    if (QUIC_FAILED(g_api->ConnectionOpen(g_registration, ClientConnectionCallback, nullptr, &connection)) ||
        QUIC_FAILED(g_api->ConnectionStart(connection, g_configuration, QUIC_ADDRESS_FAMILY_INET, host.c_str(), port))) {
        std::printf("{\"ok\":false,\"error\":\"connection start failed\"}\n");
        return 1;
    }
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        if (!g_cv.wait_for(lock, std::chrono::seconds(20), [] { return g_connected || g_connection_done; }) || !g_connected) {
            std::printf("{\"ok\":false,\"error\":\"connection did not complete\"}\n");
            return 1;
        }
    }
    HQUIC stream = nullptr;
    if (QUIC_FAILED(g_api->StreamOpen(connection, QUIC_STREAM_OPEN_FLAG_NONE, ClientStreamCallback, nullptr, &stream)) ||
        QUIC_FAILED(g_api->StreamStart(stream, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
        std::printf("{\"ok\":false,\"error\":\"stream start failed\"}\n");
        return 1;
    }

    std::vector<Lane> lanes(kLanes);
    ClientStats stats;
    uint64_t batch = 0;
    const uint64_t period = 1000000000ull / kTickHz;
    const uint64_t ticks = uint64_t(seconds * kTickHz) / kTicksPerFlush * kTicksPerFlush;
    uint64_t next = NowNs();
    uint64_t last_tick_ns = 0;
    for (uint64_t tick = 0; tick < ticks; ++tick) {
        SleepUntil(next);
        const uint64_t now = NowNs();
        last_tick_ns = now;
        for (size_t l = 0; l < 3; ++l) {
            const dv::input::Input in = MakeRecord(l, tick, now);
            ++stats.generated;
            const uint64_t number = lanes[l].stream.push(in);
            if (!merge) lanes[l].stream.sent(number);
        }
        dv::input::Input edge{};
        if (EdgeRecord(tick, now, edge)) {
            ++stats.generated;
            ++stats.edges_generated;
            lanes[3].stream.sent(lanes[3].stream.push(edge));
        }
        stats.motion_x += MotionDx(tick);
        stats.motion_y += MotionDy(tick);
        if ((tick + 1) % kTicksPerFlush == 0) Flush(stream, lanes, merge, stats, batch);
        next += period;
    }

    const uint64_t drain_start = NowNs();
    bool drained = true;
    while (true) {
        const bool more = Flush(stream, lanes, merge, stats, batch);
        if (!more && g_outstanding.load() == 0) break;
        if (g_stream_closed.load() || NowNs() - drain_start > kDrainTimeoutNs) {
            drained = false;
            break;
        }
        SleepUntil(NowNs() + 1000000000ull / 60);
    }
    const uint64_t drain_ns = NowNs() - drain_start;
    if (!g_stream_closed.load()) g_api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
    Result result;
    bool got = false;
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        got = g_cv.wait_for(lock, std::chrono::seconds(60), [] { return g_result_ready || g_stream_closed.load(); }) && g_result_ready;
        if (got) std::memcpy(&result, g_reply.data(), sizeof(Result));
    }
    const double last_hover = HoverX(ticks - 1);
    const double last_axis = AxisX(ticks - 1);
    std::printf("{\"ok\":%s,\"mode\":\"input-%s\",\"seconds\":%.1f,\"drained\":%s,\"drain_ms\":%.1f,\"generated\":%llu,\"serialized\":%llu,"
                "\"superseded\":%llu,\"frames\":%llu,\"skipped_flushes\":%llu,\"encoded_bytes\":%llu,\"stream_bytes\":%llu,"
                "\"edges_generated\":%llu,\"edges_received\":%llu,\"received_records\":%llu,\"decode_errors\":%llu,"
                "\"newest_age_p50_us\":%.1f,\"newest_age_p99_us\":%.1f,\"newest_age_max_us\":%.1f,\"last_frame_age_us\":%.1f,"
                "\"record_age_p50_us\":%.1f,\"record_age_p99_us\":%.1f,\"motion_sum_error\":%.6f,\"hover_final_ok\":%s,\"axis_final_ok\":%s,"
                "\"last_sample_to_end_ms\":%.1f,\"connection_error\":\"%s\"}\n",
                (got && drained && result.decode_errors == 0) ? "true" : "false", merge ? "merge" : "distinct", seconds,
                drained ? "true" : "false", double(drain_ns) / 1e6, (unsigned long long)stats.generated,
                (unsigned long long)stats.serialized, (unsigned long long)(stats.generated - stats.serialized),
                (unsigned long long)stats.frames, (unsigned long long)stats.skipped_flushes, (unsigned long long)stats.encoded_bytes,
                (unsigned long long)stats.stream_bytes, (unsigned long long)stats.edges_generated, (unsigned long long)result.edges,
                (unsigned long long)result.records, (unsigned long long)result.decode_errors, double(result.frame_age_p50_ns) / 1e3,
                double(result.frame_age_p99_ns) / 1e3, double(result.frame_age_max_ns) / 1e3, double(result.last_frame_age_ns) / 1e3,
                double(result.record_age_p50_ns) / 1e3, double(result.record_age_p99_ns) / 1e3,
                std::abs(result.motion_x - stats.motion_x) + std::abs(result.motion_y - stats.motion_y),
                std::abs(result.last_hover_x - last_hover) < 1e-9 ? "true" : "false",
                std::abs(result.last_axis_x - last_axis) < 1e-9 ? "true" : "false",
                double(NowNs() - last_tick_ns) / 1e6, g_connection_error.c_str());
    std::fflush(stdout);
    g_api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        g_cv.wait_for(lock, std::chrono::seconds(5), [] { return g_connection_done; });
    }
    g_api->ConnectionClose(connection);
    g_api->ConfigurationClose(g_configuration);
    g_api->RegistrationClose(g_registration);
    MsQuicClose(g_api);
    return got && drained ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string command = argv[1];
    std::string host = "127.0.0.1", certificate, key, policy = "merge";
    uint16_t port = 4444;
    double seconds = 10;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string_view arg = argv[i];
        const char* value = argv[i + 1];
        if (arg == "--host") host = value;
        else if (arg == "--port") port = uint16_t(std::atoi(value));
        else if (arg == "--certificate") certificate = value;
        else if (arg == "--private-key") key = value;
        else if (arg == "--policy") policy = value;
        else if (arg == "--seconds") seconds = std::atof(value);
        else return 2;
    }
    if (command == "server") return RunServer(port, certificate, key);
    if (command == "client") return RunClient(host, port, policy == "merge", seconds);
    return 2;
}
