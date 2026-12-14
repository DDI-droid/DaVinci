// Design-fit proofs on MsQuic: the merged LinkSender and Reassembler over real MsQuic streams and datagrams.
#include <condition_variable>
#include <string_view>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define QUIC_API_ENABLE_PREVIEW_FEATURES 1
#include "msquic.h"

#include "fit_common.hpp"

using namespace fit;

namespace {

const QUIC_API_TABLE* g_api = nullptr;
HQUIC g_reg = nullptr;
std::string g_cert, g_key;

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

struct MqRx {
    Receiver* rx = nullptr;
    HQUIC conn = nullptr, progress = nullptr;
};

struct MqSender final : SenderCore {
    MqSender(const QueueLimits& q, uint64_t cap_bytes, uint64_t epoch_value) : SenderCore(q, cap_bytes, epoch_value) {}

    HQUIC conn = nullptr;
    HQUIC event_stream = nullptr;
    std::vector<HQUIC> slot_stream;
    uint32_t gen = 0;
    std::atomic<bool> connected{false}, lost{false};
    std::atomic<uint64_t> dgram_ready{0}, dgram_max{0}, dgram_lost{0}, dgram_acked{0};

    void Pump() override {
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

    HQUIC OpenStream(bool event, uint32_t slot, bool in_callback) {
        HQUIC s = nullptr;
        if (QUIC_FAILED(g_api->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, StreamCb, this, &s))) return nullptr;
        if (in_callback) {
            uint16_t priority = event ? 0xFFFF : 0x7FFF;
            g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
            g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE);
            g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
        }
        auto* op = new TxOp;
        op->gen = gen;
        op->pre = Preface{kMagicData, slot, uint8_t(event ? 1 : 0)};
        op->bufs[0] = {uint32_t(sizeof(Preface)), reinterpret_cast<uint8_t*>(&op->pre)};
        if (QUIC_FAILED(g_api->StreamSend(s, op->bufs, 1, in_callback ? QUIC_SEND_FLAG_NONE : QUIC_SEND_FLAG_START, op))) delete op;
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
        if (stream == nullptr) stream = OpenStream(event, f.channel_slot, false);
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
        if (event) {
            ++units_event;
            if (f.first) NoteEventSent(f.id);
        } else {
            ++units_data;
        }
    }

    static QUIC_STATUS QUIC_API StreamCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
        auto* tx = static_cast<MqSender*>(ctx);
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

    static QUIC_STATUS QUIC_API ConnCb(HQUIC conn, void* ctx, QUIC_CONNECTION_EVENT* ev);
};

struct ProgressRx {
    MqSender* tx;
    std::vector<uint8_t> acc;
};

QUIC_STATUS QUIC_API ProgressRxCb(HQUIC stream, void* ctx, QUIC_STREAM_EVENT* ev) {
    auto* p = static_cast<ProgressRx*>(ctx);
    if (ev->Type == QUIC_STREAM_EVENT_RECEIVE) {
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; ++i)
            p->acc.insert(p->acc.end(), ev->RECEIVE.Buffers[i].Buffer, ev->RECEIVE.Buffers[i].Buffer + ev->RECEIVE.Buffers[i].Length);
        p->tx->FeedProgress(p->acc);
    } else if (ev->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) {
        g_api->StreamClose(stream);
        delete p;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API MqSender::ConnCb(HQUIC conn, void* ctx, QUIC_CONNECTION_EVENT* ev) {
    auto* tx = static_cast<MqSender*>(ctx);
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        std::lock_guard<std::recursive_mutex> l(tx->mu);
        tx->OpenControl();
        tx->OpenStream(true, 0, true);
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
        if (!s->ctrl) OnStreamReset(rx, ev->PEER_SEND_ABORTED.ErrorCode);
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
    auto* m = static_cast<MqRx*>(ctx);
    Receiver* rx = m->rx;
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        HQUIC s = nullptr;
        if (QUIC_SUCCEEDED(g_api->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, ProgressTxCb, m, &s))) {
            uint16_t priority = 0xFFFF;
            g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof(priority), &priority);
            if (QUIC_SUCCEEDED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) m->progress = s;
            else g_api->StreamClose(s);
        }
        rx->MaybeResume();
        break;
    }
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        auto* s = new RxStream;
        s->rx = rx;
        g_api->SetCallbackHandler(ev->PEER_STREAM_STARTED.Stream, reinterpret_cast<void*>(RxStreamCb), s);
        break;
    }
    case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        rx->OnDatagram(ev->DATAGRAM_RECEIVED.Buffer->Buffer, ev->DATAGRAM_RECEIVED.Buffer->Length);
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            m->conn = nullptr;
            m->progress = nullptr;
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
    MqRx* mrx = nullptr;
};
Env* g_env = nullptr;

