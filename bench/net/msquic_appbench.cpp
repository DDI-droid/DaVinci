// Standalone, benchmark-only MsQuic application workloads for GitHub CI.
// This deliberately uses only the public MsQuic C API. Input records and their
// wire encoding come from core/include/davinci/input.hpp and core/src/input.cpp.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <functional>
#include <new>
#include <limits>
#include <mutex>
#include <signal.h>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <utility>
#include <vector>

#include "msquic.h"
#include "davinci/bytes.hpp"
#include "davinci/input.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr char kAlpnText[] = "dv-msquic-appbench-v1";
constexpr uint32_t kWireMagic = 0x31424151u; // QAB1, little endian.
constexpr uint16_t kWireVersion = 1;
constexpr size_t kWireHeaderSize = 24;
constexpr size_t kMaxFramePayload = 64 * 1024;
constexpr uint64_t kBulkBytes = uint64_t(256) * 1024 * 1024;
constexpr size_t kBulkChunkBytes = 64 * 1024;
constexpr uint64_t kBulkChunks = kBulkBytes / kBulkChunkBytes;
constexpr uint32_t kInputHz = 240;
constexpr uint32_t kFlushHz = 60;
constexpr uint32_t kEventsHz = 120;
constexpr uint32_t kMaxInputSeconds = 60;
constexpr uint32_t kMaxInputBatches = kMaxInputSeconds * kFlushHz;
constexpr size_t kInputResultSize = 80;
constexpr uint32_t kMaxBaselineSeconds = 60;
constexpr uint32_t kMaxBulkSeconds = 300;
constexpr uint64_t kProtocolError = 0xDAB10001ull;
constexpr uint64_t kDefaultIdleTimeoutMs = 240000;
constexpr uint32_t kMaxBulkInFlight = 128; // 8 MiB of bounded payload buffers.
constexpr uint32_t kMaxInputInFlight = 64;
constexpr uint32_t kMaxEventInFlight = 1024;
constexpr uint64_t kMaxEvents = uint64_t(kEventsHz) * kMaxBulkSeconds;

const uint8_t kAlpnBytes[] = "dv-msquic-appbench-v1";
const QUIC_BUFFER kAlpn{uint32_t(sizeof(kAlpnBytes) - 1), const_cast<uint8_t*>(kAlpnBytes)};
const QUIC_REGISTRATION_CONFIG kRegistrationConfig{"dv-msquic-appbench", QUIC_EXECUTION_PROFILE_LOW_LATENCY};

const QUIC_API_TABLE* g_api = nullptr;
volatile sig_atomic_t g_stop_server = 0;

uint64_t RawNowNs() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0) return 0;
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

void PutU16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}
void PutU32(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
void PutU64(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint16_t GetU16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint32_t GetU32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t GetU64(const uint8_t* p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

std::vector<uint8_t> MakeFrame(uint16_t type, uint64_t sequence, std::span<const uint8_t> payload) {
    std::vector<uint8_t> bytes(kWireHeaderSize + payload.size());
    PutU32(bytes.data(), kWireMagic);
    PutU16(bytes.data() + 4, kWireVersion);
    PutU16(bytes.data() + 6, type);
    PutU64(bytes.data() + 8, sequence);
    PutU32(bytes.data() + 16, uint32_t(payload.size()));
    PutU32(bytes.data() + 20, 0);
    if (!payload.empty()) std::memcpy(bytes.data() + kWireHeaderSize, payload.data(), payload.size());
    return bytes;
}

std::string JsonEscape(std::string_view s) {
    std::ostringstream out;
    for (unsigned char c : s) {
        switch (c) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 0x20) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(c) << std::dec;
            else out << char(c);
        }
    }
    return out.str();
}

void PrintErrorJson(std::string_view mode, std::string_view error) {
    std::cout << "{\"ok\":false,\"mode\":\"" << JsonEscape(mode) << "\",\"error\":\"" << JsonEscape(error) << "\"}\n";
}

uint64_t Quantile(std::vector<uint64_t> values, double q) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    size_t index = size_t(std::ceil(q * double(values.size())));
    if (index == 0) index = 1;
    if (index > values.size()) index = values.size();
    return values[index - 1]; // nearest-rank percentile, including p99.
}

uint64_t QuantileSorted(std::span<const uint64_t> values, double q) {
    if (values.empty()) return 0;
    size_t index = size_t(std::ceil(q * double(values.size())));
    if (index == 0) index = 1;
    if (index > values.size()) index = values.size();
    return values[index - 1]; // nearest-rank percentile, including p99.
}

std::string Hex32(uint32_t v) {
    std::ostringstream out;
    out << std::hex << std::setw(8) << std::setfill('0') << v;
    return out.str();
}

void SignalHandler(int) { g_stop_server = 1; }

struct QuicRuntime {
    HQUIC registration = nullptr;
    HQUIC configuration = nullptr;
    bool api_open = false;

    ~QuicRuntime() {
        if (configuration) g_api->ConfigurationClose(configuration);
        if (registration) g_api->RegistrationClose(registration);
        if (api_open) MsQuicClose(g_api);
        g_api = nullptr;
    }

    bool Open(std::string& error) {
        QUIC_STATUS status = MsQuicOpen2(&g_api);
        if (QUIC_FAILED(status)) {
            error = "MsQuicOpen2 failed with status " + std::to_string(status);
            return false;
        }
        api_open = true;
        status = g_api->RegistrationOpen(&kRegistrationConfig, &registration);
        if (QUIC_FAILED(status)) {
            error = "RegistrationOpen failed with status " + std::to_string(status);
            return false;
        }
        return true;
    }

    bool OpenConfiguration(bool server, const std::string& certificate, const std::string& private_key, std::string& error) {
        QUIC_SETTINGS settings{};
        settings.IdleTimeoutMs = kDefaultIdleTimeoutMs;
        settings.IsSet.IdleTimeoutMs = TRUE;
        QUIC_STATUS status = g_api->ConfigurationOpen(registration, &kAlpn, 1, &settings, sizeof(settings), nullptr, &configuration);
        if (QUIC_FAILED(status)) {
            error = "ConfigurationOpen failed with status " + std::to_string(status);
            return false;
        }

        QUIC_CREDENTIAL_CONFIG credential{};
        QUIC_CERTIFICATE_FILE cert_file{};
        if (server) {
            cert_file.CertificateFile = const_cast<char*>(certificate.c_str());
            cert_file.PrivateKeyFile = const_cast<char*>(private_key.c_str());
            credential.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
            credential.CertificateFile = &cert_file;
        } else {
            credential.Type = QUIC_CREDENTIAL_TYPE_NONE;
            credential.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
        }
        status = g_api->ConfigurationLoadCredential(configuration, &credential);
        if (QUIC_FAILED(status)) {
            error = "ConfigurationLoadCredential failed with status " + std::to_string(status);
            return false;
        }
        return true;
    }
};

enum FrameType : uint16_t {
    kEventHello = 1,
    kBulkHello = 2,
    kBulkResult = 3,
    kInputHello = 4,
    kInputBatch = 5,
    kInputDone = 6,
    kInputResult = 7,
};

struct FrameView {
    uint16_t type = 0;
    uint64_t sequence = 0;
    std::span<const uint8_t> payload;
};

// Incremental parser. It never buffers more than one bounded frame and returns
// at most one complete frame per call so callers can switch to raw stream data.
class FrameDecoder {
public:
    size_t Consume(const uint8_t* data, size_t length, FrameView& out, bool& complete) {
        size_t used = 0;
        complete = false;
        out = {};
        while (used < length && !complete && !bad_) {
            if (!have_header_) {
                size_t amount = std::min(length - used, kWireHeaderSize - header_used_);
                std::memcpy(header_.data() + header_used_, data + used, amount);
                header_used_ += amount;
                used += amount;
                if (header_used_ != kWireHeaderSize) break;
                if (GetU32(header_.data()) != kWireMagic || GetU16(header_.data() + 4) != kWireVersion || GetU32(header_.data() + 20) != 0) {
                    bad_ = true;
                    break;
                }
                type_ = GetU16(header_.data() + 6);
                sequence_ = GetU64(header_.data() + 8);
                payload_length_ = GetU32(header_.data() + 16);
                if (payload_length_ > kMaxFramePayload) {
                    bad_ = true;
                    break;
                }
                have_header_ = true;
                if (payload_length_ == 0) complete = true;
            }
            if (have_header_ && !complete) {
                size_t amount = std::min(length - used, size_t(payload_length_) - payload_used_);
                if (amount) std::memcpy(payload_.data() + payload_used_, data + used, amount);
                payload_used_ += amount;
                used += amount;
                if (payload_used_ == payload_length_) complete = true;
            }
        }
        if (complete) out = {type_, sequence_, std::span<const uint8_t>(payload_.data(), payload_length_)};
        return used;
    }

    bool bad() const { return bad_; }
    bool idle() const { return !bad_ && !have_header_ && header_used_ == 0 && payload_used_ == 0; }
    bool complete() const { return !bad_ && have_header_ && payload_used_ == payload_length_; }
    void Reset() {
        header_used_ = payload_used_ = 0;
        have_header_ = false;
        payload_length_ = 0;
        bad_ = false;
    }

private:
    std::array<uint8_t, kWireHeaderSize> header_{};
    std::array<uint8_t, kMaxFramePayload> payload_{};
    size_t header_used_ = 0;
    size_t payload_used_ = 0;
    uint32_t payload_length_ = 0;
    uint16_t type_ = 0;
    uint64_t sequence_ = 0;
    bool have_header_ = false;
    bool bad_ = false;
};

struct SendOp {
    std::vector<uint8_t> bytes;
    QUIC_BUFFER buffer{};
    void* context = nullptr;
    void (*complete)(void*, bool) = nullptr;
};

bool SubmitSend(HQUIC stream, std::vector<uint8_t>&& bytes, QUIC_SEND_FLAGS flags, void* context, void (*complete)(void*, bool)) {
    auto* op = new (std::nothrow) SendOp;
    if (!op) {
        complete(context, true);
        return false;
    }
    op->bytes = std::move(bytes);
    op->buffer.Buffer = op->bytes.data();
    op->buffer.Length = uint32_t(op->bytes.size());
    op->context = context;
    op->complete = complete;
    QUIC_STATUS status = g_api->StreamSend(stream, &op->buffer, 1, flags, op);
    if (QUIC_FAILED(status)) {
        op->complete(op->context, true);
        delete op;
        return false;
    }
    return true;
}

void SendOpComplete(QUIC_STREAM_EVENT* event) {
    auto* op = static_cast<SendOp*>(event->SEND_COMPLETE.ClientContext);
    if (!op) return;
    op->complete(op->context, event->SEND_COMPLETE.Canceled != FALSE);
    delete op;
}

// A deterministic 64-KiB chunk, repeated exactly 4096 times. The receiver
// computes CRC32C incrementally over the received stream, not over a full copy.
void FillBulkChunk(std::array<uint8_t, kBulkChunkBytes>& chunk) {
    for (size_t i = 0; i < chunk.size(); ++i) chunk[i] = uint8_t((i * 131u + (i >> 8) * 17u + 29u) & 0xffu);
}

uint32_t ExpectedBulkCrc(const std::array<uint8_t, kBulkChunkBytes>& chunk) {
    uint32_t crc = 0;
    for (uint64_t i = 0; i < kBulkChunks; ++i) crc = dv::crc32c(chunk.data(), chunk.size(), crc);
    return crc;
}

// ---- Server state and callbacks ------------------------------------------------

struct ServerRuntime;
struct ServerConnection;

struct ServerRuntime {
    HQUIC listener = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<ServerConnection*> connections;
    std::atomic<bool> accepting{true};

    bool TryAdd(ServerConnection* c);
    void Remove(ServerConnection* c);
    std::vector<ServerConnection*> Snapshot();
};

struct ServerConnection {
    ServerRuntime* runtime = nullptr;
    std::atomic<HQUIC> handle{nullptr};
    std::atomic<uint32_t> references{1}; // listener-accepted connection callback reference.
    std::atomic<uint32_t> streams{0};
    std::atomic<bool> failed{false};
    std::mutex error_mutex;
    std::string error;

    void AddRef() { references.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    void Fail(std::string why) {
        bool expected = false;
        if (!failed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        {
            std::lock_guard<std::mutex> lock(error_mutex);
            error = std::move(why);
        }
        HQUIC h = handle.load(std::memory_order_acquire);
        if (h) g_api->ConnectionShutdown(h, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, kProtocolError);
    }
};

bool ServerRuntime::TryAdd(ServerConnection* c) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!accepting.load(std::memory_order_acquire) || connections.size() >= 8) return false;
    connections.push_back(c);
    cv.notify_all();
    return true;
}
void ServerRuntime::Remove(ServerConnection* c) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = std::find(connections.begin(), connections.end(), c);
    if (it != connections.end()) connections.erase(it);
    cv.notify_all();
}
std::vector<ServerConnection*> ServerRuntime::Snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    for (ServerConnection* c : connections) c->AddRef();
    return connections;
}

