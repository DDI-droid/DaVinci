// libdatachannel video-like stream bench: H264RtpPacketizer sender, receiver logs every RTP packet.
#include <rtc/rtc.hpp>
#include <atomic>
#include <mutex>
#include <thread>
#include "common.h"

static bool io_all(int fd, void* p, size_t n, bool wr) {
  auto* c = static_cast<char*>(p);
  while (n) {
    ssize_t r = wr ? write(fd, c, n) : read(fd, c, n);
    if (r <= 0) return false;
    c += r, n -= size_t(r);
  }
  return true;
}

static void send_msg(int fd, char kind, const std::string& body) {
  std::string b = std::string(1, kind) + body;
  uint32_t n = uint32_t(b.size());
  io_all(fd, &n, 4, true);
  io_all(fd, b.data(), n, true);
}

static std::string recv_msg(int fd) {
  uint32_t n = 0;
  if (!io_all(fd, &n, 4, false)) return "E";
  std::string b(n, 0);
  io_all(fd, b.data(), n, false);
  return b;
}

static bool wait_for(const std::atomic<bool>& f, int ms) {
  for (int i = 0; i < ms / 5 && !f; i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  return f;
}

static std::shared_ptr<rtc::PeerConnection> make_pc(const std::string& ip, int lo, int hi, std::atomic<bool>& gathered,
                                                    std::atomic<bool>& connected) {
  rtc::Configuration c;
  if (!ip.empty()) c.bindAddress = ip;
  if (lo) c.portRangeBegin = uint16_t(lo), c.portRangeEnd = uint16_t(hi);
  auto pc = std::make_shared<rtc::PeerConnection>(c);
  pc->onGatheringStateChange([&](rtc::PeerConnection::GatheringState s) {
    if (s == rtc::PeerConnection::GatheringState::Complete) gathered = true;
  });
  pc->onStateChange([&](rtc::PeerConnection::State s) {
    if (s == rtc::PeerConnection::State::Connected) connected = true;
  });
  return pc;
}

static int sender(int sig, const std::string& ip, int lo, int hi, int secs, const char* log) {
  std::atomic<bool> gathered{false}, connected{false};
  auto pc = make_pc(ip, lo, hi, gathered, connected);
  const rtc::SSRC ssrc = 42;
  rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
  media.addH264Codec(96);
  media.addSSRC(ssrc, "video-send");
  auto track = pc->addTrack(media);
  auto cfg = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "video-send", 96, 90000);
  track->setMediaHandler(std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::LongStartSequence, cfg));
  track->chainMediaHandler(std::make_shared<rtc::RtcpSrReporter>(cfg));
  track->chainMediaHandler(std::make_shared<rtc::RtcpNackResponder>());
  pc->setLocalDescription();
  if (!wait_for(gathered, 10000)) return fprintf(stderr, "gather timeout\n"), 1;
  send_msg(sig, 'O', std::string(*pc->localDescription()));
  std::string a = recv_msg(sig);
  pc->setRemoteDescription(rtc::Description(a.substr(1), "answer"));
  if (!wait_for(connected, 20000)) return fprintf(stderr, "ICE did not connect\n"), 1;
  for (int i = 0; i < 400 && !track->isOpen(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  int n = secs * kFps;
  auto sizes = frame_sizes(n);
  std::vector<SendRec> s(n);
  std::vector<uint8_t> buf;
  int64_t t0 = mono_ns() + 100000000;
  for (int i = 0; i < n; i++) {
    sleep_until_mono(t0 + i * kFrameNs);
    fill_h264(buf, uint32_t(i), sizes[i]);
    s[i].size = sizes[i];
    s[i].before = now_ns();
    track->sendFrame(reinterpret_cast<const rtc::byte*>(buf.data()), buf.size(),
                     rtc::FrameInfo(std::chrono::duration<double>(i / double(kFps))));
    s[i].after = now_ns();
  }
  std::this_thread::sleep_for(std::chrono::seconds(1));
  send_msg(sig, 'E', "");
  write_send_log(log, s, n);
  pc->close();
  return 0;
}

static int receiver(int sig, const std::string& ip, const char* log) {
  std::atomic<bool> gathered{false}, connected{false};
  auto pc = make_pc(ip, 0, 0, gathered, connected);
  std::mutex mu;
  std::vector<Rec> recs;
  recs.reserve(1 << 20);
  std::shared_ptr<rtc::Track> keep;
  pc->onTrack([&](std::shared_ptr<rtc::Track> t) {
    t->setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
    t->onMessage(
        [&](rtc::binary b) {
          int64_t now = now_ns();
          auto* p = reinterpret_cast<const uint8_t*>(b.data());
          size_t n = b.size();
          if (n < 12 || (p[1] >= 192 && p[1] <= 223)) return;
          size_t hl = 12 + 4 * size_t(p[0] & 0x0F);
          if ((p[0] & 0x10) && n >= hl + 4) hl += 4 + 4 * size_t((p[hl + 2] << 8) | p[hl + 3]);
          if (n <= hl) return;
          uint32_t ts = (uint32_t(p[4]) << 24) | (uint32_t(p[5]) << 16) | (uint32_t(p[6]) << 8) | p[7];
          std::lock_guard<std::mutex> l(mu);
          recs.push_back({now, ts, uint32_t((p[2] << 8) | p[3]), uint32_t(p[1] >> 7), rtp_frame_id(p + hl, n - hl)});
        },
        nullptr);
    std::lock_guard<std::mutex> l(mu);
    keep = t;
  });
  std::string o = recv_msg(sig);
  pc->setRemoteDescription(rtc::Description(o.substr(1), "offer"));
  if (!wait_for(gathered, 10000)) return fprintf(stderr, "gather timeout\n"), 1;
  send_msg(sig, 'A', std::string(*pc->localDescription()));
  while (recv_msg(sig)[0] != 'E') {}
  pc->close();
  std::lock_guard<std::mutex> l(mu);
  write_recs(log, recs);
  fprintf(stderr, "packets=%zu\n", recs.size());
  return 0;
}

int main(int argc, char** argv) {
  rtc::InitLogger(rtc::LogLevel::Warning);
  std::string m = argc > 1 ? argv[1] : "";
  int rc = 1;
  if (m == "send" && argc == 8) {
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a = addr_of(argv[2], atoi(argv[3]));
    if (bind(ls, (sockaddr*)&a, sizeof a) != 0 || listen(ls, 1) != 0) return perror("listen"), 1;
    int c = accept(ls, nullptr, nullptr);
    close(ls);
    rc = sender(c, argv[2], atoi(argv[4]), atoi(argv[5]), atoi(argv[6]), argv[7]);
  } else if (m == "recv" && argc == 5) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = addr_of(argv[2], atoi(argv[3]));
    if (connect(c, (sockaddr*)&a, sizeof a) != 0) return perror("connect"), 1;
    rc = receiver(c, "", argv[4]);
  } else if (m == "loop" && argc == 6) {
    int sp[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
    std::thread r([&] { receiver(sp[1], argv[2], argv[5]); });
    rc = sender(sp[0], argv[2], 0, 0, atoi(argv[3]), argv[4]);
    close(sp[0]);
    r.join();
  } else {
    fprintf(stderr, "ldcbench send <ip> <sigport> <udplo> <udphi> <secs> <sendlog> | recv <ip> <sigport> <recvlog> | loop <ip> <secs> <sendlog> <recvlog>\n");
  }
  fflush(nullptr);
  _exit(rc);
}