QUIC_STATUS QUIC_API ListenerCb(HQUIC, void*, QUIC_LISTENER_EVENT* ev) {
    if (ev->Type == QUIC_LISTENER_EVENT_NEW_CONNECTION) {
        MqRx* m = g_env->mrx;
        {
            std::lock_guard<std::recursive_mutex> l(m->rx->mu);
            m->conn = ev->NEW_CONNECTION.Connection;
        }
        g_api->SetCallbackHandler(ev->NEW_CONNECTION.Connection, reinterpret_cast<void*>(ServerConnCb), m);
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

struct MqRig final : Rig {
    Env env;
    MqRx* mrx = nullptr;
    MqSender* mtx = nullptr;

    MqRig(uint16_t server_uni, bool datagram, uint64_t cap) {
        rx = new Receiver(MakeLimits());
        mrx = new MqRx{rx, nullptr, nullptr};
        rx->send = [this](std::vector<uint8_t> bytes) { SendMsg(mrx->progress, std::move(bytes)); };
        rx->can_send = [this] { return mrx->progress != nullptr; };
        env.mrx = mrx;
        tx = mtx = new MqSender(MakeLimits(), cap, RandomEpoch());
        if (!EnvStart(env, server_uni, datagram)) return;
        ok = Connect();
    }

    bool Connect() {
        mtx->connected = false;
        mtx->lost = false;
        {
            std::lock_guard<std::recursive_mutex> l(mtx->mu);
            if (QUIC_FAILED(g_api->ConnectionOpen(g_reg, MqSender::ConnCb, mtx, &mtx->conn))) return false;
        }
        if (QUIC_FAILED(g_api->ConnectionStart(mtx->conn, env.conf_c, QUIC_ADDRESS_FAMILY_INET, "127.0.0.1", kPort))) return false;
        return WaitUntil([&] { return mtx->gate.load(); }, 15000);
    }

    void KillFromReceiver() override {
        std::lock_guard<std::recursive_mutex> l(rx->mu);
        if (mrx->conn != nullptr) g_api->ConnectionShutdown(mrx->conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 77);
    }
    bool Lost() override { return mtx->lost.load(); }
    bool Reconnect() override { return Connect(); }
    void Close() override {
        HQUIC c = nullptr;
        {
            std::lock_guard<std::recursive_mutex> l(mtx->mu);
            c = mtx->conn;
        }
        if (c != nullptr) g_api->ConnectionShutdown(c, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
        WaitUntil([&] { return mtx->lost.load(); }, 5000);
        SleepMs(100);
        EnvStop(env);
    }
    bool DatagramReady() override { return mtx->dgram_ready.load() != 0; }
    uint32_t DatagramMax() override { return uint32_t(mtx->dgram_max.load()); }
    bool SendDatagram(const std::vector<uint8_t>& data) override {
        auto* dg = new Dg;
        dg->data = data;
        dg->buf = {uint32_t(dg->data.size()), dg->data.data()};
        if (QUIC_FAILED(g_api->DatagramSend(mtx->conn, &dg->buf, 1, QUIC_SEND_FLAG_NONE, dg))) {
            delete dg;
            return false;
        }
        return true;
    }
    uint64_t DatagramsLostByLibrary() override { return mtx->dgram_lost.load(); }

    void SocketProof() override {
        QUIC_ADDR local{}, remote{};
        uint32_t llen = sizeof(local), rlen = sizeof(remote);
        const bool got_local = QUIC_SUCCEEDED(g_api->GetParam(mtx->conn, QUIC_PARAM_CONN_LOCAL_ADDRESS, &llen, &local));
        HQUIC server_conn = nullptr;
        {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            server_conn = mrx->conn;
        }
        const bool got_remote = server_conn != nullptr && QUIC_SUCCEEDED(g_api->GetParam(server_conn, QUIC_PARAM_CONN_REMOTE_ADDRESS, &rlen, &remote));
        const uint16_t local_port = ntohs(local.Ipv4.sin_port), observed_port = ntohs(remote.Ipv4.sin_port);
        int bind_errno = 0, probe_ok = 0, received_on_ours = 0;
        const int replies = 200;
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
               "own_socket_api=none server_sees_client_address_natively=%d same_port_second_socket_bind_errno=%d probe_sent_from_quic_port=%d replies_reaching_our_socket=%d/%d",
               int(reflexive), bind_errno, probe_ok, received_on_ours, replies);
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::string tests = "sched,overtake,reset,datagram,resume,socket";
    g_lib = "msquic";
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
    RunTests(tests, [](uint16_t uni, bool datagram, uint64_t cap) { return std::unique_ptr<Rig>(new MqRig(uni, datagram, cap)); });
    std::_Exit(g_fail == 0 ? 0 : 1);
}