struct ServerStream {
    enum class Mode { AwaitHello, EventData, BulkData, InputFrames, Finished };
    ServerConnection* connection = nullptr;
    HQUIC handle = nullptr;
    std::atomic<uint32_t> references{1}; // released by STREAM_EVENT_SHUTDOWN_COMPLETE.
    std::atomic<uint32_t> pending_sends{0};
    Mode mode = Mode::AwaitHello;
    FrameDecoder decoder;
    std::array<uint8_t, 64> event_record{};
    size_t event_used = 0;
    uint64_t expected_events = 0;
    uint64_t received_events = 0;
    uint64_t expected_bulk_bytes = 0;
    uint64_t received_bulk_bytes = 0;
    uint32_t expected_bulk_crc = 0;
    uint32_t received_bulk_crc = 0;
    uint64_t bulk_started_ns = 0;
    bool bulk_result_sent = false;
    bool input_merge = false;
    uint32_t input_seconds = 0;
    uint64_t expected_batches = 0;
    uint64_t received_batches = 0;
    std::array<uint64_t, kMaxInputBatches> input_batch_ages_ns{};
    uint32_t input_batch_age_count = 0;
    uint64_t input_serialized = 0;
    uint64_t input_encoded_bytes = 0;
    uint64_t input_newest_ns = 0;
    uint64_t input_last_seq[4]{};
    uint64_t input_last_time[4]{};
    uint64_t input_done_generated = 0;
    uint64_t input_done_serialized = 0;
    uint64_t input_done_superseded = 0;
    uint64_t input_done_encoded_bytes = 0;
    uint64_t input_done_batches = 0;
    uint64_t input_done_last_ns = 0;
    bool input_done = false;
    bool input_result_sent = false;

    explicit ServerStream(ServerConnection* c) : connection(c) { connection->AddRef(); }
    void AddRef() { references.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            connection->streams.fetch_sub(1, std::memory_order_relaxed);
            connection->Release();
            delete this;
        }
    }
    void SendComplete(bool canceled) {
        pending_sends.fetch_sub(1, std::memory_order_relaxed);
        if (canceled) connection->Fail("MsQuic canceled a server stream send");
        Release();
    }
    bool Send(std::vector<uint8_t>&& bytes, QUIC_SEND_FLAGS flags = QUIC_SEND_FLAG_NONE) {
        if (!handle || bytes.size() > std::numeric_limits<uint32_t>::max()) return false;
        AddRef();
        pending_sends.fetch_add(1, std::memory_order_relaxed);
        return SubmitSend(handle, std::move(bytes), flags, this, [](void* context, bool canceled) {
            static_cast<ServerStream*>(context)->SendComplete(canceled);
        });
    }
};

bool ServerProtocolFail(ServerStream* s, const std::string& why) {
    s->connection->Fail(why);
    return false;
}

bool ReadInputRun(std::span<const uint8_t> bytes, std::vector<dv::input::Input>& records) {
    if (bytes.empty()) return false;
    dv::Reader reader(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size());
    if (!dv::input::decode(reader, records) || !reader.done()) return false;
    return true;
}

constexpr dv::Id kInputTarget{0, 1};
constexpr dv::Id kHoverSource{1, 1};
constexpr dv::Id kAxisSource{1, 2};
constexpr dv::Id kMotionSource{1, 3};
constexpr dv::Id kContactSource{1, 4};
constexpr dv::Id kKeyboardSource{1, 5};

float MotionDx(uint64_t tick) { return float((tick % 11) + 1) * 0.001f; }
float MotionDy(uint64_t tick) { return -float((tick % 7) + 1) * 0.002f; }

dv::input::Input ExpectedTraceInput(unsigned category, uint64_t tick, uint64_t time_ns) {
    dv::input::Input in{};
    in.target = kInputTarget;
    in.step = tick + 1;
    in.time_ns = time_ns;
    if (category == 0) {
        in.kind = dv::input::Kind::Pointer;
        in.phase = dv::input::Phase::Hover;
        in.source = kHoverSource;
        in.pointer = 1;
        in.at.x = double((tick * 17) % 1000) / 1000.0;
        in.at.y = double((tick * 29) % 1000) / 1000.0;
        in.screen.x = float((tick * 3) % 200) * 0.5f;
        in.screen.y = float((tick * 5) % 160) * 0.5f;
    } else if (category == 1) {
        in.kind = dv::input::Kind::Axis;
        in.phase = dv::input::Phase::Move;
        in.source = kAxisSource;
        in.code = 3;
        in.at.x = double(int(tick % 17) - 8) / 8.0;
    } else {
        in.kind = dv::input::Kind::Motion;
        in.phase = dv::input::Phase::Move;
        in.source = kMotionSource;
        in.delta.x = MotionDx(tick);
        in.delta.y = MotionDy(tick);
    }
    return in;
}

bool Near(double a, double b) { return std::abs(a - b) < 1e-6; }

bool ValidateTraceRun(ServerStream* s, unsigned category, const std::vector<dv::input::Input>& records, uint64_t batch) {
    const bool merged = s->input_merge;
    const size_t expected_count = merged ? 1 : 4;
    if (records.size() != expected_count) return false;
    const uint64_t first_tick = (batch - 1) * 4;
    for (size_t i = 0; i < records.size(); ++i) {
        const dv::input::Input& got = records[i];
        const uint64_t tick = first_tick + (merged ? 3 : i);
        const dv::input::Input expected = ExpectedTraceInput(category, tick, got.time_ns);
        if (got.seq != s->input_last_seq[category] + 1 || got.step != expected.step || got.time_ns == 0 ||
            got.time_ns <= s->input_last_time[category] || got.kind != expected.kind || got.phase != expected.phase ||
            got.source != expected.source || got.target != expected.target || got.pointer != expected.pointer || got.code != expected.code ||
            !Near(got.at.x, expected.at.x) || !Near(got.at.y, expected.at.y) || !Near(got.screen.x, expected.screen.x) ||
            !Near(got.screen.y, expected.screen.y)) return false;
        s->input_last_seq[category] = got.seq;
        s->input_last_time[category] = got.time_ns;
        s->input_newest_ns = std::max(s->input_newest_ns, got.time_ns);
        if (category == 2) {
            float dx = 0, dy = 0;
            if (merged) {
                for (uint64_t j = 0; j < 4; ++j) {
                    dx += MotionDx(first_tick + j);
                    dy += MotionDy(first_tick + j);
                }
            } else {
                dx = expected.delta.x;
                dy = expected.delta.y;
            }
            if (!Near(got.delta.x, dx) || !Near(got.delta.y, dy)) return false;
        }
    }
    return true;
}

bool ValidateGuardRun(ServerStream* s, const std::vector<dv::input::Input>& records, uint64_t batch) {
    const size_t expected_count = batch == 1 ? 5 : 0;
    if (records.size() != expected_count) return false;
    if (batch != 1) return true;
    const std::array<dv::input::Kind, 5> kinds{dv::input::Kind::Pointer, dv::input::Kind::Key, dv::input::Kind::Pointer,
                                               dv::input::Kind::Pointer, dv::input::Kind::Key};
    const std::array<dv::input::Phase, 5> phases{dv::input::Phase::Down, dv::input::Phase::Down, dv::input::Phase::Move,
                                                 dv::input::Phase::Up, dv::input::Phase::Up};
    const std::array<uint64_t, 5> steps{1, 1, 2, 3, 3};
    const std::array<double, 5> expected_at_x{0.25, 0.0, 0.5, 0.75, 0.0};
    const std::array<double, 5> expected_at_y{0.5, 0.0, 0.75, 0.875, 0.0};
    for (size_t i = 0; i < records.size(); ++i) {
        const auto& in = records[i];
        const bool key = kinds[i] == dv::input::Kind::Key;
        if (in.seq != s->input_last_seq[3] + 1 || in.kind != kinds[i] || in.phase != phases[i] || in.step != steps[i] ||
            in.time_ns == 0 || in.time_ns <= s->input_last_time[3] || in.target != kInputTarget ||
            in.source != (key ? kKeyboardSource : kContactSource) || in.pointer != (key ? 0u : 77u) ||
            in.code != (key ? 65u : 0u)) return false;
        if (!key && (in.at.x != expected_at_x[i] || in.at.y != expected_at_y[i] || in.screen.x != 0.0f || in.screen.y != 0.0f))
            return false;
        s->input_last_seq[3] = in.seq;
        s->input_last_time[3] = in.time_ns;
        s->input_newest_ns = std::max(s->input_newest_ns, in.time_ns);
    }
    return true;
}

bool ProcessInputBatch(ServerStream* s, const FrameView& frame) {
    if (frame.sequence != s->received_batches + 1 || frame.sequence > s->expected_batches || frame.payload.size() < 24)
        return ServerProtocolFail(s, "invalid input batch sequence or length");
    uint64_t batch_receive_ns = RawNowNs();
    if (!batch_receive_ns)
        return ServerProtocolFail(s, "CLOCK_MONOTONIC_RAW failed while recording input batch age");
    const uint8_t* p = frame.payload.data();
    uint32_t ticks = GetU32(p);
    uint32_t blocks = GetU32(p + 4);
    if (ticks != 4 || blocks != 4) return ServerProtocolFail(s, "input flush must contain four ticks and four encoded streams");
    std::array<uint32_t, 4> lengths{};
    size_t offset = 8;
    size_t total = 24;
    for (uint32_t& length : lengths) {
        length = GetU32(p + offset);
        offset += 4;
        if (length > frame.payload.size() - std::min(total, frame.payload.size()))
            return ServerProtocolFail(s, "input encoded run exceeds its batch frame");
        total += length;
    }
    if (total != frame.payload.size()) return ServerProtocolFail(s, "input batch has trailing or missing bytes");

    std::array<std::vector<dv::input::Input>, 4> runs;
    offset = 24;
    for (size_t i = 0; i < runs.size(); ++i) {
        std::span<const uint8_t> bytes(p + offset, lengths[i]);
        if (!ReadInputRun(bytes, runs[i])) return ServerProtocolFail(s, "dv::input::decode rejected an encoded input run");
        offset += lengths[i];
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (!ValidateTraceRun(s, i, runs[i], frame.sequence))
            return ServerProtocolFail(s, "input trace count, ordering, or merged value mismatch");
    }
    if (!ValidateGuardRun(s, runs[3], frame.sequence))
        return ServerProtocolFail(s, "non-mergeable contact/key records were changed or lost");

    uint64_t batch_newest_ns = 0;
    for (const auto& run : runs) {
        for (const dv::input::Input& input : run) batch_newest_ns = std::max(batch_newest_ns, input.time_ns);
    }
    if (!batch_newest_ns || s->input_batch_age_count >= s->expected_batches ||
        s->input_batch_age_count >= s->input_batch_ages_ns.size())
        return ServerProtocolFail(s, "input batch age sample count exceeded its bounded limit");
    if (batch_receive_ns < batch_newest_ns)
        return ServerProtocolFail(s, "input one-way timing requires a shared CLOCK_MONOTONIC_RAW host");
    s->input_batch_ages_ns[s->input_batch_age_count++] = batch_receive_ns - batch_newest_ns;

    uint64_t records = 0;
    for (const auto& run : runs) records += run.size();
    for (uint32_t length : lengths) s->input_encoded_bytes += length;
    s->input_serialized += records;
    ++s->received_batches;
    return true;
}

