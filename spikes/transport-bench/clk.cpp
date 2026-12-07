// NTP-style clock offset probe: server echoes receive/send stamps, client keeps the lowest-RTT samples.
#include <algorithm>
#include "common.h"

struct Ping { uint32_t seq, pad; int64_t t0, t1, t2; };

static int serve(const char* ip, int port, int secs) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a = addr_of(ip, port);
  if (bind(fd, (sockaddr*)&a, sizeof a) != 0) return perror("bind"), 1;
  set_timeout(fd, 200);
  int64_t end = mono_ns() + int64_t(secs) * 1000000000;
  while (mono_ns() < end) {
    Ping p;
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    if (recvfrom(fd, &p, sizeof p, 0, (sockaddr*)&from, &fl) != sizeof p) continue;
    p.t1 = now_ns();
    if (p.seq == 0xFFFFFFFF) break;
    p.t2 = now_ns();
    sendto(fd, &p, sizeof p, 0, (sockaddr*)&from, fl);
  }
  return 0;
}

static int ping(const char* ip, int port, int count, int interval_ms, bool quit) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in to = addr_of(ip, port);
  set_timeout(fd, interval_ms);
  struct S { int64_t rtt, off, t3; };
  std::vector<S> s;
  for (int i = 0; i < count; i++) {
    Ping p{uint32_t(i), 0, now_ns(), 0, 0};
    sendto(fd, &p, sizeof p, 0, (sockaddr*)&to, sizeof to);
    int64_t deadline = mono_ns() + int64_t(interval_ms) * 1000000;
    while (mono_ns() < deadline) {
      Ping r;
      if (recv(fd, &r, sizeof r, 0) != sizeof r) break;
      int64_t t3 = now_ns();
      if (r.seq != uint32_t(i)) continue;
      s.push_back({(t3 - r.t0) - (r.t2 - r.t1), ((r.t1 - r.t0) + (r.t2 - t3)) / 2, t3});
      sleep_until_mono(deadline);
      break;
    }
  }
  if (quit) {
    Ping q{0xFFFFFFFF, 0, 0, 0, 0};
    for (int k = 0; k < 3; k++) sendto(fd, &q, sizeof q, 0, (sockaddr*)&to, sizeof to);
  }
  if (s.empty()) return printf("NO_REPLY sent=%d\n", count), 2;
  std::sort(s.begin(), s.end(), [](const S& x, const S& y) { return x.rtt < y.rtt; });
  size_t k = std::max<size_t>(1, s.size() / 20);
  std::vector<int64_t> offs;
  int64_t tm = 0;
  for (size_t i = 0; i < k; i++) offs.push_back(s[i].off), tm += s[i].t3 / int64_t(k);
  std::sort(offs.begin(), offs.end());
  std::vector<int64_t> rtts;
  for (auto& x : s) rtts.push_back(x.rtt);
  std::sort(rtts.begin(), rtts.end());
  printf("t_ns=%lld offset_ns=%lld minrtt_ns=%lld medrtt_ns=%lld p99rtt_ns=%lld replies=%zu sent=%d\n", (long long)tm,
         (long long)offs[offs.size() / 2], (long long)rtts[0], (long long)rtts[rtts.size() / 2],
         (long long)rtts[rtts.size() * 99 / 100], s.size(), count);
  return 0;
}

int main(int argc, char** argv) {
  std::string m = argc > 1 ? argv[1] : "";
  if (m == "serve" && argc == 5) return serve(argv[2], atoi(argv[3]), atoi(argv[4]));
  if (m == "ping" && argc >= 6) return ping(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), argc > 6);
  fprintf(stderr, "clk serve <ip> <port> <secs> | clk ping <ip> <port> <count> <interval_ms> [quit]\n");
  return 1;
}
