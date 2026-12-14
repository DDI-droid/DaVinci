// Design-fit proofs on picoquic: the merged LinkSender and Reassembler fed one packet at a time through the prepare-to-send callback.
#include <string_view>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include <picoquic.h>
#include <picoquic_utils.h>
}

#include "fit_common.hpp"

using namespace fit;

namespace {

constexpr uint64_t kNone = UINT64_MAX;
constexpr std::size_t kPack = 1200;
std::string g_cert, g_key;

struct World;

struct PendingUnit {
    std::vector<uint8_t> bytes;
    uint64_t stream = kNone;
    uint32_t data_units = 0, event_units = 0;
    std::vector<RecordId> event_ids;
    bool valid = false;
};

struct PqSender final : SenderCore {
    PqSender(const QueueLimits& q, uint64_t cap_bytes, uint64_t epoch_value) : SenderCore(q, cap_bytes, epoch_value) {}

    picoquic_cnx_t* cnx = nullptr;
    std::unordered_map<uint32_t, uint64_t> slot_stream;
    uint64_t event_stream = kNone;
    PendingUnit cur, held;
    std::size_t cur_off = 0;
    std::vector<uint8_t> progress_acc;
    std::atomic<bool> lost{false};
    std::atomic<uint64_t> dg_lost{0}, dg_acked{0};

    void Pump() override { Kick(); }

    uint64_t NewStream(uint8_t priority) {
        const uint64_t id = picoquic_get_next_local_stream_id(cnx, 1);
        picoquic_mark_active_stream(cnx, id, 1, nullptr);
        picoquic_set_stream_priority(cnx, id, priority);
        ++streams_opened;
        return id;
    }

    bool PickUnit(uint64_t in_transit, PendingUnit& out) {
        for (int guard = 0; guard < 64; ++guard) {
            LaneRooms rooms;
            rooms[kEventLane] = LaneRoom{true, std::size_t(-1)};
            rooms[kDataLane] = LaneRoom{in_transit < cap, std::size_t(-1)};
            SendUnit unit;
            const PickKind kind = ls.pick(rooms, unit);
            if (kind == PickKind::Idle || kind == PickKind::Blocked) return false;
            RecordFragment& f = unit.fragment;
            const bool event = unit.lane == kEventLane;
            if (f.reset) {
                tracks.try_emplace(f.id, Track{unit.slot, 0, f.record_size, f.channel_slot, event});
                ++resets_sent;
                if (!inband_reset) {
                    auto it = slot_stream.find(f.channel_slot);
                    if (it != slot_stream.end()) {
                        picoquic_reset_stream(cnx, it->second, (uint64_t(f.channel_slot) << 40) | f.id);
                        if (cur.stream == it->second) {
                            cur = PendingUnit{};
                            cur_off = 0;
                        }
                        if (held.stream == it->second) held = PendingUnit{};
                        slot_stream.erase(it);
                    } else {
                        ls.marker_delivered(unit.slot, f.id);
                        tracks.erase(f.id);
                        ++marker_acks;
                    }
                    continue;
                }
            }
            bool fresh = false;
            uint64_t stream = kNone;
            if (event) {
                if (event_stream == kNone) {
                    event_stream = NewStream(0);
                    fresh = true;
                }
                stream = event_stream;
            } else {
                auto it = slot_stream.find(f.channel_slot);
                if (it == slot_stream.end()) {
                    stream = NewStream(9);
                    slot_stream[f.channel_slot] = stream;
                    fresh = true;
                } else {
                    stream = it->second;
                }
            }
            if (f.first) tracks[f.id] = Track{unit.slot, 0, f.record_size, f.channel_slot, event};
            const uint32_t len = f.payload ? uint32_t(f.payload->size()) : 0;
            out.bytes.clear();
            if (fresh) Append(out.bytes, Preface{kMagicData, event ? 0u : f.channel_slot, uint8_t(event ? 1 : 0)});
            Append(out.bytes, Frame{f.id, f.record_offset, f.record_size, len, uint8_t((f.first ? 1 : 0) | (f.last ? 2 : 0) | (f.reset ? 4 : 0)), uint8_t(f.traffic), f.channel});
            if (len) {
                const auto* p = reinterpret_cast<const uint8_t*>(f.payload->bytes().data());
                out.bytes.insert(out.bytes.end(), p, p + len);
            }
            out.stream = stream;
            out.data_units = event ? 0 : 1;
            out.event_units = event ? 1 : 0;
            out.event_ids.clear();
            if (event && f.first) out.event_ids.push_back(f.id);
            out.valid = true;
            return true;
        }
        return false;
    }