bool ProcessServerFrame(ServerStream* s, const FrameView& frame) {
    if (s->mode == ServerStream::Mode::AwaitHello) {
        if (frame.sequence != 0) return ServerProtocolFail(s, "first stream frame must have sequence zero");
        if (frame.type == kEventHello) {
            if (frame.payload.size() != 8 || GetU32(frame.payload.data() + 4) != kEventsHz)
                return ServerProtocolFail(s, "invalid event stream hello");
            uint32_t seconds = GetU32(frame.payload.data());
            if (seconds > kMaxBaselineSeconds) return ServerProtocolFail(s, "event duration exceeds bounded limit");
            s->expected_events = uint64_t(seconds) * kEventsHz;
            s->mode = ServerStream::Mode::EventData;
            return true;
        }
        if (frame.type == kBulkHello) {
            if (frame.payload.size() != 16 || GetU32(frame.payload.data() + 12) != kBulkChunkBytes)
                return ServerProtocolFail(s, "invalid bulk stream hello");
            s->expected_bulk_bytes = GetU64(frame.payload.data());
            s->expected_bulk_crc = GetU32(frame.payload.data() + 8);
            if (s->expected_bulk_bytes != kBulkBytes) return ServerProtocolFail(s, "bulk payload is not exactly 256 MiB");
            s->bulk_started_ns = RawNowNs();
            s->received_bulk_crc = 0;
            s->mode = ServerStream::Mode::BulkData;
            return true;
        }
        if (frame.type == kInputHello) {
            if (frame.payload.size() != 16) return ServerProtocolFail(s, "invalid input stream hello");
            uint32_t mode = GetU32(frame.payload.data());
            s->input_seconds = GetU32(frame.payload.data() + 4);
            if ((mode != 1 && mode != 2) || s->input_seconds == 0 || s->input_seconds > kMaxInputSeconds ||
                GetU32(frame.payload.data() + 8) != kInputHz || GetU32(frame.payload.data() + 12) != kFlushHz)
                return ServerProtocolFail(s, "unsupported input mode, trace duration, or rate");
            s->input_merge = mode == 2;
            s->expected_batches = uint64_t(s->input_seconds) * kFlushHz;
            s->mode = ServerStream::Mode::InputFrames;
            return true;
        }
        return ServerProtocolFail(s, "unknown application stream type");
    }

    if (s->mode == ServerStream::Mode::InputFrames) {
        if (s->input_done) return ServerProtocolFail(s, "input bytes arrived after the completion frame");
        if (frame.type == kInputBatch) return ProcessInputBatch(s, frame);
        if (frame.type != kInputDone || frame.sequence != s->expected_batches + 1 || frame.payload.size() != 48)
            return ServerProtocolFail(s, "invalid input completion frame");
        const uint8_t* p = frame.payload.data();
        s->input_done_generated = GetU64(p);
        s->input_done_serialized = GetU64(p + 8);
        s->input_done_superseded = GetU64(p + 16);
        s->input_done_encoded_bytes = GetU64(p + 24);
        s->input_done_batches = GetU64(p + 32);
        s->input_done_last_ns = GetU64(p + 40);
        s->input_done = true;
        return true;
    }
    return ServerProtocolFail(s, "unexpected framed message after stream hello");
}

bool FinishInput(ServerStream* s) {
    const uint64_t ticks = uint64_t(s->input_seconds) * kInputHz;
    const uint64_t generated = ticks * 3 + 5;
    const uint64_t serialized_expected = (s->input_merge ? s->expected_batches * 3 : ticks * 3) + 5;
    const uint64_t superseded_expected = generated - serialized_expected;
    const bool batch_age_count_valid = s->input_batch_age_count == s->expected_batches;
    if (!s->input_done || s->received_batches != s->expected_batches || s->input_done_batches != s->expected_batches ||
        s->input_done_generated != generated || s->input_done_serialized != serialized_expected ||
        s->input_done_superseded != superseded_expected || s->input_done_encoded_bytes != s->input_encoded_bytes ||
        s->input_serialized != serialized_expected || s->input_done_last_ns != s->input_newest_ns || !batch_age_count_valid)
        return ServerProtocolFail(s, "input generated/serialized/superseded/encoded-byte/batch-age count mismatch");

    auto begin = s->input_batch_ages_ns.begin();
    auto end = begin + s->input_batch_age_count;
    std::sort(begin, end);
    std::span<const uint64_t> ages(s->input_batch_ages_ns.data(), s->input_batch_age_count);
    uint64_t input_age_p50_ns = QuantileSorted(ages, 0.50);
    uint64_t input_age_p99_ns = QuantileSorted(ages, 0.99);

    uint64_t now = RawNowNs();
    if (!now || now < s->input_newest_ns) return ServerProtocolFail(s, "CLOCK_MONOTONIC_RAW is not shared or input timestamp is in the future");
    uint64_t age = now - s->input_newest_ns;
    std::array<uint8_t, kInputResultSize> result{};
    PutU32(result.data(), 1);
    PutU32(result.data() + 4, 0);
    PutU64(result.data() + 8, generated);
    PutU64(result.data() + 16, serialized_expected);
    PutU64(result.data() + 24, superseded_expected);
    PutU64(result.data() + 32, s->input_encoded_bytes);
    PutU64(result.data() + 40, s->expected_batches);
    PutU64(result.data() + 48, age);
    PutU64(result.data() + 56, s->input_newest_ns);
    PutU64(result.data() + 64, input_age_p50_ns);
    PutU64(result.data() + 72, input_age_p99_ns);
    std::vector<uint8_t> frame = MakeFrame(kInputResult, 0, result);
    if (!s->Send(std::move(frame), QUIC_SEND_FLAG_FIN)) return ServerProtocolFail(s, "failed to send input result");
    s->input_result_sent = true;
    s->mode = ServerStream::Mode::Finished;
    return true;
}

bool FinishBulk(ServerStream* s) {
    if (s->received_bulk_bytes != s->expected_bulk_bytes || s->received_bulk_crc != s->expected_bulk_crc)
        return ServerProtocolFail(s, "bulk byte count or streaming CRC32C mismatch");
    std::array<uint8_t, 16> result{};
    PutU32(result.data(), 1);
    PutU32(result.data() + 4, s->received_bulk_crc);
    PutU64(result.data() + 8, s->received_bulk_bytes);
    std::vector<uint8_t> frame = MakeFrame(kBulkResult, 0, result);
    if (!s->Send(std::move(frame), QUIC_SEND_FLAG_FIN)) return ServerProtocolFail(s, "failed to send bulk result");
    s->bulk_result_sent = true;
    s->mode = ServerStream::Mode::Finished;
    return true;
}

bool ProcessServerEventRecord(ServerStream* s, uint8_t* record) {
    uint64_t sequence = GetU64(record);
    uint64_t send_ns = GetU64(record + 8);
    if (sequence != s->received_events + 1 || sequence > kMaxEvents || send_ns == 0 || GetU64(record + 16) != 0)
        return ServerProtocolFail(s, "invalid event sequence or timestamp");
    for (size_t i = 24; i < 64; ++i) {
        if (record[i] != uint8_t((sequence * 33u + i * 17u) & 0xffu))
            return ServerProtocolFail(s, "event payload integrity mismatch");
    }
    uint64_t receive_ns = RawNowNs();
    if (!receive_ns || receive_ns < send_ns)
        return ServerProtocolFail(s, "one-way timing requires client and server on the same CLOCK_MONOTONIC_RAW host");
    PutU64(record + 16, receive_ns);
    ++s->received_events;
    std::vector<uint8_t> echo(record, record + 64);
    if (!s->Send(std::move(echo))) return ServerProtocolFail(s, "failed to echo event");
    return true;
}

bool ConsumeServerBytes(ServerStream* s, const uint8_t* data, size_t length) {
    size_t offset = 0;
    while (offset < length) {
        if (s->mode == ServerStream::Mode::BulkData) {
            size_t n = length - offset;
            if (n > s->expected_bulk_bytes - std::min(s->received_bulk_bytes, s->expected_bulk_bytes))
                return ServerProtocolFail(s, "bulk stream exceeded its declared 256-MiB payload");
            s->received_bulk_crc = dv::crc32c(data + offset, n, s->received_bulk_crc);
            s->received_bulk_bytes += n;
            return true;
        }
        if (s->mode == ServerStream::Mode::EventData) {
            size_t n = std::min(length - offset, s->event_record.size() - s->event_used);
            std::memcpy(s->event_record.data() + s->event_used, data + offset, n);
            s->event_used += n;
            offset += n;
            if (s->event_used == s->event_record.size()) {
                if (!ProcessServerEventRecord(s, s->event_record.data())) return false;
                s->event_used = 0;
            }
            continue;
        }
        if (s->mode == ServerStream::Mode::Finished) return ServerProtocolFail(s, "client sent bytes after final input/bulk frame");
        FrameView frame;
        bool complete = false;
        size_t used = s->decoder.Consume(data + offset, length - offset, frame, complete);
        offset += used;
        if (s->decoder.bad()) return ServerProtocolFail(s, "malformed application frame");
        if (complete) {
            bool ok = ProcessServerFrame(s, frame);
            s->decoder.Reset();
            if (!ok) return false;
        } else if (used == 0) {
            return true;
        }
    }
    return true;
}

void ServerSendComplete(void* context, bool canceled) { static_cast<ServerStream*>(context)->SendComplete(canceled); }

