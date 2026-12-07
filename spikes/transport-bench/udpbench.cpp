// Plain UDP video-like stream with app-level fragmentation; receiver logs every packet for offline reassembly.
#include <thread>
#include "common.h"

struct Hdr { uint32_t frame_id; uint16_t idx, count; };
constexpr int kChunk = 1200;
constexpr uint32_t kEnd = 0xFFFFFFFF, kHello = 0xFFFFFFFE;

static int serve(const char* ip, int port, int secs, const char* log) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a = addr_of(ip, port);
  if (bind(fd, (sockaddr*)&a, sizeof a) != 0) return perror("bind"), 1;
  set_timeout(fd, 60000);
  Hdr h;
  sockaddr_in to{};
  socklen_t tl = sizeof to;
  do {
    if (recvfrom(fd, &h, sizeof h, 0, (sockaddr*)&to, &tl) != sizeof h) return fprintf(stderr, "no hello\n"), 1;
  } while (h.frame_id != kHello);
  int n = secs * kFps;
  auto sizes = frame_sizes(n);
  std::vector<SendRec> s(n);
  std::vector<uint8_t> pkt(sizeof(Hdr) + kChunk, 0xAA);
  int64_t t0 = mono_ns() + 100000000;
  for (int i = 0; i < n; i++) {
    sleep_until_mono(t0 + i * kFrameNs);
    uint16_t cnt = uint16_t((sizes[i] + kChunk - 1) / kChunk);
    s[i].size = sizes[i];
    s[i].before = now_ns();
    for (uint16_t k = 0; k < cnt; k++) {
      Hdr f{uint32_t(i), k, cnt};
      memcpy(pkt.data(), &f, sizeof f);
      size_t len = k + 1 < cnt ? kChunk : sizes[i] - size_t(k) * kChunk;
      sendto(fd, pkt.data(), sizeof f + len, 0, (sockaddr*)&to, tl);
    }
    s[i].after = now_ns();
  }
  Hdr e{kEnd, 0, 0};
  for (int k = 0; k < 20; k++) sendto(fd, &e, sizeof e, 0, (sockaddr*)&to, tl), usleep(20000);
  write_send_log(log, s, n);
  return 0;
}

static int client(const char* ip, int port, int secs, const char* log) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  max_rcvbuf(fd);
  set_timeout(fd, 1000);
  sockaddr_in to = addr_of(ip, port);
  Hdr hello{kHello, 0, 0};
  for (int k = 0; k < 3; k++) sendto(fd, &hello, sizeof hello, 0, (sockaddr*)&to, sizeof to), usleep(5000);
  std::vector<Rec> r;
  r.reserve(size_t(secs) * 4000);
  uint8_t buf[2048];
  int64_t end = mono_ns() + int64_t(secs + 15) * 1000000000;
  while (mono_ns() < end) {
    ssize_t len = recv(fd, buf, sizeof buf, 0);
    if (len < ssize_t(sizeof(Hdr))) continue;
    int64_t t = now_ns();
    Hdr h;
    memcpy(&h, buf, sizeof h);
    if (h.frame_id == kEnd) break;
    r.push_back({t, h.frame_id, h.idx, h.count, uint32_t(len)});
  }
  write_recs(log, r);
  fprintf(stderr, "packets=%zu\n", r.size());
  return 0;
}

int main(int argc, char** argv) {
  std::string m = argc > 1 ? argv[1] : "";
  if (m == "send" && argc == 6) return serve(argv[2], atoi(argv[3]), atoi(argv[4]), argv[5]);
  if (m == "recv" && argc == 6) return client(argv[2], atoi(argv[3]), atoi(argv[4]), argv[5]);
  if (m == "loop" && argc == 6) {
    std::thread t([&] { serve("127.0.0.1", atoi(argv[2]), atoi(argv[3]), argv[4]); });
    usleep(200000);
    client("127.0.0.1", atoi(argv[2]), atoi(argv[3]), argv[5]);
    t.join();
    return 0;
  }
  fprintf(stderr, "udpbench send <ip> <port> <secs> <sendlog> | recv <ip> <port> <secs> <recvlog> | loop <port> <secs> <sendlog> <recvlog>\n");
  return 1;
}