    void Kick() {
        if (!gate.load() || cnx == nullptr) return;
        picoquic_path_quality_t q;
        std::memset(&q, 0, sizeof(q));
        picoquic_get_default_path_quality(cnx, &q);
        max_outstanding = std::max<uint64_t>(max_outstanding, q.bytes_in_transit);
        if (cur.bytes.empty() && held.valid) {
            cur = std::move(held);
            held = PendingUnit{};
            cur_off = 0;
        }
        for (int guard = 0; guard < 64; ++guard) {
            if (held.valid || cur_off != 0 || cur.bytes.size() >= kPack || cur.data_units > 0) break;
            PendingUnit next;
            if (!PickUnit(q.bytes_in_transit, next)) break;
            if (cur.bytes.empty()) {
                cur = std::move(next);
            } else if (next.stream == cur.stream && cur.bytes.size() + next.bytes.size() <= kPack) {
                cur.bytes.insert(cur.bytes.end(), next.bytes.begin(), next.bytes.end());
                cur.data_units += next.data_units;
                cur.event_units += next.event_units;
                cur.event_ids.insert(cur.event_ids.end(), next.event_ids.begin(), next.event_ids.end());
            } else {
                held = std::move(next);
                break;
            }
        }
        if (!cur.bytes.empty()) picoquic_mark_active_stream(cnx, cur.stream, 1, nullptr);
    }

    int OnPrepare(uint64_t stream, void* ctx, std::size_t length) {
        std::lock_guard<std::recursive_mutex> l(mu);
        if (cur.bytes.empty() || cur.stream != stream) return 0;
        const std::size_t take = std::min(length, cur.bytes.size() - cur_off);
        if (take == 0) return 0;
        const bool done = cur_off + take == cur.bytes.size();
        uint8_t* buf = picoquic_provide_stream_data_buffer(ctx, take, 0, done ? 0 : 1);
        if (buf == nullptr) return -1;
        std::memcpy(buf, cur.bytes.data() + cur_off, take);
        if (cur_off == 0) {
            for (RecordId id : cur.event_ids) NoteEventSent(id);
        }
        cur_off += take;
        bytes_posted += take;
        if (done) {
            units_data += cur.data_units;
            units_event += cur.event_units;
            cur = PendingUnit{};
            cur_off = 0;
        }
        return 0;
    }

    void OpenControl() {
        const uint64_t id = picoquic_get_next_local_stream_id(cnx, 1);
        std::vector<uint8_t> bytes;
        Append(bytes, Preface{kMagicCtrl, 0, 0});
        Append(bytes, epoch);
        picoquic_add_to_stream(cnx, id, bytes.data(), bytes.size(), 0);
        picoquic_set_stream_priority(cnx, id, 0);
    }

    void OnLost() {
        std::lock_guard<std::recursive_mutex> l(mu);
        lost = true;
        gate = false;
        cnx = nullptr;
        slot_stream.clear();
        event_stream = kNone;
        cur = PendingUnit{};
        held = PendingUnit{};
        cur_off = 0;
        progress_acc.clear();
    }
};

struct World {
    picoquic_quic_t *qc = nullptr, *qs = nullptr;
    int fdc = -1, fds = -1;
    sockaddr_in addr_c{}, addr_s{};
    picoquic_cnx_t *cnx_c = nullptr, *cnx_s = nullptr;
    PqSender* tx = nullptr;
    Receiver* rx = nullptr;
    uint64_t progress_stream = kNone;
    bool ready_s = false;
    std::unordered_map<uint64_t, RxStream*> rxs;
    uint64_t stun_seen = 0;