QUIC_STATUS QUIC_API ServerStreamCallback(HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
    auto* s = static_cast<ServerStream*>(context);
    switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
        bool ok = true;
        for (uint32_t i = 0; i < event->RECEIVE.BufferCount && ok; ++i) {
            const QUIC_BUFFER& b = event->RECEIVE.Buffers[i];
            ok = ConsumeServerBytes(s, b.Buffer, b.Length);
        }
        if (event->RECEIVE.TotalBufferLength != 0) {
            QUIC_STATUS receive_status = g_api->StreamReceiveComplete(stream, event->RECEIVE.TotalBufferLength);
            if (QUIC_FAILED(receive_status)) {
                s->connection->Fail("server StreamReceiveComplete failed with status " + std::to_string(receive_status));
                return QUIC_STATUS_SUCCESS;
            }
        }
        if (!ok) return QUIC_STATUS_SUCCESS;
        break;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        if (s->mode == ServerStream::Mode::BulkData) {
            if (!FinishBulk(s)) return QUIC_STATUS_SUCCESS;
        } else if (s->mode == ServerStream::Mode::InputFrames) {
            if (!s->decoder.idle()) {
                ServerProtocolFail(s, "client closed input stream with a partial trailing frame");
                return QUIC_STATUS_SUCCESS;
            }
            if (!FinishInput(s)) return QUIC_STATUS_SUCCESS;
        } else if (s->mode == ServerStream::Mode::EventData) {
            if (s->event_used != 0 || (s->expected_events && s->received_events != s->expected_events)) {
                ServerProtocolFail(s, "event count or final record mismatch");
                return QUIC_STATUS_SUCCESS;
            }
            s->mode = ServerStream::Mode::Finished;
            QUIC_STATUS status = g_api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
            if (QUIC_FAILED(status)) s->connection->Fail("server failed to gracefully close event stream");
        } else {
            ServerProtocolFail(s, "peer closed an incomplete application stream");
            return QUIC_STATUS_SUCCESS;
        }
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        s->connection->Fail("peer aborted an application stream");
        break;
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        SendOpComplete(event);
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        s->handle = nullptr;
        if (!event->SHUTDOWN_COMPLETE.AppCloseInProgress) g_api->StreamClose(stream);
        s->Release();
        break;
    case QUIC_STREAM_EVENT_START_COMPLETE:
        if (QUIC_FAILED(event->START_COMPLETE.Status)) s->connection->Fail("server stream start failed");
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ServerConnectionCallback(HQUIC connection, void* context, QUIC_CONNECTION_EVENT* event) {
    auto* c = static_cast<ServerConnection*>(context);
    switch (event->Type) {
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        bool unsupported = (event->PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) != 0 || c->streams.load() >= 2;
        auto* stream = new (std::nothrow) ServerStream(c);
        if (!stream) {
            c->Fail("out of memory allocating server stream state");
            return QUIC_STATUS_OUT_OF_MEMORY;
        }
        stream->handle = event->PEER_STREAM_STARTED.Stream;
        c->streams.fetch_add(1);
        g_api->SetCallbackHandler(event->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(ServerStreamCallback), stream);
        if (unsupported) c->Fail("only the expected bidirectional application streams are allowed");
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        if (event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status != QUIC_STATUS_CONNECTION_IDLE) {
            c->Fail("transport shut down server connection with status " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status));
        }
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        if (!event->SHUTDOWN_COMPLETE.AppCloseInProgress) g_api->ConnectionClose(connection);
        c->handle.store(nullptr, std::memory_order_release);
        c->runtime->Remove(c);
        c->Release();
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

// ServerRuntime keeps the configuration separately from the listener callback's
// user context without relying on any private MsQuic implementation details.
struct ServerRuntimeEx : ServerRuntime {
    HQUIC configuration = nullptr;
};

QUIC_STATUS QUIC_API ServerListenerCallbackConfigured(HQUIC, void* context, QUIC_LISTENER_EVENT* event) {
    auto* runtime = static_cast<ServerRuntimeEx*>(context);
    if (event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) return QUIC_STATUS_SUCCESS;
    if (!runtime->accepting.load(std::memory_order_acquire)) return QUIC_STATUS_CONNECTION_REFUSED;
    auto* c = new (std::nothrow) ServerConnection;
    if (!c) return QUIC_STATUS_OUT_OF_MEMORY;
    c->runtime = runtime;
    c->handle.store(event->NEW_CONNECTION.Connection, std::memory_order_release);
    if (!runtime->TryAdd(c)) {
        delete c;
        return QUIC_STATUS_CONNECTION_REFUSED;
    }
    HQUIC connection = c->handle.load(std::memory_order_acquire);
    g_api->SetCallbackHandler(connection, reinterpret_cast<void*>(ServerConnectionCallback), c);
    QUIC_STATUS status = g_api->ConnectionSetConfiguration(connection, runtime->configuration);
    if (QUIC_FAILED(status)) {
        c->Fail("ConnectionSetConfiguration failed with status " + std::to_string(status));
        return status;
    }
    return QUIC_STATUS_SUCCESS;
}

// ---- Client state and callbacks ------------------------------------------------

struct Client;
struct ClientStream {
    enum class Role { Event, Bulk, Input };
    Client* client = nullptr;
    Role role = Role::Event;
    HQUIC handle = nullptr;
    uint32_t pending_sends = 0; // protected by Client::mutex
    uint32_t api_calls = 0; // Protected by Client::mutex; defer StreamClose until zero.
    bool close_requested = false;
    bool close_api_on_request = false;
    bool close_started = false;
    bool handle_close_complete = false;
    bool peer_fin = false;
    bool closed = false;
    FrameDecoder decoder;
    std::array<uint8_t, 64> event_record{};
    size_t event_used = 0;
    std::vector<uint64_t> event_send_times;
    std::vector<uint64_t> event_latencies;
    uint64_t event_acked = 0;
    bool result_received = false;
    bool result_ok = false;
    Clock::time_point result_received_at{};
    uint64_t bulk_bytes = 0;
    uint32_t bulk_crc = 0;
    uint64_t input_generated = 0;
    uint64_t input_serialized = 0;
    uint64_t input_superseded = 0;
    uint64_t input_encoded_bytes = 0;
    uint64_t input_batches = 0;
    uint64_t input_age_ns = 0;
    uint64_t input_newest_ns = 0;
    uint64_t input_age_p50_ns = 0;
    uint64_t input_age_p99_ns = 0;
};

struct Client {
    HQUIC connection = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    uint32_t connection_api_calls = 0; // Protected by mutex; defer ConnectionClose until zero.
    bool connection_close_requested = false;
    bool connection_close_api = false;
    bool connection_close_started = false;
    bool connection_closed = false;
    bool connected = false;
    bool shutdown_started = false;
    bool shutdown_complete = false;
    bool failed = false;
    std::string error;
    ClientStream event;
    ClientStream bulk;
    ClientStream input;

    HQUIC TakeConnectionCloseLocked() {
        if (!connection_close_requested || connection_api_calls != 0 || connection_close_started) return nullptr;
        connection_close_started = true;
        HQUIC handle = connection;
        connection = nullptr;
        if (!connection_close_api || !handle) {
            connection_closed = true;
            cv.notify_all();
            return nullptr;
        }
        return handle;
    }

    void CompleteConnectionClose(HQUIC handle) {
        if (!handle) return;
        g_api->ConnectionClose(handle);
        std::lock_guard<std::mutex> lock(mutex);
        connection_closed = true;
        cv.notify_all();
    }

    bool BeginConnectionApiCall(HQUIC& handle) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!connection || connection_close_requested) return false;
        ++connection_api_calls;
        handle = connection;
        return true;
    }

    void EndConnectionApiCall() {
        HQUIC close_handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (connection_api_calls) --connection_api_calls;
            close_handle = TakeConnectionCloseLocked();
            cv.notify_all();
        }
        CompleteConnectionClose(close_handle);
    }

    void Shutdown(uint64_t error_code) {
        HQUIC handle = nullptr;
        if (!BeginConnectionApiCall(handle)) return;
        g_api->ConnectionShutdown(handle, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, error_code);
        EndConnectionApiCall();
    }

    void CloseFailedConnectionStart() {
        HQUIC close_handle = nullptr;
        bool await_shutdown = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!connection_close_requested && (failed || shutdown_started)) {
                await_shutdown = true;
            } else {
                if (!connection_close_requested) {
                    connection_close_requested = true;
                    connection_close_api = true;
                    shutdown_complete = true;
                }
                close_handle = TakeConnectionCloseLocked();
                cv.notify_all();
            }
        }
        if (!await_shutdown) CompleteConnectionClose(close_handle);
    }

    bool NeedsShutdownWait() {
        std::lock_guard<std::mutex> lock(mutex);
        return connection != nullptr || (connection_close_requested && !connection_closed);
    }

    void Fail(std::string why) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (failed) return;
            failed = true;
            error = std::move(why);
            cv.notify_all();
        }
        Shutdown(kProtocolError);
    }
};

HQUIC TakeClientStreamCloseLocked(ClientStream& stream) {
    Client& client = *stream.client;
    if (!stream.close_requested || stream.api_calls != 0 || stream.close_started) return nullptr;
    stream.close_started = true;
    HQUIC handle = stream.handle;
    stream.handle = nullptr;
    if (!stream.close_api_on_request || !handle) {
        stream.handle_close_complete = true;
        client.cv.notify_all();
        return nullptr;
    }
    return handle;
}

void CompleteClientStreamClose(ClientStream& stream, HQUIC handle) {
    if (!handle) return;
    Client& client = *stream.client;
    g_api->StreamClose(handle);
    std::lock_guard<std::mutex> lock(client.mutex);
    stream.handle_close_complete = true;
    client.cv.notify_all();
}

bool BeginClientStreamApiCall(ClientStream& stream, HQUIC& handle) {
    Client& client = *stream.client;
    std::lock_guard<std::mutex> lock(client.mutex);
    if (client.connection_close_requested || stream.close_requested || stream.closed || !stream.handle) return false;
    ++stream.api_calls;
    handle = stream.handle;
    return true;
}

void EndClientStreamApiCall(ClientStream& stream) {
    Client& client = *stream.client;
    HQUIC close_handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(client.mutex);
        if (stream.api_calls) --stream.api_calls;
        close_handle = TakeClientStreamCloseLocked(stream);
        client.cv.notify_all();
    }
    CompleteClientStreamClose(stream, close_handle);
}

void CloseClientStreamAfterStartFailure(ClientStream& stream) {
    Client& client = *stream.client;
    HQUIC close_handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(client.mutex);
        if (!stream.close_requested) {
            stream.close_requested = true;
            stream.close_api_on_request = true;
            stream.closed = true;
        }
        close_handle = TakeClientStreamCloseLocked(stream);
        client.cv.notify_all();
    }
    CompleteClientStreamClose(stream, close_handle);
}

void ClientSendComplete(void* context, bool canceled) {
    auto* s = static_cast<ClientStream*>(context);
    Client* c = s->client;
    bool fail = false;
    {
        std::lock_guard<std::mutex> lock(c->mutex);
        if (s->pending_sends) --s->pending_sends;
        if (canceled && !c->failed) {
            c->failed = true;
            c->error = "MsQuic canceled a client stream send";
            fail = true;
        }
        c->cv.notify_all();
    }
    if (fail) c->Shutdown(kProtocolError);
}

bool ClientSend(ClientStream* s, std::vector<uint8_t>&& bytes, QUIC_SEND_FLAGS flags = QUIC_SEND_FLAG_NONE) {
    Client& client = *s->client;
    HQUIC handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(client.mutex);
        if (client.failed || client.connection_close_requested || s->closed || s->close_requested || !s->handle) return false;
        ++s->pending_sends;
        ++s->api_calls;
        handle = s->handle;
    }
    bool sent = SubmitSend(handle, std::move(bytes), flags, s, ClientSendComplete);
    EndClientStreamApiCall(*s);
    return sent;
}

void ClientProtocolFail(ClientStream* s, const std::string& why) { s->client->Fail(why); }

bool ProcessClientResult(ClientStream* s, const FrameView& frame) {
    Client* c = s->client;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (s->result_received || frame.sequence != 0) {
        c->failed = true;
        c->error = "duplicate or invalid server result frame";
        c->cv.notify_all();
        return false;
    }
    if (s->role == ClientStream::Role::Bulk) {
        if (frame.type != kBulkResult || frame.payload.size() != 16 || GetU32(frame.payload.data()) != 1 ||
            GetU64(frame.payload.data() + 8) != kBulkBytes) {
            c->failed = true;
            c->error = "server bulk byte count/result mismatch";
            c->cv.notify_all();
            return false;
        }
        s->bulk_crc = GetU32(frame.payload.data() + 4);
        s->bulk_bytes = GetU64(frame.payload.data() + 8);
        s->result_ok = true;
    } else if (s->role == ClientStream::Role::Input) {
        if (frame.type != kInputResult || frame.payload.size() != kInputResultSize || GetU32(frame.payload.data()) != 1 ||
            GetU32(frame.payload.data() + 4) != 0) {
            c->failed = true;
            c->error = "server input validation failed";
            c->cv.notify_all();
            return false;
        }
        s->input_generated = GetU64(frame.payload.data() + 8);
        s->input_serialized = GetU64(frame.payload.data() + 16);
        s->input_superseded = GetU64(frame.payload.data() + 24);
        s->input_encoded_bytes = GetU64(frame.payload.data() + 32);
        s->input_batches = GetU64(frame.payload.data() + 40);
        s->input_age_ns = GetU64(frame.payload.data() + 48);
        s->input_newest_ns = GetU64(frame.payload.data() + 56);
        s->input_age_p50_ns = GetU64(frame.payload.data() + 64);
        s->input_age_p99_ns = GetU64(frame.payload.data() + 72);
        s->result_ok = true;
    } else {
        c->failed = true;
        c->error = "unexpected framed result on event stream";
        c->cv.notify_all();
        return false;
    }
    s->result_received_at = Clock::now();
    s->result_received = true;
    c->cv.notify_all();
    return true;
}

bool ConsumeClientBytes(ClientStream* s, const uint8_t* data, size_t length) {
    size_t offset = 0;
    if (s->role == ClientStream::Role::Event) {
        while (offset < length) {
            size_t amount = std::min(length - offset, s->event_record.size() - s->event_used);
            std::memcpy(s->event_record.data() + s->event_used, data + offset, amount);
            s->event_used += amount;
            offset += amount;
            if (s->event_used == s->event_record.size()) {
                const uint8_t* record = s->event_record.data();
                uint64_t sequence = GetU64(record);
                uint64_t sent_ns = GetU64(record + 8);
                uint64_t server_ns = GetU64(record + 16);
                Client* c = s->client;
                bool bad = false;
                {
                    std::lock_guard<std::mutex> lock(c->mutex);
                    if (sequence != s->event_acked + 1 || sequence > s->event_send_times.size() ||
                        sent_ns != s->event_send_times[size_t(sequence - 1)] || server_ns < sent_ns || server_ns == 0) {
                        c->failed = true;
                        c->error = "invalid event echo/acknowledgment or non-comparable CLOCK_MONOTONIC_RAW timestamp";
                        c->cv.notify_all();
                        bad = true;
                    } else {
                        for (size_t i = 24; i < 64; ++i) {
                            if (record[i] != uint8_t((sequence * 33u + i * 17u) & 0xffu)) bad = true;
                        }
                        if (bad) {
                            c->failed = true;
                            c->error = "event echo payload integrity mismatch";
                            c->cv.notify_all();
                        } else {
                            s->event_latencies.push_back(server_ns - sent_ns);
                            ++s->event_acked;
                            c->cv.notify_all();
                        }
                    }
                }
                s->event_used = 0;
                if (bad) return false;
            }
        }
        return true;
    }

    while (offset < length) {
        FrameView frame;
        bool complete = false;
        size_t used = s->decoder.Consume(data + offset, length - offset, frame, complete);
        offset += used;
        if (s->decoder.bad()) {
            ClientProtocolFail(s, "malformed server result frame");
            return false;
        }
        if (complete) {
            bool ok = ProcessClientResult(s, frame);
            s->decoder.Reset();
            if (!ok) return false;
        } else if (used == 0) {
            return true;
        }
    }
    return true;
}

