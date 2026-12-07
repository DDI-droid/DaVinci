#pragma once
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <netinet/in.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

// Stamps are CLOCK_MONOTONIC: WSL2's wall clock gets stepped; cross-host offset and drift come from clk probes.
inline int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

inline int64_t mono_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

inline void sleep_until_mono(int64_t t) {
  timespec ts{time_t(t / 1000000000), long(t % 1000000000)};
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

constexpr int kFps = 60;
constexpr int64_t kFrameNs = 16666667;

inline double unit(uint64_t& x) {
  uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return double((z ^ (z >> 31)) >> 11) / 9007199254740992.0;
}

// 1080p60 low-latency H264 shape: P ~55 KB +-20%, IDR-sized frame every 120 frames ~250 KB (same splitmix64 stream in Go).
inline std::vector<uint32_t> frame_sizes(int n) {
  uint64_t x = 1;
  std::vector<uint32_t> s(n);
  for (int i = 0; i < n; i++) {
    double u = unit(x);
    s[i] = i % 120 == 0 ? uint32_t(250000 * (0.95 + 0.1 * u)) : uint32_t(55000 * (0.8 + 0.4 * u));
  }
  return s;
}

// Annex-B access unit carrying the frame id in 4 zero-free bytes so no start code is emulated.
inline void fill_h264(std::vector<uint8_t>& buf, uint32_t id, uint32_t size) {
  buf.assign(size, 0xAA);
  buf[0] = 0, buf[1] = 0, buf[2] = 0, buf[3] = 1, buf[4] = 0x41;
  for (int k = 0; k < 4; k++) buf[5 + k] = 0x80 | ((id >> (21 - 7 * k)) & 0x7F);
}

inline uint32_t decode_id(const uint8_t* p) {
  uint32_t id = 0;
  for (int k = 0; k < 4; k++) id = (id << 7) | (p[k] & 0x7F);
  return id;
}

// Frame id from an H264 RTP payload: FU-A start fragment or single NAL, else none.
inline uint32_t rtp_frame_id(const uint8_t* p, size_t n) {
  if (n >= 6 && (p[0] & 0x1F) == 28 && (p[1] & 0x80)) return decode_id(p + 2);
  if (n >= 5 && (p[0] & 0x1F) >= 1 && (p[0] & 0x1F) <= 23) return decode_id(p + 1);
  return 0xFFFFFFFF;
}

struct Rec { int64_t t; uint32_t a, b, c, d; };
struct SendRec { int64_t before, after; uint32_t size; };

inline void write_recs(const char* path, const std::vector<Rec>& r) {
  FILE* f = fopen(path, "wb");
  fwrite(r.data(), sizeof(Rec), r.size(), f);
  fclose(f);
}

inline void write_send_log(const char* path, const std::vector<SendRec>& s, int n) {
  FILE* f = fopen(path, "w");
  fprintf(f, "frame_id,before_ns,after_ns,size\n");
  for (int i = 0; i < n; i++) fprintf(f, "%d,%lld,%lld,%u\n", i, (long long)s[i].before, (long long)s[i].after, s[i].size);
  fclose(f);
}

inline sockaddr_in addr_of(const char* ip, int port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, ip, &a.sin_addr);
  return a;
}

inline void set_timeout(int fd, int ms) {
  timeval tv{ms / 1000, (ms % 1000) * 1000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

inline void max_rcvbuf(int fd) {
  for (int sz = 8 << 20; sz >= 64 << 10; sz /= 2)
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz) == 0) break;
  int got = 0;
  socklen_t l = sizeof got;
  getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &l);
  fprintf(stderr, "rcvbuf=%d\n", got);
}