    static int ServerCb(picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* bytes, std::size_t length, picoquic_call_back_event_t ev, void* ctx, void*) {
        auto* w = static_cast<World*>(ctx);
        Receiver* rx = w->rx;
        if (w->cnx_s == nullptr) w->cnx_s = cnx;
        switch (ev) {
        case picoquic_callback_ready: {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            w->ready_s = true;
            w->progress_stream = kNone;
            rx->MaybeResume();
            break;
        }
        case picoquic_callback_stream_data:
        case picoquic_callback_stream_fin: {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            RxStream*& s = w->rxs[stream_id];
            if (s == nullptr) {
                s = new RxStream;
                s->rx = rx;
            }
            s->acc.insert(s->acc.end(), bytes, bytes + length);
            ParseStream(s);
            rx->FlushProgress();
            break;
        }
        case picoquic_callback_stream_reset: {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            OnStreamReset(rx, picoquic_get_remote_stream_error(cnx, stream_id));
            break;
        }
        case picoquic_callback_datagram: {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            rx->OnDatagram(bytes, uint32_t(length));
            break;
        }
        case picoquic_callback_close:
        case picoquic_callback_application_close:
        case picoquic_callback_stateless_reset: {
            std::lock_guard<std::recursive_mutex> l(rx->mu);
            w->cnx_s = nullptr;
            w->ready_s = false;
            w->progress_stream = kNone;
            for (auto& e : w->rxs) delete e.second;
            w->rxs.clear();
            break;
        }
        default:
            break;
        }
        return 0;
    }

    static int ClientCb(picoquic_cnx_t*, uint64_t stream_id, uint8_t* bytes, std::size_t length, picoquic_call_back_event_t ev, void* ctx, void*) {
        auto* w = static_cast<World*>(ctx);
        PqSender* tx = w->tx;
        switch (ev) {
        case picoquic_callback_ready: {
            std::lock_guard<std::recursive_mutex> l(tx->mu);
            tx->OpenControl();
            break;
        }
        case picoquic_callback_stream_data:
        case picoquic_callback_stream_fin:
            if ((stream_id & 3) == 3) {
                tx->progress_acc.insert(tx->progress_acc.end(), bytes, bytes + length);
                tx->FeedProgress(tx->progress_acc);
            }
            break;
        case picoquic_callback_prepare_to_send:
            return tx->OnPrepare(stream_id, bytes, length);
        case picoquic_callback_datagram_acked:
            ++tx->dg_acked;
            break;
        case picoquic_callback_datagram_lost:
            ++tx->dg_lost;
            break;
        case picoquic_callback_close:
        case picoquic_callback_application_close:
        case picoquic_callback_stateless_reset:
            tx->OnLost();
            break;
        default:
            break;
        }
        return 0;
    }

    void SendAll(picoquic_quic_t* q, int fd, bool client) {
        static uint8_t buf[2048];
        for (int i = 0; i < 256; ++i) {
            if (client) {
                std::lock_guard<std::recursive_mutex> l(tx->mu);
                tx->Kick();
            }
            std::size_t len = 0;
            sockaddr_storage to{}, from{};
            int if_index = 0;
            picoquic_connection_id_t log_cid;
            picoquic_cnx_t* last = nullptr;
            const int rc = picoquic_prepare_next_packet(q, picoquic_current_time(), buf, sizeof(buf), &len, &to, &from, &if_index, &log_cid, &last);
            if (rc != 0 || len == 0) break;
            sendto(fd, buf, len, 0, reinterpret_cast<sockaddr*>(&to), to.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
        }
    }

    void Receive(picoquic_quic_t* q, int fd, sockaddr_in& local) {
        static uint8_t buf[2048];
        for (int i = 0; i < 512; ++i) {
            sockaddr_in from{};
            socklen_t flen = sizeof(from);
            const ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen);
            if (n <= 0) break;
            if (n >= 20 && buf[4] == 0x21 && buf[5] == 0x12 && buf[6] == 0xA4 && buf[7] == 0x42) {
                ++stun_seen;
                continue;
            }
            picoquic_incoming_packet(q, buf, std::size_t(n), reinterpret_cast<sockaddr*>(&from), reinterpret_cast<sockaddr*>(&local), 0, 0, picoquic_current_time());
        }
    }