QUIC_STATUS QUIC_API ClientStreamCallback(HQUIC stream, void* context, QUIC_STREAM_EVENT* event) {
    auto* s = static_cast<ClientStream*>(context);
    Client* c = s->client;
    switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
        bool ok = true;
        for (uint32_t i = 0; i < event->RECEIVE.BufferCount && ok; ++i) {
            const QUIC_BUFFER& b = event->RECEIVE.Buffers[i];
            ok = ConsumeClientBytes(s, b.Buffer, b.Length);
        }
        if (event->RECEIVE.TotalBufferLength != 0) {
            HQUIC receive_handle = nullptr;
            if (BeginClientStreamApiCall(*s, receive_handle)) {
                QUIC_STATUS receive_status = g_api->StreamReceiveComplete(receive_handle, event->RECEIVE.TotalBufferLength);
                EndClientStreamApiCall(*s);
                if (QUIC_FAILED(receive_status)) {
                    ClientProtocolFail(s, "client StreamReceiveComplete failed with status " + std::to_string(receive_status));
                    return QUIC_STATUS_SUCCESS;
                }
            }
        }
        if (!ok) return QUIC_STATUS_SUCCESS;
        break;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN: {
        bool bad = false;
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (s->role == ClientStream::Role::Event) {
                if (s->event_used || s->event_acked != s->event_send_times.size()) bad = true;
            } else if (!s->result_received || !s->result_ok || !s->decoder.idle()) {
                bad = true;
            }
            if (bad && !c->failed) {
                c->failed = true;
                c->error = "peer closed a stream before all bytes/events were verified";
            }
            s->peer_fin = true;
            c->cv.notify_all();
        }
        if (bad) c->Shutdown(kProtocolError);
        break;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        ClientProtocolFail(s, "server aborted an application stream");
        break;
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        SendOpComplete(event);
        break;
    case QUIC_STREAM_EVENT_START_COMPLETE:
        if (QUIC_FAILED(event->START_COMPLETE.Status)) ClientProtocolFail(s, "client stream start failed");
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
        HQUIC close_handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (!s->handle && !s->close_started) s->handle = stream;
            s->closed = true;
            s->close_requested = true;
            s->close_api_on_request = !event->SHUTDOWN_COMPLETE.AppCloseInProgress;
            close_handle = TakeClientStreamCloseLocked(*s);
            c->cv.notify_all();
        }
        CompleteClientStreamClose(*s, close_handle);
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ClientConnectionCallback(HQUIC, void* context, QUIC_CONNECTION_EVENT* event) {
    auto* c = static_cast<Client*>(context);
    switch (event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        bool matches = event->CONNECTED.NegotiatedAlpnLength == sizeof(kAlpnBytes) - 1 &&
                       std::memcmp(event->CONNECTED.NegotiatedAlpn, kAlpnBytes, sizeof(kAlpnBytes) - 1) == 0;
        if (!matches) c->Fail("negotiated ALPN is not the harness-specific protocol");
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            c->connected = matches;
            c->cv.notify_all();
        }
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        if (event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status != QUIC_STATUS_CONNECTION_IDLE) {
            c->Fail("transport shut down client connection with status " + std::to_string(event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status));
        }
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
        std::lock_guard<std::mutex> lock(c->mutex);
        if (!c->shutdown_started && !c->failed) {
            c->failed = true;
            c->error = "server shut down the connection before trial completion";
        }
        c->cv.notify_all();
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        HQUIC close_handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(c->mutex);
            if (!c->connection_close_requested) {
                c->connection_close_requested = true;
                c->connection_close_api = !event->SHUTDOWN_COMPLETE.AppCloseInProgress;
            }
            c->shutdown_complete = true;
            close_handle = c->TakeConnectionCloseLocked();
            c->cv.notify_all();
        }
        c->CompleteConnectionClose(close_handle);
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

bool WaitClient(Client& c, const std::function<bool()>& predicate, std::chrono::seconds timeout, std::string& error) {
    std::unique_lock<std::mutex> lock(c.mutex);
    bool done = c.cv.wait_for(lock, timeout, [&] { return c.failed || predicate(); });
    if (c.failed) {
        error = c.error;
        return false;
    }
    if (!done) {
        error = "timed out waiting for MsQuic application progress";
        return false;
    }
    return true;
}

bool WaitPendingBelow(ClientStream& s, uint32_t limit, std::chrono::seconds timeout, std::string& error) {
    Client& c = *s.client;
    std::unique_lock<std::mutex> lock(c.mutex);
    bool done = c.cv.wait_for(lock, timeout, [&] { return c.failed || s.pending_sends < limit; });
    if (c.failed) {
        error = c.error;
        return false;
    }
    if (!done) {
        error = "timed out waiting for bounded MsQuic send queue";
        return false;
    }
    return true;
}

bool StartClientStream(Client& c, ClientStream& s, ClientStream::Role role, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        s.client = &c;
        s.role = role;
    }
    HQUIC connection_handle = nullptr;
    if (!c.BeginConnectionApiCall(connection_handle)) {
        error = "connection is shutting down before StreamOpen";
        return false;
    }
    HQUIC stream_handle = nullptr;
    QUIC_STATUS status = g_api->StreamOpen(connection_handle, QUIC_STREAM_OPEN_FLAG_NONE,
                                           ClientStreamCallback, &s, &stream_handle);
    if (QUIC_SUCCEEDED(status)) {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!s.close_requested && !s.close_started) s.handle = stream_handle;
    }
    c.EndConnectionApiCall();
    if (QUIC_FAILED(status)) {
        error = "StreamOpen failed with status " + std::to_string(status);
        return false;
    }

    if (!BeginClientStreamApiCall(s, stream_handle)) {
        error = "stream is shutting down before StreamStart";
        CloseClientStreamAfterStartFailure(s);
        return false;
    }
    status = g_api->StreamStart(stream_handle, QUIC_STREAM_START_FLAG_IMMEDIATE);
    EndClientStreamApiCall(s);
    if (QUIC_FAILED(status)) {
        error = "StreamStart failed with status " + std::to_string(status);
        CloseClientStreamAfterStartFailure(s);
        return false;
    }
    return true;
}

bool SendClientFrame(ClientStream& s, uint16_t type, uint64_t sequence, std::span<const uint8_t> payload,
                     QUIC_SEND_FLAGS flags, std::string& error) {
    auto frame = MakeFrame(type, sequence, payload);
    if (!ClientSend(&s, std::move(frame), flags)) {
        std::lock_guard<std::mutex> lock(s.client->mutex);
        error = s.client->error.empty() ? "StreamSend failed" : s.client->error;
        return false;
    }
    return true;
}

bool SendClientEvent(ClientStream& s, uint64_t sequence, std::string& error) {
    Client& c = *s.client;
    uint64_t sent_ns = RawNowNs();
    if (!sent_ns) {
        error = "clock_gettime(CLOCK_MONOTONIC_RAW) failed";
        return false;
    }
    std::array<uint8_t, 64> record{};
    PutU64(record.data(), sequence);
    PutU64(record.data() + 8, sent_ns);
    for (size_t i = 24; i < record.size(); ++i) record[i] = uint8_t((sequence * 33u + i * 17u) & 0xffu);
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (sequence != s.event_send_times.size() + 1) {
            error = "internal event sequence mismatch";
            return false;
        }
        s.event_send_times.push_back(sent_ns);
    }
    std::vector<uint8_t> bytes(record.begin(), record.end());
    if (!ClientSend(&s, std::move(bytes))) {
        std::lock_guard<std::mutex> lock(c.mutex);
        error = c.error.empty() ? "failed to queue event" : c.error;
        return false;
    }
    return true;
}

bool WaitForEventSchedule(ClientStream& s, Clock::time_point at, std::string& error) {
    Client& c = *s.client;
    std::unique_lock<std::mutex> lock(c.mutex);
    c.cv.wait_until(lock, at, [&] { return c.failed; });
    if (c.failed) {
        error = c.error;
        return false;
    }
    return true;
}

void SetConnectionShuttingDown(Client& c) {
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        c.shutdown_started = true;
    }
    c.Shutdown(0);
}

bool WaitForClientShutdown(Client& c, std::string& error) {
    std::unique_lock<std::mutex> lock(c.mutex);
    auto stream_drained = [](const ClientStream& stream) {
        return stream.api_calls == 0 && stream.pending_sends == 0 &&
               ((stream.handle == nullptr && !stream.close_requested) ||
                (stream.close_requested && stream.handle_close_complete));
    };
    c.cv.wait(lock, [&] {
        return c.shutdown_complete && c.connection_closed && stream_drained(c.event) &&
               stream_drained(c.bulk) && stream_drained(c.input);
    });
    if (c.failed) {
        error = c.error;
        return false;
    }
    return true;
}

std::string ClientError(Client& c) {
    std::lock_guard<std::mutex> lock(c.mutex);
    return c.error;
}

bool ClientReady(Client& c, std::string& error) {
    std::unique_lock<std::mutex> lock(c.mutex);
    bool done = c.cv.wait_for(lock, 30s, [&] { return c.connected || c.failed; });
    if (c.failed) error = c.error;
    else if (!done) error = "connection handshake timed out";
    return done && c.connected && !c.failed;
}

struct ClientOptions {
    std::string mode;
    std::string host = "127.0.0.1";
    uint16_t port = 0;
    uint32_t seconds = 10;
    uint64_t baseline_p50_ns = 0;
    uint64_t baseline_p99_ns = 0;
    bool has_baseline_p50 = false;
    bool has_baseline_p99 = false;
};

bool ParseUnsigned(std::string_view s, uint64_t& value) {
    if (s.empty()) return false;
    uint64_t n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        unsigned digit = unsigned(c - '0');
        if (n > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        n = n * 10 + digit;
    }
    value = n;
    return true;
}

bool ParseClientOptions(int argc, char** argv, ClientOptions& options, std::string& error) {
    options.mode = argv[1];
    if (options.mode != "event-baseline" && options.mode != "bulk-events" && options.mode != "input-distinct" && options.mode != "input-merge") {
        error = "unknown client mode";
        return false;
    }
    bool have_port = false;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (i + 1 >= argc) {
            error = "missing value after " + std::string(arg);
            return false;
        }
        std::string_view value(argv[++i]);
        uint64_t parsed = 0;
        if (arg == "--host") {
            options.host = value;
        } else if (arg == "--port") {
            if (!ParseUnsigned(value, parsed) || parsed == 0 || parsed > 65535) {
                error = "--port must be in 1..65535";
                return false;
            }
            options.port = uint16_t(parsed);
            have_port = true;
        } else if (arg == "--duration-seconds" || arg == "--trace-seconds") {
            if (!ParseUnsigned(value, parsed) || parsed == 0 || parsed > 300) {
                error = std::string(arg) + " must be in 1..300";
                return false;
            }
            options.seconds = uint32_t(parsed);
        } else if (arg == "--baseline-p50-ns" || arg == "--baseline-p99-ns") {
            if (!ParseUnsigned(value, parsed) || parsed > uint64_t(std::numeric_limits<int64_t>::max())) {
                error = std::string(arg) + " must be a nonnegative int64 nanosecond value";
                return false;
            }
            if (arg == "--baseline-p50-ns") {
                options.baseline_p50_ns = parsed;
                options.has_baseline_p50 = true;
            } else {
                options.baseline_p99_ns = parsed;
                options.has_baseline_p99 = true;
            }
        } else {
            error = "unknown argument " + std::string(arg);
            return false;
        }
    }
    if (!have_port) {
        error = "--port is required";
        return false;
    }
    if (options.host != "127.0.0.1" && options.host != "localhost" && options.host != "::1") {
        error = "CLOCK_MONOTONIC_RAW one-way timing and input age require a same-host loopback client";
        return false;
    }
    if (options.mode == "event-baseline" && options.seconds > kMaxBaselineSeconds) {
        error = "event baseline duration is limited to 60 seconds";
        return false;
    }
    if ((options.mode == "input-distinct" || options.mode == "input-merge") && options.seconds > kMaxInputSeconds) {
        error = "input trace duration is limited to 60 seconds";
        return false;
    }
    if (options.mode == "bulk-events" && (!options.has_baseline_p50 || !options.has_baseline_p99)) {
        error = "bulk-events requires baseline p50/p99 nanoseconds from a preceding event-baseline trial";
        return false;
    }
    return true;
}

bool ConnectClient(Client& c, const ClientOptions& options, QuicRuntime& runtime, std::string& error) {
    HQUIC connection_handle = nullptr;
    QUIC_STATUS status = g_api->ConnectionOpen(runtime.registration, ClientConnectionCallback, &c, &connection_handle);
    if (QUIC_FAILED(status)) {
        error = "ConnectionOpen failed with status " + std::to_string(status);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        c.connection = connection_handle;
    }
    if (!c.BeginConnectionApiCall(connection_handle)) {
        error = "connection is shutting down before ConnectionStart";
        return false;
    }
    status = g_api->ConnectionStart(connection_handle, runtime.configuration, QUIC_ADDRESS_FAMILY_UNSPEC,
                                    options.host.c_str(), options.port);
    c.EndConnectionApiCall();
    if (QUIC_FAILED(status)) {
        error = "ConnectionStart failed with status " + std::to_string(status);
        c.CloseFailedConnectionStart();
        return false;
    }
    return ClientReady(c, error);
}

bool FinishClientStreams(Client& c, std::span<ClientStream*> streams, std::string& error) {
    return WaitClient(c, [&] {
        for (ClientStream* s : streams) {
            if (!s->closed || !s->handle_close_complete || s->pending_sends != 0) return false;
        }
        return true;
    }, 180s, error);
}

bool RunEventBaseline(Client& c, const ClientOptions& options, uint64_t& p50, uint64_t& p99, uint64_t& elapsed_ns,
                      uint64_t& event_count, std::string& error) {
    if (!StartClientStream(c, c.event, ClientStream::Role::Event, error)) return false;
    std::array<uint8_t, 8> hello{};
    PutU32(hello.data(), options.seconds);
    PutU32(hello.data() + 4, kEventsHz);
    if (!SendClientFrame(c.event, kEventHello, 0, hello, QUIC_SEND_FLAG_NONE, error)) return false;

    const uint64_t target_count = uint64_t(options.seconds) * kEventsHz;
    c.event.event_send_times.reserve(size_t(target_count));
    c.event.event_latencies.reserve(size_t(target_count));
    auto next_event_at = Clock::now();
    const auto event_period = std::chrono::nanoseconds(1000000000ull / kEventsHz);
    for (uint64_t i = 0; i < target_count; ++i) {
        if (!WaitForEventSchedule(c.event, next_event_at, error)) return false;
        if (!WaitPendingBelow(c.event, kMaxEventInFlight, 180s, error)) return false;
        if (!SendClientEvent(c.event, i + 1, error)) return false;
        next_event_at += event_period;
        auto after_send = Clock::now();
        if (next_event_at <= after_send) next_event_at = after_send + event_period;
    }
    elapsed_ns = RawNowNs() - c.event.event_send_times.front();
    HQUIC event_handle = nullptr;
    if (!BeginClientStreamApiCall(c.event, event_handle)) {
        error = "event stream is shutting down before graceful close";
        return false;
    }
    QUIC_STATUS shutdown_status = g_api->StreamShutdown(event_handle, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
    EndClientStreamApiCall(c.event);
    if (QUIC_FAILED(shutdown_status)) {
        error = "failed to gracefully close event stream";
        return false;
    }
    if (!WaitClient(c, [&] { return c.event.peer_fin && c.event.closed && c.event.pending_sends == 0; }, 180s, error)) return false;
    ClientStream* event_streams[] = {&c.event};
    if (!FinishClientStreams(c, std::span<ClientStream*>(event_streams, 1), error)) return false;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.event.event_acked != target_count || c.event.event_latencies.size() != target_count) {
            error = "event baseline echo count did not match sent count";
            return false;
        }
        event_count = target_count;
        p50 = Quantile(c.event.event_latencies, 0.50);
        p99 = Quantile(c.event.event_latencies, 0.99);
    }
    return true;
}

bool RunBulkEvents(Client& c, const ClientOptions& options, uint64_t& p50, uint64_t& p99,
                   int64_t& p50_delta, int64_t& p99_delta,
                   uint64_t& event_count, uint64_t& duration_ns, uint32_t& checksum, std::string& error) {
    if (!StartClientStream(c, c.event, ClientStream::Role::Event, error) ||
        !StartClientStream(c, c.bulk, ClientStream::Role::Bulk, error)) return false;

    std::array<uint8_t, 8> event_hello{};
    PutU32(event_hello.data(), 0); // Variable duration: events continue for the entire bulk transfer.
    PutU32(event_hello.data() + 4, kEventsHz);
    if (!SendClientFrame(c.event, kEventHello, 0, event_hello, QUIC_SEND_FLAG_NONE, error)) return false;

    std::array<uint8_t, kBulkChunkBytes> chunk{};
    FillBulkChunk(chunk);
    const uint32_t expected_crc = ExpectedBulkCrc(chunk);
    std::array<uint8_t, 16> bulk_hello{};
    PutU64(bulk_hello.data(), kBulkBytes);
    PutU32(bulk_hello.data() + 8, expected_crc);
    PutU32(bulk_hello.data() + 12, uint32_t(kBulkChunkBytes));
    if (!SendClientFrame(c.bulk, kBulkHello, 0, bulk_hello, QUIC_SEND_FLAG_NONE, error)) return false;

    c.event.event_send_times.reserve(size_t(kMaxEvents));
    c.event.event_latencies.reserve(size_t(kMaxEvents));
    const auto event_start = Clock::now();
    const auto event_sampling_deadline = event_start + std::chrono::seconds(kMaxBulkSeconds);
    auto next_event_at = event_start;
    const auto event_period = std::chrono::nanoseconds(1000000000ull / kEventsHz);
    uint64_t next_event = 0;
    uint64_t chunks_queued = 0;
    uint64_t bulk_start_ns = 0;

    auto result_completed_before_bound = [&] {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.failed) {
            error = c.error;
            return false;
        }
        if (!c.bulk.result_received || c.bulk.result_received_at > event_sampling_deadline) {
            error = c.bulk.result_received ? "bulk transfer completed after the 300-second event sampling bound"
                                           : "bulk transfer did not complete before the 300-second event sampling bound";
            return false;
        }
        return true;
    };

    for (;;) {
        bool result_received = false;
        bool failed = false;
        Clock::time_point result_received_at{};
        {
            std::lock_guard<std::mutex> lock(c.mutex);
            result_received = c.bulk.result_received;
            result_received_at = c.bulk.result_received_at;
            failed = c.failed;
        }
        if (failed) {
            error = ClientError(c);
            return false;
        }
        if (result_received) {
            if (result_received_at > event_sampling_deadline) {
                error = "bulk transfer completed after the 300-second event sampling bound";
                return false;
            }
            break;
        }

        auto now = Clock::now();
        if (now >= event_sampling_deadline) {
            if (result_completed_before_bound()) break;
            return false;
        }
        if (next_event < kMaxEvents && now >= next_event_at) {
            bool event_slot_ready = false;
            {
                std::unique_lock<std::mutex> lock(c.mutex);
                event_slot_ready = c.cv.wait_until(lock, event_sampling_deadline, [&] {
                    return c.failed || c.bulk.result_received || c.event.pending_sends < kMaxEventInFlight;
                });
                if (c.failed) {
                    error = c.error;
                    return false;
                }
                if (c.bulk.result_received) {
                    result_received_at = c.bulk.result_received_at;
                    lock.unlock();
                    if (result_received_at > event_sampling_deadline) {
                        error = "bulk transfer completed after the 300-second event sampling bound";
                        return false;
                    }
                    break;
                }
            }
            if (!event_slot_ready || Clock::now() >= event_sampling_deadline) {
                if (result_completed_before_bound()) break;
                return false;
            }
            if (!SendClientEvent(c.event, next_event + 1, error)) return false;
            ++next_event;
            next_event_at += event_period;
            auto after_send = Clock::now();
            if (next_event_at <= after_send) next_event_at = after_send + event_period;
        }

        uint32_t pending = 0;
        {
            std::lock_guard<std::mutex> lock(c.mutex);
            pending = c.bulk.pending_sends;
        }
        if (chunks_queued < kBulkChunks && pending < kMaxBulkInFlight) {
            if (!bulk_start_ns) bulk_start_ns = RawNowNs();
            std::vector<uint8_t> data(chunk.begin(), chunk.end());
            QUIC_SEND_FLAGS flags = chunks_queued + 1 == kBulkChunks ? QUIC_SEND_FLAG_FIN : QUIC_SEND_FLAG_NONE;
            if (!ClientSend(&c.bulk, std::move(data), flags)) {
                error = ClientError(c);
                if (error.empty()) error = "failed to queue a bulk chunk";
                return false;
            }
            ++chunks_queued;
            continue;
        }

        std::unique_lock<std::mutex> lock(c.mutex);
        auto deadline = std::min(next_event_at, event_sampling_deadline);
        if (next_event >= kMaxEvents) deadline = event_sampling_deadline;
        c.cv.wait_until(lock, deadline, [&] {
            return c.failed || c.bulk.result_received || (chunks_queued < kBulkChunks && c.bulk.pending_sends < kMaxBulkInFlight);
        });
    }

    uint64_t bulk_ack_ns = RawNowNs();
    duration_ns = bulk_start_ns && bulk_ack_ns >= bulk_start_ns ? bulk_ack_ns - bulk_start_ns : 0;
    if (!duration_ns) {
        error = "invalid bulk transfer duration";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!c.bulk.result_ok || c.bulk.bulk_bytes != kBulkBytes || c.bulk.bulk_crc != expected_crc || chunks_queued != kBulkChunks) {
            error = "bulk receiver byte/checksum verification mismatch";
            return false;
        }
        checksum = c.bulk.bulk_crc;
    }

    HQUIC event_handle = nullptr;
    if (!BeginClientStreamApiCall(c.event, event_handle)) {
        error = "loaded event stream is shutting down before graceful close";
        return false;
    }
    QUIC_STATUS shutdown_status = g_api->StreamShutdown(event_handle, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
    EndClientStreamApiCall(c.event);
    if (QUIC_FAILED(shutdown_status)) {
        error = "failed to gracefully close loaded event stream";
        return false;
    }
    if (!WaitClient(c, [&] { return c.bulk.peer_fin && c.bulk.closed && c.bulk.handle_close_complete && c.bulk.pending_sends == 0 &&
                             c.event.peer_fin && c.event.closed && c.event.handle_close_complete && c.event.pending_sends == 0; }, 180s, error)) return false;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.event.event_acked != c.event.event_send_times.size() ||
            c.event.event_latencies.size() != c.event.event_acked || c.event.event_latencies.empty()) {
            error = "loaded event stream did not echo every timestamped event";
            return false;
        }
        event_count = c.event.event_acked;
        p50 = Quantile(c.event.event_latencies, 0.50);
        p99 = Quantile(c.event.event_latencies, 0.99);
    }
    p50_delta = p50 >= options.baseline_p50_ns ? int64_t(p50 - options.baseline_p50_ns)
                                               : -int64_t(options.baseline_p50_ns - p50);
    p99_delta = p99 >= options.baseline_p99_ns ? int64_t(p99 - options.baseline_p99_ns)
                                               : -int64_t(options.baseline_p99_ns - p99);
    return true;
}

void AppendCoreBytes(std::vector<uint8_t>& out, const std::vector<std::byte>& in) {
    const auto* p = reinterpret_cast<const uint8_t*>(in.data());
    out.insert(out.end(), p, p + in.size());
}

struct InputClientStats {
    uint64_t generated = 0;
    uint64_t serialized = 0;
    uint64_t superseded = 0;
    uint64_t encoded_bytes = 0;
    uint64_t wire_bytes = 0;
    uint64_t batches = 0;
    uint64_t last_sample_ns = 0;
};

// Caller holds the input-pipeline mutex for the Stream and metrics access.
void PushInput(dv::input::Stream& stream, const dv::input::Input& input, bool distinct, InputClientStats& stats) {
    uint64_t prior = stream.last();
    uint64_t seq = stream.push(input);
    ++stats.generated;
    if (seq == prior) ++stats.superseded;
    if (distinct) stream.sent(seq); // Seal each sample; transport still flushes the collected run at 60 Hz.
}

// The caller holds the input-pipeline mutex: after() returns spans into each
// Stream, and merge-mode sent() must seal this exact four-tick snapshot before
// the producer can append the next group.
bool BuildInputFlush(std::array<dv::input::Stream, 4>& streams, std::array<uint64_t, 4>& cursors, uint64_t batch,
                     bool distinct, InputClientStats& stats, std::vector<uint8_t>& frame, std::string& error) {
    std::array<dv::Writer, 4> encoded;
    std::array<uint64_t, 4> cutoffs{};
    uint64_t records = 0;
    uint64_t encoded_bytes = 0;
    for (size_t i = 0; i < streams.size(); ++i) {
        std::span<const dv::input::Input> run = streams[i].after(cursors[i]);
        dv::input::encode(encoded[i], run);
        cutoffs[i] = streams[i].last();
        records += run.size();
        encoded_bytes += encoded[i].size();
    }
    if (encoded_bytes > kMaxFramePayload - 24) {
        error = "input flush exceeded bounded frame capacity";
        return false;
    }
    std::vector<uint8_t> payload(24);
    payload.reserve(24 + size_t(encoded_bytes));
    PutU32(payload.data(), 4);
    PutU32(payload.data() + 4, 4);
    size_t offset = 8;
    for (const dv::Writer& writer : encoded) {
        if (writer.size() > std::numeric_limits<uint32_t>::max()) {
            error = "input run length overflow";
            return false;
        }
        PutU32(payload.data() + offset, uint32_t(writer.size()));
        offset += 4;
    }
    for (const dv::Writer& writer : encoded) AppendCoreBytes(payload, writer.buf());
    frame = MakeFrame(kInputBatch, batch, payload);

    for (size_t i = 0; i < streams.size(); ++i) {
        cursors[i] = cutoffs[i];
        if (!distinct && cutoffs[i]) streams[i].sent(cutoffs[i]);
    }
    stats.serialized += records;
    stats.encoded_bytes += encoded_bytes;
    stats.wire_bytes += frame.size();
    ++stats.batches;
    return true;
}