    void Step(int64_t max_us) {
        SendAll(qc, fdc, true);
        SendAll(qs, fds, false);
        const uint64_t now = picoquic_current_time();
        int64_t d = std::min(picoquic_get_next_wake_delay(qc, now, max_us), picoquic_get_next_wake_delay(qs, now, max_us));
        d = std::max<int64_t>(0, std::min(d, max_us));
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fdc, &rf);
        FD_SET(fds, &rf);
        timeval tv{long(d / 1000000), long(d % 1000000)};
        select(std::max(fdc, fds) + 1, &rf, nullptr, nullptr, &tv);
        Receive(qs, fds, addr_s);
        Receive(qc, fdc, addr_c);
    }

    void Run(int ms) {
        const uint64_t end = NowNs() + uint64_t(ms) * 1000000ull;
        do {
            Step(1000);
        } while (NowNs() < end);
    }

    int OpenSocket(sockaddr_in& addr, uint16_t port) {
        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        int one = 1, buf = 4 << 20;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
        addr = sockaddr_in{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return -1;
        socklen_t len = sizeof(addr);
        getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        fcntl(fd, F_SETFL, O_NONBLOCK);
        return fd;
    }

    picoquic_quic_t* MakeQuic(bool server, uint16_t uni, bool datagram) {
        const uint64_t now = picoquic_current_time();
        picoquic_quic_t* q = picoquic_create(8, server ? g_cert.c_str() : nullptr, server ? g_key.c_str() : nullptr, nullptr, "dvft", server ? ServerCb : ClientCb, this, nullptr,
                                             nullptr, nullptr, now, nullptr, nullptr, nullptr, 0);
        if (q == nullptr) return nullptr;
        picoquic_register_all_congestion_control_algorithms();
        picoquic_set_default_congestion_algorithm_by_name(q, "cubic");
        if (!server) picoquic_set_null_verifier(q);
        const picoquic_tp_t* d = picoquic_get_default_tp(q);
        if (d != nullptr) {
            picoquic_tp_t tp;
            std::memcpy(&tp, d, sizeof(tp));
            tp.initial_max_data = 16u << 20;
            tp.initial_max_stream_data_uni = 4u << 20;
            tp.initial_max_streams_uni = uni;
            tp.initial_max_streams_bidi = 0;
            tp.max_idle_timeout = 60000;
            tp.max_datagram_frame_size = datagram ? 1500 : 0;
            picoquic_set_default_tp(q, &tp);
        }
        return q;
    }

    bool Start(uint16_t server_uni, bool datagram) {
        fds = OpenSocket(addr_s, kPort);
        fdc = OpenSocket(addr_c, 0);
        if (fds < 0 || fdc < 0) return false;
        qs = MakeQuic(true, server_uni, datagram);
        qc = MakeQuic(false, 4, datagram);
        return qs != nullptr && qc != nullptr;
    }

    bool Connect() {
        tx->lost = false;
        tx->gate = false;
        cnx_c = picoquic_create_cnx(qc, picoquic_null_connection_id, picoquic_null_connection_id, reinterpret_cast<sockaddr*>(&addr_s), picoquic_current_time(), 0, "localhost", "dvft", 1);
        if (cnx_c == nullptr) return false;
        picoquic_set_callback(cnx_c, ClientCb, this);
        {
            std::lock_guard<std::recursive_mutex> l(tx->mu);
            tx->cnx = cnx_c;
        }
        if (picoquic_start_client_cnx(cnx_c) < 0) return false;
        return WaitUntil([&] { return tx->gate.load(); }, 15000);
    }
};

struct PqRig final : Rig {
    World w;
    PqSender* ptx = nullptr;

    PqRig(uint16_t server_uni, bool datagram, uint64_t cap) {
        rx = new Receiver(MakeLimits());
        tx = ptx = new PqSender(MakeLimits(), cap, RandomEpoch());
        w.rx = rx;
        w.tx = ptx;
        rx->send = [this](std::vector<uint8_t> bytes) {
            if (w.cnx_s == nullptr) return;
            const bool first = w.progress_stream == kNone;
            if (first) w.progress_stream = picoquic_get_next_local_stream_id(w.cnx_s, 1);
            picoquic_add_to_stream(w.cnx_s, w.progress_stream, bytes.data(), bytes.size(), 0);
            if (first) picoquic_set_stream_priority(w.cnx_s, w.progress_stream, 0);
        };
        rx->can_send = [this] { return w.cnx_s != nullptr && w.ready_s; };
        if (!w.Start(server_uni, datagram)) return;
        g_idle = [this](int ms) { w.Run(ms); };
        ok = w.Connect();
    }

    void KillFromReceiver() override {
        if (w.cnx_s != nullptr) picoquic_close(w.cnx_s, 77);
    }
    bool Lost() override { return ptx->lost.load(); }
    bool Reconnect() override { return w.Connect(); }
    void Close() override {
        if (ptx->cnx != nullptr) picoquic_close(ptx->cnx, 0);
        w.Run(300);
        g_idle = nullptr;
        if (w.qc != nullptr) picoquic_free(w.qc);
        if (w.qs != nullptr) picoquic_free(w.qs);
        if (w.fdc >= 0) close(w.fdc);
        if (w.fds >= 0) close(w.fds);
        w.qc = w.qs = nullptr;
        w.fdc = w.fds = -1;
    }
    bool DatagramReady() override { return !ptx->lost.load() && ptx->gate.load(); }
    uint32_t DatagramMax() override { return 1100; }
    uint32_t OversizeBytes() override { return 20000; }
    bool SendDatagram(const std::vector<uint8_t>& data) override {
        if (ptx->cnx == nullptr) return false;
        return picoquic_queue_datagram_frame(ptx->cnx, data.size(), data.data()) == 0;
    }
    uint64_t DatagramsLostByLibrary() override { return ptx->dg_lost.load(); }

    void SocketProof() override {
        int probe_ok = 0;
        uint64_t stun_before = w.stun_seen;
        const int replies = 200;
        const int mock = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in ma{};
        ma.sin_family = AF_INET;
        ma.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(mock, reinterpret_cast<sockaddr*>(&ma), sizeof(ma));
        socklen_t mlen = sizeof(ma);
        getsockname(mock, reinterpret_cast<sockaddr*>(&ma), &mlen);
        const char probe[] = "dv-probe";
        sendto(w.fdc, probe, sizeof(probe), 0, reinterpret_cast<sockaddr*>(&ma), sizeof(ma));
        timeval tv{0, 200000};
        setsockopt(mock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[64];
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        if (recvfrom(mock, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen) > 0) probe_ok = from.sin_port == w.addr_c.sin_port ? 1 : 0;
        uint8_t stun[32] = {0x01, 0x01, 0x00, 0x0c, 0x21, 0x12, 0xA4, 0x42};
        for (int i = 0; i < replies; ++i) sendto(mock, stun, sizeof(stun), 0, reinterpret_cast<sockaddr*>(&w.addr_c), sizeof(w.addr_c));
        w.Run(300);
        const uint64_t seen = w.stun_seen - stun_before;
        sockaddr* peer = nullptr;
        bool reflexive = false;
        if (w.cnx_s != nullptr) {
            picoquic_get_peer_addr(w.cnx_s, &peer);
            reflexive = peer != nullptr && reinterpret_cast<sockaddr_in*>(peer)->sin_port == w.addr_c.sin_port;
        }
        const bool healthy = !ptx->lost.load() && ptx->gate.load();
        close(mock);
        Report("socket", reflexive && probe_ok == 1 && seen * 100 >= uint64_t(replies) * (g_tag == "plain" || g_tag == "rtt20" ? 100 : 90) && healthy,
               "own_socket_api=yes server_sees_client_address_natively=%d probe_sent_from_quic_port=%d stun_style_packets_received_on_quic_port=%llu/%d quic_connection_healthy=%d",
               int(reflexive), probe_ok, (unsigned long long)seen, replies, int(healthy));
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::string tests = "sched,overtake,reset,datagram,resume,socket";
    g_lib = "picoquic";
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
    RunTests(tests, [](uint16_t uni, bool datagram, uint64_t cap) { return std::unique_ptr<Rig>(new PqRig(uni, datagram, cap)); });
    std::_Exit(g_fail == 0 ? 0 : 1);
}