struct InputPipeline {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> cancelled{false};
    std::string error;
    uint64_t produced_ticks = 0;
    uint64_t captured_batches = 0;
    bool producer_done = false;
    bool flush_done = false;
    std::vector<std::vector<uint8_t>> frames;
    size_t next_frame = 0;
};

bool WaitInputPendingBelow(ClientStream& stream, uint32_t limit, std::chrono::seconds timeout,
                           InputPipeline& pipeline, std::string& error) {
    Client& client = *stream.client;
    std::unique_lock<std::mutex> lock(client.mutex);
    bool done = client.cv.wait_for(lock, timeout, [&] {
        return client.failed || pipeline.cancelled.load(std::memory_order_acquire) || stream.pending_sends < limit;
    });
    if (client.failed) {
        error = client.error;
        return false;
    }
    if (pipeline.cancelled.load(std::memory_order_acquire)) {
        lock.unlock();
        std::lock_guard<std::mutex> pipeline_lock(pipeline.mutex);
        error = pipeline.error.empty() ? "input pipeline was canceled" : pipeline.error;
        return false;
    }
    if (!done) {
        error = "timed out waiting for bounded MsQuic send queue";
        return false;
    }
    return true;
}

bool RunInput(Client& c, const ClientOptions& options, bool merge, InputClientStats& stats, std::string& error) {
    if (!StartClientStream(c, c.input, ClientStream::Role::Input, error)) return false;
    std::array<uint8_t, 16> hello{};
    PutU32(hello.data(), merge ? 2 : 1);
    PutU32(hello.data() + 4, options.seconds);
    PutU32(hello.data() + 8, kInputHz);
    PutU32(hello.data() + 12, kFlushHz);
    if (!SendClientFrame(c.input, kInputHello, 0, hello, QUIC_SEND_FLAG_NONE, error)) return false;
    stats.wire_bytes += kWireHeaderSize + hello.size();

    constexpr uint64_t kTicksPerBatch = kInputHz / kFlushHz;
    static_assert(kInputHz % kFlushHz == 0 && kTicksPerBatch == 4,
                  "input batches must contain exactly four 240-Hz ticks");
    // Whole-second traces are exact multiples of four ticks. Do not silently
    // send a partial batch: the wire protocol and server validation require four.
    const uint64_t ticks = uint64_t(options.seconds) * kInputHz;
    if (ticks % kTicksPerBatch != 0) {
        error = "input trace ends with a partial four-tick flush batch";
        return false;
    }
    const uint64_t batch_count = ticks / kTicksPerBatch;
    const uint64_t expected_batch_count = uint64_t(options.seconds) * kFlushHz;
    if (batch_count != expected_batch_count) {
        error = "input tick count does not match the configured flush rate";
        return false;
    }
    if (batch_count > kMaxInputBatches) {
        error = "input flush queue exceeds the bounded trace profile";
        return false;
    }

    // The three independent 240-Hz source traces each use the real core Stream,
    // keeping same-kind samples consecutive and eligible under its actual policy;
    // a fourth core Stream carries lossless contact/key edge guards. One QUIC
    // stream multiplexes the encoded flushes from all four lanes.
    std::array<dv::input::Stream, 4> streams;
    std::array<uint64_t, 4> cursors{};
    const bool distinct = !merge;
    InputPipeline pipeline;
    try {
        pipeline.frames.reserve(size_t(batch_count));
    } catch (...) {
        error = "failed to reserve bounded input flush queue";
        return false;
    }

    auto stop_pipeline = [&](const std::string& why) {
        {
            std::lock_guard<std::mutex> lock(pipeline.mutex);
            if (pipeline.error.empty()) pipeline.error = why;
            pipeline.cancelled.store(true, std::memory_order_release);
        }
        pipeline.cv.notify_all();
        c.cv.notify_all();
    };

    // Sample generation is deliberately isolated from QUIC backpressure. The
    // caller snapshots one four-tick batch at a time; a sender thread drains
    // those immutable frames and may wait on MsQuic without stalling this thread.
    auto produce_samples = [&] {
        try {
            const auto start = Clock::now();
            for (uint64_t tick = 0; tick < ticks; ++tick) {
                const auto deadline = start + std::chrono::nanoseconds(((tick + 1) * 1000000000ull) / kInputHz);
                {
                    std::unique_lock<std::mutex> lock(pipeline.mutex);
                    if (pipeline.cv.wait_until(lock, deadline, [&] {
                            return pipeline.cancelled.load(std::memory_order_acquire);
                        })) return;
                }

                const uint64_t sample_ns = RawNowNs();
                if (!sample_ns) {
                    stop_pipeline("clock_gettime(CLOCK_MONOTONIC_RAW) failed");
                    return;
                }
                {
                    // Stream and its counters have no internal synchronization.
                    // Keep pushes, per-push sent() in distinct mode, and metrics
                    // updates atomic with respect to the flush snapshot.
                    std::lock_guard<std::mutex> lock(pipeline.mutex);
                    if (pipeline.cancelled.load(std::memory_order_acquire)) return;
                    stats.last_sample_ns = sample_ns;
                    for (unsigned category = 0; category < 3; ++category) {
                        dv::input::Input input = ExpectedTraceInput(category, tick, sample_ns);
                        PushInput(streams[category], input, distinct, stats);
                    }
                    // Five deliberate non-mergeable records verify that contact and key edges
                    // remain lossless in both policies. They are included in all counts.
                    if (tick == 0) {
                        dv::input::Input contact{};
                        contact.kind = dv::input::Kind::Pointer;
                        contact.phase = dv::input::Phase::Down;
                        contact.step = 1;
                        contact.time_ns = sample_ns;
                        contact.target = kInputTarget;
                        contact.source = kContactSource;
                        contact.pointer = 77;
                        contact.at.x = 0.25;
                        contact.at.y = 0.5;
                        PushInput(streams[3], contact, distinct, stats);
                        dv::input::Input key{};
                        key.kind = dv::input::Kind::Key;
                        key.phase = dv::input::Phase::Down;
                        key.step = 1;
                        key.time_ns = sample_ns + 1;
                        key.target = kInputTarget;
                        key.source = kKeyboardSource;
                        key.code = 65;
                        PushInput(streams[3], key, distinct, stats);
                    } else if (tick == 1) {
                        dv::input::Input contact{};
                        contact.kind = dv::input::Kind::Pointer;
                        contact.phase = dv::input::Phase::Move;
                        contact.step = 2;
                        contact.time_ns = sample_ns;
                        contact.target = kInputTarget;
                        contact.source = kContactSource;
                        contact.pointer = 77;
                        contact.at.x = 0.5;
                        contact.at.y = 0.75;
                        PushInput(streams[3], contact, distinct, stats);
                    } else if (tick == 2) {
                        dv::input::Input contact{};
                        contact.kind = dv::input::Kind::Pointer;
                        contact.phase = dv::input::Phase::Up;
                        contact.step = 3;
                        contact.time_ns = sample_ns;
                        contact.target = kInputTarget;
                        contact.source = kContactSource;
                        contact.pointer = 77;
                        contact.at.x = 0.75;
                        contact.at.y = 0.875;
                        PushInput(streams[3], contact, distinct, stats);
                        dv::input::Input key{};
                        key.kind = dv::input::Kind::Key;
                        key.phase = dv::input::Phase::Up;
                        key.step = 3;
                        key.time_ns = sample_ns + 1;
                        key.target = kInputTarget;
                        key.source = kKeyboardSource;
                        key.code = 65;
                        PushInput(streams[3], key, distinct, stats);
                    }
                    pipeline.produced_ticks = tick + 1;
                }
                pipeline.cv.notify_all();

                // Do not let tick N+1 merge into the batch ending at N before
                // the flush thread has encoded it and called sent() in merge mode.
                if ((tick + 1) % kTicksPerBatch == 0) {
                    const uint64_t batch = (tick + 1) / kTicksPerBatch;
                    std::unique_lock<std::mutex> lock(pipeline.mutex);
                    pipeline.cv.wait(lock, [&] {
                        return pipeline.cancelled.load(std::memory_order_acquire) || pipeline.captured_batches >= batch;
                    });
                    if (pipeline.cancelled.load(std::memory_order_acquire)) return;
                }
            }
            {
                std::lock_guard<std::mutex> lock(pipeline.mutex);
                pipeline.producer_done = true;
            }
            pipeline.cv.notify_all();
        } catch (...) {
            stop_pipeline("input sample producer failed unexpectedly");
        }
    };

    auto send_batches = [&] {
        try {
            for (;;) {
                std::vector<uint8_t> frame;
                {
                    std::unique_lock<std::mutex> lock(pipeline.mutex);
                    pipeline.cv.wait(lock, [&] {
                        return pipeline.cancelled.load(std::memory_order_acquire) ||
                               pipeline.next_frame < pipeline.frames.size() || pipeline.flush_done;
                    });
                    if (pipeline.cancelled.load(std::memory_order_acquire)) return;
                    if (pipeline.next_frame == pipeline.frames.size()) {
                        if (pipeline.flush_done) return;
                        continue;
                    }
                    frame = std::move(pipeline.frames[pipeline.next_frame++]);
                }

                std::string send_error;
                if (!WaitInputPendingBelow(c.input, kMaxInputInFlight, 180s, pipeline, send_error)) {
                    stop_pipeline(send_error.empty() ? "failed waiting for bounded input send queue" : send_error);
                    return;
                }
                if (!ClientSend(&c.input, std::move(frame))) {
                    send_error = ClientError(c);
                    stop_pipeline(send_error.empty() ? "failed to queue input batch" : send_error);
                    return;
                }
            }
        } catch (...) {
            stop_pipeline("input batch sender failed unexpectedly");
        }
    };

    std::thread producer;
    std::thread sender;
    try {
        producer = std::thread(produce_samples);
        sender = std::thread(send_batches);
    } catch (...) {
        stop_pipeline("failed to start input producer and sender threads");
        if (producer.joinable()) producer.join();
        if (sender.joinable()) sender.join();
        error = "failed to start input producer and sender threads";
        return false;
    }

    bool flush_complete = true;
    try {
        for (uint64_t batch = 1; batch <= batch_count; ++batch) {
            std::unique_lock<std::mutex> lock(pipeline.mutex);
            pipeline.cv.wait(lock, [&] {
                return pipeline.cancelled.load(std::memory_order_acquire) ||
                       pipeline.produced_ticks >= batch * kTicksPerBatch;
            });
            if (pipeline.cancelled.load(std::memory_order_acquire)) {
                flush_complete = false;
                break;
            }

            std::vector<uint8_t> frame;
            std::string flush_error;
            if (!BuildInputFlush(streams, cursors, batch, distinct, stats, frame, flush_error)) {
                if (pipeline.error.empty()) pipeline.error = flush_error;
                pipeline.cancelled.store(true, std::memory_order_release);
                flush_complete = false;
                lock.unlock();
                pipeline.cv.notify_all();
                c.cv.notify_all();
                break;
            }
            pipeline.frames.push_back(std::move(frame));
            pipeline.captured_batches = batch;
            lock.unlock();
            pipeline.cv.notify_all();
        }
    } catch (...) {
        flush_complete = false;
        stop_pipeline("input flush preparation failed unexpectedly");
    }
    if (!flush_complete && !pipeline.cancelled.load(std::memory_order_acquire))
        stop_pipeline("input flush sequence ended before all full batches were captured");
    {
        std::lock_guard<std::mutex> lock(pipeline.mutex);
        pipeline.flush_done = true;
    }
    pipeline.cv.notify_all();

    // On success, the producer finishes only after the last full batch is
    // captured, and the sender drains every queued frame before returning.
    if (producer.joinable()) producer.join();
    if (sender.joinable()) sender.join();

    const uint64_t generated_expected = ticks * 3 + 5;
    const uint64_t serialized_expected = (merge ? batch_count * 3 : ticks * 3) + 5;
    const uint64_t superseded_expected = generated_expected - serialized_expected;
    {
        std::lock_guard<std::mutex> lock(pipeline.mutex);
        if (pipeline.cancelled.load(std::memory_order_acquire)) {
            error = pipeline.error.empty() ? "input pipeline was canceled" : pipeline.error;
            return false;
        }
        if (!flush_complete || !pipeline.producer_done || pipeline.produced_ticks != ticks ||
            pipeline.captured_batches != batch_count || pipeline.frames.size() != batch_count ||
            pipeline.next_frame != batch_count) {
            error = "input producer, full-batch flush, or sender drain count mismatch";
            return false;
        }
        if (stats.generated != generated_expected || stats.serialized != serialized_expected ||
            stats.superseded != superseded_expected || stats.generated != stats.serialized + stats.superseded ||
            stats.batches != batch_count || stats.last_sample_ns == 0) {
            error = "local input generated/serialized/superseded count mismatch";
            return false;
        }
    }

    std::array<uint8_t, 48> done{};
    PutU64(done.data(), stats.generated);
    PutU64(done.data() + 8, stats.serialized);
    PutU64(done.data() + 16, stats.superseded);
    PutU64(done.data() + 24, stats.encoded_bytes);
    PutU64(done.data() + 32, stats.batches);
    PutU64(done.data() + 40, stats.last_sample_ns);
    if (!SendClientFrame(c.input, kInputDone, stats.batches + 1, done, QUIC_SEND_FLAG_FIN, error)) return false;
    stats.wire_bytes += kWireHeaderSize + done.size();

    if (!WaitClient(c, [&] { return c.input.result_received && c.input.peer_fin && c.input.closed &&
                                  c.input.handle_close_complete && c.input.pending_sends == 0; }, 180s, error)) return false;
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!c.input.result_ok || c.input.input_generated != stats.generated || c.input.input_serialized != stats.serialized ||
            c.input.input_superseded != stats.superseded || c.input.input_encoded_bytes != stats.encoded_bytes ||
            c.input.input_batches != stats.batches || c.input.input_newest_ns != stats.last_sample_ns ||
            c.input.input_age_p50_ns > c.input.input_age_p99_ns) {
            error = "server input acknowledgment does not match client input counts/bytes/sample";
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(pipeline.mutex);
        // The actual Stream ack follows receiver verification, mirroring the core
        // outbox lifecycle and releasing its bounded retained records.
        for (auto& stream : streams) stream.ack(stream.last());
    }
    return true;
}

bool RunClientTrial(const ClientOptions& options) {
    std::string error;
    QuicRuntime runtime;
    if (!runtime.Open(error) || !runtime.OpenConfiguration(false, {}, {}, error)) {
        PrintErrorJson(options.mode, error);
        return false;
    }
    Client client{};
    if (!ConnectClient(client, options, runtime, error)) {
        bool has_connection = client.NeedsShutdownWait();
        SetConnectionShuttingDown(client);
        if (has_connection) WaitForClientShutdown(client, error);
        PrintErrorJson(options.mode, error);
        return false;
    }

    bool ok = false;
    uint64_t p50 = 0, p99 = 0, events = 0, duration_ns = 0;
    uint32_t checksum = 0;
    int64_t p50_delta = 0;
    int64_t p99_delta = 0;
    InputClientStats input_stats;
    std::ostringstream result_json;
    if (options.mode == "event-baseline") {
        uint64_t elapsed = 0;
        ok = RunEventBaseline(client, options, p50, p99, elapsed, events, error);
        duration_ns = elapsed;
        p50_delta = 0;
        p99_delta = 0;
    } else if (options.mode == "bulk-events") {
        ok = RunBulkEvents(client, options, p50, p99, p50_delta, p99_delta, events, duration_ns, checksum, error);
    } else {
        bool merge = options.mode == "input-merge";
        ok = RunInput(client, options, merge, input_stats, error);
    }

    if (ok) {
        if (options.mode == "event-baseline") {
            result_json << "{\"ok\":true,\"mode\":\"event-baseline\",\"connection_count\":1,\"alpn\":\"" << kAlpnText
                      << "\",\"event_size_bytes\":64,\"event_rate_hz\":120,\"events_sent\":" << events
                      << ",\"events_acked\":" << events << ",\"duration_ns\":" << duration_ns
                      << ",\"one_way_clock\":\"CLOCK_MONOTONIC_RAW (same-host server/client)\",\"one_way_p50_ns\":" << p50
                      << ",\"one_way_p99_ns\":" << p99 << ",\"event_p99_delta_vs_baseline_ns\":0}\n";
        } else if (options.mode == "bulk-events") {
            double goodput = duration_ns ? (double(kBulkBytes) * 1e9 / double(duration_ns) / (1024.0 * 1024.0)) : 0.0;
            result_json << "{\"ok\":true,\"mode\":\"bulk-events\",\"connection_count\":1,\"alpn\":\"" << kAlpnText
                      << "\",\"bulk_payload_bytes\":" << kBulkBytes << ",\"bulk_chunk_bytes\":" << kBulkChunkBytes
                      << ",\"bulk_chunks\":" << kBulkChunks << ",\"bulk_checksum_crc32c\":\"" << Hex32(checksum)
                      << "\",\"bulk_duration_ns\":" << duration_ns << ",\"bulk_goodput_mib_s\":" << std::fixed << std::setprecision(3) << goodput
                      << ",\"event_size_bytes\":64,\"event_rate_hz\":120,\"events_sent\":" << events << ",\"events_acked\":" << events
                      << ",\"one_way_clock\":\"CLOCK_MONOTONIC_RAW (same-host server/client)\",\"one_way_p50_ns\":" << p50
                      << ",\"one_way_p99_ns\":" << p99 << ",\"baseline_event_p50_ns\":" << options.baseline_p50_ns
                      << ",\"baseline_event_p99_ns\":" << options.baseline_p99_ns
                      << ",\"event_p50_delta_vs_baseline_ns\":" << p50_delta
                      << ",\"event_p99_delta_vs_baseline_ns\":" << p99_delta << "}\n";
        } else {
            const uint64_t samples_per_trace = uint64_t(options.seconds) * kInputHz;
            const uint64_t serialized_per_trace = options.mode == "input-merge" ? uint64_t(options.seconds) * kFlushHz : samples_per_trace;
            const uint64_t superseded_per_trace = samples_per_trace - serialized_per_trace;
            result_json << "{\"ok\":true,\"mode\":\"" << options.mode << "\",\"connection_count\":1,\"alpn\":\"" << kAlpnText
                      << "\",\"trace_seconds\":" << options.seconds << ",\"sample_rate_hz\":240,\"flush_rate_hz\":60"
                      << ",\"generated_records\":" << input_stats.generated << ",\"serialized_records\":" << input_stats.serialized
                      << ",\"superseded_records\":" << input_stats.superseded
                      << ",\"generated_hover_records\":" << samples_per_trace << ",\"serialized_hover_records\":" << serialized_per_trace
                      << ",\"superseded_hover_records\":" << superseded_per_trace
                      << ",\"generated_axis_records\":" << samples_per_trace << ",\"serialized_axis_records\":" << serialized_per_trace
                      << ",\"superseded_axis_records\":" << superseded_per_trace
                      << ",\"generated_motion_records\":" << samples_per_trace << ",\"serialized_motion_records\":" << serialized_per_trace
                      << ",\"superseded_motion_records\":" << superseded_per_trace
                      << ",\"generated_contact_key_records\":5,\"serialized_contact_key_records\":5"
                      << ",\"encoded_bytes\":" << input_stats.encoded_bytes << ",\"application_stream_bytes\":" << input_stats.wire_bytes
                      << ",\"received_records\":" << input_stats.serialized << ",\"received_encoded_bytes\":" << input_stats.encoded_bytes
                      << ",\"flush_batches\":" << input_stats.batches << ",\"age_clock\":\"CLOCK_MONOTONIC_RAW (same-host)\""
                      << ",\"newest_represented_sample_age_ns\":" << client.input.input_age_ns
                      << ",\"newest_sample_batch_age_p50_ns\":" << client.input.input_age_p50_ns
                      << ",\"newest_sample_batch_age_p99_ns\":" << client.input.input_age_p99_ns
                      << ",\"newest_represented_sample_time_ns\":" << client.input.input_newest_ns << "}\n";
        }
    }

    if (!ok) {
        if (error.empty()) error = ClientError(client);
        if (error.empty()) error = "client trial failed";
    }
    SetConnectionShuttingDown(client);
    std::string shutdown_error;
    if (!WaitForClientShutdown(client, shutdown_error) && ok) {
        ok = false;
        error = shutdown_error;
    }
    if (!ok) PrintErrorJson(options.mode, error);
    else std::cout << result_json.str();
    return ok;
}

// ---- Server command ------------------------------------------------------------

struct ServerOptions {
    uint16_t port = 0;
    std::string certificate;
    std::string private_key;
};

bool ParseServerOptions(int argc, char** argv, ServerOptions& options, std::string& error) {
    bool have_port = false, have_cert = false, have_key = false;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (i + 1 >= argc) {
            error = "missing value after " + std::string(arg);
            return false;
        }
        std::string_view value(argv[++i]);
        uint64_t parsed = 0;
        if (arg == "--port") {
            if (!ParseUnsigned(value, parsed) || parsed == 0 || parsed > 65535) {
                error = "--port must be in 1..65535";
                return false;
            }
            options.port = uint16_t(parsed);
            have_port = true;
        } else if (arg == "--certificate") {
            options.certificate = value;
            have_cert = true;
        } else if (arg == "--private-key") {
            options.private_key = value;
            have_key = true;
        } else {
            error = "unknown server argument " + std::string(arg);
            return false;
        }
    }
    if (!have_port || !have_cert || !have_key) {
        error = "server requires --port PORT --certificate CERT --private-key KEY";
        return false;
    }
    return true;
}

int RunServer(const ServerOptions& options) {
    std::string error;
    QuicRuntime runtime;
    if (!runtime.Open(error) || !runtime.OpenConfiguration(true, options.certificate, options.private_key, error)) {
        std::cerr << "{\"server\":\"error\",\"error\":\"" << JsonEscape(error) << "\"}\n";
        return 1;
    }
    ServerRuntimeEx server{};
    server.configuration = runtime.configuration;
    QUIC_STATUS status = g_api->ListenerOpen(runtime.registration, ServerListenerCallbackConfigured, &server, &server.listener);
    if (QUIC_FAILED(status)) {
        std::cerr << "{\"server\":\"error\",\"error\":\"ListenerOpen failed with status " << status << "\"}\n";
        return 1;
    }
    QUIC_ADDR address{};
    QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_UNSPEC);
    QuicAddrSetPort(&address, options.port);
    status = g_api->ListenerStart(server.listener, &kAlpn, 1, &address);
    if (QUIC_FAILED(status)) {
        g_api->ListenerClose(server.listener);
        server.listener = nullptr;
        std::cerr << "{\"server\":\"error\",\"error\":\"ListenerStart failed with status " << status << "\"}\n";
        return 1;
    }

    struct sigaction action{};
    action.sa_handler = SignalHandler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::cerr << "{\"server\":\"listening\",\"port\":" << options.port << ",\"alpn\":\"" << kAlpnText << "\"}\n";
    while (!g_stop_server) std::this_thread::sleep_for(100ms);

    server.accepting.store(false, std::memory_order_release);
    g_api->ListenerStop(server.listener);
    g_api->ListenerClose(server.listener);
    server.listener = nullptr;
    auto connections = server.Snapshot();
    for (ServerConnection* c : connections) {
        HQUIC connection = c->handle.load(std::memory_order_acquire);
        if (connection) g_api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
        c->Release();
    }
    {
        std::unique_lock<std::mutex> lock(server.mutex);
        server.cv.wait(lock, [&] { return server.connections.empty(); });
    }
    std::cerr << "{\"server\":\"stopped\",\"port\":" << options.port << "}\n";
    return 0;
}

void PrintUsage() {
    std::cerr << "Usage:\n"
              << "  msquic_appbench server --port PORT --certificate CERT --private-key KEY\n"
              << "  msquic_appbench event-baseline --host HOST --port PORT [--duration-seconds N]\n"
              << "  msquic_appbench bulk-events --host HOST --port PORT --baseline-p50-ns N --baseline-p99-ns N\n"
              << "  msquic_appbench input-distinct|input-merge --host HOST --port PORT [--trace-seconds N]\n"
              << "The baseline p99 value for bulk-events is the one_way_p99_ns field from event-baseline JSON.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        PrintErrorJson("", "a server command or client mode is required");
        return 2;
    }
    const std::string command = argv[1];
    if (command == "server") {
        ServerOptions options;
        std::string error;
        if (!ParseServerOptions(argc, argv, options, error)) {
            PrintUsage();
            std::cerr << "{\"server\":\"error\",\"error\":\"" << JsonEscape(error) << "\"}\n";
            return 2;
        }
        return RunServer(options);
    }

    ClientOptions options;
    std::string error;
    if (!ParseClientOptions(argc, argv, options, error)) {
        PrintUsage();
        PrintErrorJson(command, error);
        return 2;
    }
    return RunClientTrial(options) ? 0 : 1;
}
