// Ink experiments.
// (a) Pen sample encodings: bytes per sample, reconstruction error, encode and decode speed.
// (b) Carriers for a stroke being drawn: bytes on the wire per second of drawing, elements created, node journal bytes.
// (c) The built ink: its codec, and live strokes through a real node and two iPads on counted links.
//   bench_ink [--strokes file] [--synthetic 20000] [--speed] [--live 3000]
// A strokes file holds one stroke per line: size duration_ms n x y pressure ... (samples evenly spaced in time).
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/freehand.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;

volatile u64 g_sink;

struct Rng {
    u64 s;
    explicit Rng(u64 seed) : s(seed) {}
    u64 next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ull;
    }
    double unit() { return double(next() >> 11) / double(u64(1) << 53); }
    double normal() {
        double u = std::max(unit(), 1e-12), v = unit();
        return std::sqrt(-2 * std::log(u)) * std::cos(6.283185307179586 * v);
    }
};

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double ns() const { return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count(); }
};

// One pen sample: board points, pressure 0..1, milliseconds from the stroke's start, altitude and azimuth in radians.
constexpr int kFields = 6;
struct Sample {
    float v[kFields];
};
struct Stroke {
    std::vector<Sample> s;
    float size = 4;
};

// ---- Data ----

std::vector<Stroke> load(const std::string& path) {
    std::vector<Stroke> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        Stroke st;
        double dur;
        size_t n;
        if (!(ls >> st.size >> dur >> n) || n < 2) continue;
        for (size_t i = 0; i < n; ++i) {
            Sample s{};
            ls >> s.v[0] >> s.v[1] >> s.v[2];
            s.v[3] = float(dur * double(i) / double(n - 1));
            st.s.push_back(s);
        }
        out.push_back(std::move(st));
    }
    return out;
}

// Handwriting-like strokes at the Pencil's 240 Hz: a bell-shaped speed along a curving path, sensor noise, tilt drift.
std::vector<Stroke> synthesize(size_t count, u64 seed) {
    Rng r(seed);
    std::vector<Stroke> out;
    for (size_t k = 0; k < count; ++k) {
        Stroke st;
        st.size = float(2 + 4 * r.unit());
        double dur = std::clamp(250 * std::exp(0.8 * r.normal()), 30.0, 4000.0);
        size_t n = std::max<size_t>(2, size_t(dur * 0.24));
        double vmax = std::clamp(300 * std::exp(0.5 * r.normal()), 40.0, 1500.0);
        double a1 = 0.04 * r.normal(), a2 = 0.02 * r.normal(), w1 = 2 + 8 * r.unit(), w2 = 10 + 20 * r.unit(), f1 = 6.28 * r.unit(), f2 = 6.28 * r.unit();
        double th = 6.28 * r.unit(), x = 0, y = 0, dt = 1.0 / 240.0, T = double(n) * dt;
        double p0 = 0.15 + 0.3 * r.unit(), alt0 = 0.6 + 0.5 * r.unit(), az0 = 6.28 * r.unit();
        for (size_t i = 0; i < n; ++i) {
            double t = double(i) * dt, u = t / T;
            double v = 20 + vmax * std::pow(std::sin(3.14159 * u), 0.7);
            th += (a1 * std::sin(w1 * t + f1) + a2 * std::sin(w2 * t + f2)) * v * dt;
            x += v * dt * std::cos(th);
            y += v * dt * std::sin(th);
            Sample s;
            s.v[0] = float(x + 0.03 * r.normal());
            s.v[1] = float(y + 0.03 * r.normal());
            s.v[2] = float(std::clamp(p0 * (0.4 + 0.6 * std::sin(3.14159 * std::min(1.0, 1.4 * u))) + 0.005 * r.normal(), 0.0, 1.0));
            s.v[3] = float(1000 * t + 0.02 * r.normal());
            s.v[4] = float(alt0 + 0.08 * std::sin(1.5 * t) + 0.002 * r.normal());
            s.v[5] = float(az0 + 0.15 * std::sin(0.9 * t) + 0.003 * r.normal());
            st.s.push_back(s);
        }
        out.push_back(std::move(st));
    }
    return out;
}

// ---- Byte helpers ----

struct Out {
    std::vector<u8> b;
    void put(const void* p, size_t n) {
        b.insert(b.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
    }
    void var(u64 v) {
        while (v >= 0x80) {
            b.push_back(u8(v) | 0x80);
            v >>= 7;
        }
        b.push_back(u8(v));
    }
};
struct In {
    const u8* p;
    template <class T> T get() {
        T v;
        std::memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return v;
    }
    u64 var() {
        u64 v = 0;
        for (int sh = 0;; sh += 7) {
            u8 c = *p++;
            v |= u64(c & 0x7F) << sh;
            if (!(c & 0x80)) return v;
        }
    }
};
u64 zig(i64 v) { return (u64(v) << 1) ^ u64(v >> 63); }
i64 unzig(u64 v) { return i64(v >> 1) ^ -i64(v & 1); }

u32 bits_for(u64 v) { return v ? 64 - u32(__builtin_clzll(v)) : 0; }

// Writes n values of `w` bits each (w <= 56), packed from the low bit.
void pack(Out& o, const u64* v, size_t n, u32 w) {
    u64 acc = 0;
    u32 have = 0;
    for (size_t i = 0; i < n; ++i) {
        acc |= v[i] << have;
        have += w;
        while (have >= 8) {
            o.b.push_back(u8(acc));
            acc >>= 8;
            have -= 8;
        }
    }
    if (have) o.b.push_back(u8(acc));
}
void unpack(In& in, u64* v, size_t n, u32 w) {
    u64 acc = 0;
    u32 have = 0;
    u64 mask = w == 64 ? ~u64(0) : (u64(1) << w) - 1;
    for (size_t i = 0; i < n; ++i) {
        while (have < w) {
            acc |= u64(*in.p++) << have;
            have += 8;
        }
        v[i] = acc & mask;
        acc = w == 64 ? 0 : acc >> w;
        have -= w;
    }
}

// f32 <-> IEEE half, round to nearest even; enough for tldraw-style deltas.
uint16_t to_half(float f) {
    u32 x;
    std::memcpy(&x, &f, 4);
    u32 sign = (x >> 16) & 0x8000, mant = x & 0x7FFFFF;
    int exp = int((x >> 23) & 0xFF) - 127 + 15;
    if (exp >= 31) return uint16_t(sign | 0x7C00);
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant |= 0x800000;
        u32 shift = u32(14 - exp), half = mant >> shift, rem = mant & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rem > mid || (rem == mid && (half & 1))) ++half;
        return uint16_t(sign | half);
    }
    u32 half = (u32(exp) << 10) | (mant >> 13), rem = mant & 0x1FFF;
    if (rem > 0x1000 || (rem == 0x1000 && (half & 1))) ++half;
    return uint16_t(sign | half);
}
float from_half(uint16_t h) {
    u32 sign = u32(h & 0x8000) << 16, exp = (h >> 10) & 0x1F, mant = h & 0x3FF, x;
    if (!exp) {
        if (!mant) x = sign;
        else {
            int e = -1;
            do {
                ++e;
                mant <<= 1;
            } while (!(mant & 0x400));
            x = sign | (u32(127 - 15 - e) << 23) | ((mant & 0x3FF) << 13);
        }
    } else if (exp == 31) x = sign | 0x7F800000 | (mant << 13);
    else x = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

// ---- Encodings. Every one is field by field: all x, then all y, and so on. ----

struct Quanta {
    float q[kFields] = {1.f / 64, 1.f / 64, 1.f / 1024, 0.01f, 1.f / 2048, 1.f / 2048};
};

enum Enc { kRaw, kHalf, kVar1, kVar2, kPack2, kPackAuto, kRawDeflate, kVar2Deflate, kEncCount };
const char* kEncName[kEncCount] = {"raw f32",
                                   "f32 first + f16 deltas (tldraw)",
                                   "quantized deltas, varint",
                                   "quantized 2nd order, varint",
                                   "quantized 2nd order, bit-packed x16",
                                   "quantized order 1|2 per block, packed",
                                   "raw f32 + deflate",
                                   "quantized 2nd order varint + deflate"};

constexpr size_t kBlock = 16;

// Quantized values of one field, relative to the first sample.
void quantize(const Stroke& st, int f, float q, std::vector<i64>& out) {
    out.resize(st.s.size());
    double o = st.s[0].v[f];
    for (size_t i = 0; i < st.s.size(); ++i) out[i] = i64(std::llround((double(st.s[i].v[f]) - o) / q));
}

i64 predict(const std::vector<i64>& v, size_t i, int order) {
    if (i == 0) return 0;
    if (i == 1 || order == 1) return v[i - 1];
    return 2 * v[i - 1] - v[i - 2];
}

std::vector<u8> deflate(const std::vector<u8>& in) {
    int len = 0;
    unsigned char* z = stbi_zlib_compress(const_cast<unsigned char*>(in.data()), int(in.size()), &len, 8);
    std::vector<u8> out(z, z + len);
    STBIW_FREE(z);
    return out;
}

void encode(Enc e, const Stroke& st, int nf, const Quanta& qs, Out& o) {
    size_t n = st.s.size();
    o.var(n);
    if (e == kRaw || e == kRawDeflate) {
        Out r;
        for (int f = 0; f < nf; ++f)
            for (const Sample& s : st.s) r.put(&s.v[f], 4);
        if (e == kRawDeflate) r.b = deflate(r.b);
        o.put(r.b.data(), r.b.size());
        return;
    }
    if (e == kHalf) {
        for (int f = 0; f < nf; ++f) {
            float rec = st.s[0].v[f];
            o.put(&rec, 4);
            for (size_t i = 1; i < n; ++i) {
                uint16_t h = to_half(st.s[i].v[f] - rec);
                rec += from_half(h);
                o.put(&h, 2);
            }
        }
        return;
    }
    for (int f = 0; f < nf; ++f) o.put(&st.s[0].v[f], 4);
    std::vector<i64> q;
    std::vector<u64> z(n);
    Out body;
    for (int f = 0; f < nf; ++f) {
        quantize(st, f, qs.q[f], q);
        if (e == kVar1 || e == kVar2 || e == kVar2Deflate) {
            for (size_t i = 1; i < n; ++i) body.var(zig(q[i] - predict(q, i, e == kVar1 ? 1 : 2)));
            continue;
        }
        for (size_t at = 1; at < n; at += kBlock) {
            size_t m = std::min(kBlock, n - at);
            int best_order = 2;
            u32 best_w = 99;
            for (int order : {2, 1}) {
                if (e == kPack2 && order == 1) continue;
                u64 all = 0;
                for (size_t i = 0; i < m; ++i) all |= zig(q[at + i] - predict(q, at + i, order));
                if (bits_for(all) < best_w) best_w = bits_for(all), best_order = order;
            }
            for (size_t i = 0; i < m; ++i) z[i] = zig(q[at + i] - predict(q, at + i, best_order));
            body.b.push_back(u8(best_w | (best_order == 1 ? 0x80 : 0)));
            pack(body, z.data(), m, best_w);
        }
    }
    if (e == kVar2Deflate) body.b = deflate(body.b);
    o.put(body.b.data(), body.b.size());
}

// Decodes the quantized and packed encodings (the ones whose decode speed matters) back into samples.
void decode(Enc e, const u8* p, int nf, const Quanta& qs, std::vector<Sample>& out) {
    In in{p};
    size_t n = size_t(in.var());
    out.resize(n);
    if (e == kRaw) {
        for (int f = 0; f < nf; ++f)
            for (size_t i = 0; i < n; ++i) out[i].v[f] = in.get<float>();
        return;
    }
    if (e == kHalf) {
        for (int f = 0; f < nf; ++f) {
            float rec = in.get<float>();
            out[0].v[f] = rec;
            for (size_t i = 1; i < n; ++i) out[i].v[f] = rec += from_half(in.get<uint16_t>());
        }
        return;
    }
    float first[kFields];
    for (int f = 0; f < nf; ++f) first[f] = in.get<float>();
    std::vector<i64> q(n);
    u64 z[kBlock];
    for (int f = 0; f < nf; ++f) {
        q[0] = 0;
        if (e == kVar1 || e == kVar2) {
            for (size_t i = 1; i < n; ++i) q[i] = unzig(in.var()) + predict(q, i, e == kVar1 ? 1 : 2);
        } else {
            for (size_t at = 1; at < n; at += kBlock) {
                size_t m = std::min(kBlock, n - at);
                u8 h = *in.p++;
                int order = h & 0x80 ? 1 : 2;
                unpack(in, z, m, h & 0x7F);
                for (size_t i = 0; i < m; ++i) q[at + i] = unzig(z[i]) + predict(q, at + i, order);
            }
        }
        double o = first[f];
        for (size_t i = 0; i < n; ++i) out[i].v[f] = float(o + double(q[i]) * qs.q[f]);
    }
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

void encodings(const std::vector<Stroke>& strokes, bool speed, const char* label) {
    Quanta qs;
    size_t samples = 0;
    std::vector<double> per;
    for (const Stroke& s : strokes) samples += s.s.size(), per.push_back(double(s.s.size()));
    std::printf("\n== (a) pen sample encodings, %s: %zu strokes, %zu samples, median %.0f per stroke ==\n", label, strokes.size(), samples,
                median(per));
    std::printf("quanta: x,y 1/64 pt, pressure 1/1024, time 0.01 ms, altitude and azimuth 1/2048 rad\n");
    std::printf("%-40s %9s %9s %10s %12s %12s %9s", "bytes per sample", "x,y,p", "x,y,p,t", "+tilt,az", "KB/stroke p50", "GB/1M mean",
                "max err");
    if (speed) std::printf(" %9s %9s", "enc ns", "dec ns");
    std::printf("\n");
    for (int e = 0; e < kEncCount; ++e) {
        double bytes[3] = {};
        std::vector<double> stroke_bytes;
        double max_err = 0;
        int k = 0;
        for (int nf : {3, 4, 6}) {
            Out o;
            for (const Stroke& s : strokes) {
                size_t at = o.b.size();
                encode(Enc(e), s, nf, qs, o);
                if (nf == 4) stroke_bytes.push_back(double(o.b.size() - at));
                if (nf == 6 && e != kRawDeflate && e != kVar2Deflate) {
                    std::vector<Sample> back;
                    decode(Enc(e), o.b.data() + at, nf, qs, back);
                    for (size_t i = 0; i < s.s.size(); ++i)
                        max_err = std::max({max_err, double(std::fabs(back[i].v[0] - s.s[i].v[0])), double(std::fabs(back[i].v[1] - s.s[i].v[1]))});
                }
            }
            bytes[k++] = double(o.b.size()) / double(samples);
        }
        double mean_stroke = 0;
        for (double b : stroke_bytes) mean_stroke += b;
        mean_stroke /= double(stroke_bytes.size());
        std::printf("%-40s %9.2f %9.2f %10.2f %12.2f %12.3f", kEncName[e], bytes[0], bytes[1], bytes[2], median(stroke_bytes) / 1024,
                    mean_stroke * 1e6 / 1e9);
        if (e == kRawDeflate || e == kVar2Deflate) std::printf(" %9s", "-");
        else std::printf(" %9.4f", max_err);
        if (speed && e != kRawDeflate && e != kVar2Deflate) {
            std::vector<double> enc, dec;
            Out o;
            for (int rep = 0; rep < 9; ++rep) {
                o.b.clear();
                Timer t;
                for (const Stroke& s : strokes) encode(Enc(e), s, 4, qs, o);
                enc.push_back(t.ns() / double(samples));
                std::vector<size_t> starts;
                Out o2;
                for (const Stroke& s : strokes) starts.push_back(o2.b.size()), encode(Enc(e), s, 4, qs, o2);
                std::vector<Sample> back;
                Timer d;
                for (size_t at : starts) {
                    decode(Enc(e), o2.b.data() + at, 4, qs, back);
                    g_sink = g_sink + back.size();
                }
                dec.push_back(d.ns() / double(samples));
            }
            std::printf(" %9.1f %9.1f", median(enc), median(dec));
        }
        std::printf("\n");
    }
    std::printf("KB/stroke and GB per million strokes are for x, y, pressure and time; max err is x,y in points.\n");
    std::printf("%-40s", "packed, by x,y quantum (x,y,p,t)");
    for (float q : {1.f / 16, 1.f / 64, 1.f / 256, 1.f / 1024}) {
        Quanta qq;
        qq.q[0] = qq.q[1] = q;
        Out o;
        for (const Stroke& s : strokes) encode(kPackAuto, s, 4, qq, o);
        std::printf("  1/%.0f pt: %.2f B", 1 / q, double(o.b.size()) / double(samples));
    }
    std::printf("\n");
}

// ---- (b) Carriers for a stroke being drawn ----

// Message sizes from the sync code: frame length 4, kind 1, id 8, type 4, authority number 4, var-length bytes.
size_t var_len(size_t n) { return n < 128 ? 1 : n < 16384 ? 2 : 3; }
size_t msg_set(size_t bytes) { return 4 + 1 + 8 + 4 + 4 + var_len(bytes) + bytes; }
size_t msg_live(size_t bytes) { return 4 + 1 + 8 + 4 + var_len(bytes) + bytes; }
size_t msg_append(size_t bytes) { return 4 + 1 + 8 + 4 + 4 + 4 + var_len(bytes) + bytes; } // + field, offset
size_t msg_create_one(size_t bytes) { return 4 + 1 + 8 + 8 + 4 + 4 + var_len(bytes) + bytes; }
constexpr size_t kDestroy = 4 + 1 + 8, kRemove = 4 + 1 + 8 + 4 + 4, kBlobWant = 4 + 1 + 16;
size_t msg_blob(size_t bytes) { return 4 + 1 + 16 + var_len(bytes) + bytes; }
constexpr size_t kStrokeSize = 64, kChunkSize = 16 + 32 * 8, kTailSize = 16 + 512 * 8, kPlacement = 96;
constexpr size_t kChunkPts = 32, kSealPts = 64;

enum Carrier { kTailChunks, kUsedCount, kAppend, kAppendPacked, kSealed, kCarrierCount };
const char* kCarrierName[kCarrierCount] = {"tail at full size + chunk elements (today)", "tail by used count + chunk elements",
                                           "append op on the stroke + live end", "append op, points quantized + packed",
                                           "sealed outline blocks + live end"};

// Outline points as the packed encoding sends them: 1/64 pt, order 1 or 2 per block of 16.
size_t packed(std::span<const dv::Vec2> pts) {
    if (pts.size() < 2) return pts.size() * 8;
    Stroke st;
    for (const dv::Vec2& p : pts) {
        Sample s{};
        s.v[0] = p.x;
        s.v[1] = p.y;
        st.s.push_back(s);
    }
    Out o;
    encode(kPackAuto, st, 2, Quanta{}, o);
    return o.b.size();
}

struct Tally {
    double wire = 0, journal = 0, elements = 0, seconds = 0, live_msgs = 0;
    std::vector<double> per_stroke;
};

void carriers(const std::vector<Stroke>& strokes, const char* label) {
    Tally t[kCarrierCount];
    double placement = 0;
    size_t mismatched = 0, outline_pts = 0, sample_pts = 0;
    constexpr double kStep = 1000.0 / 120, kLive = 1000.0 / 60;
    for (const Stroke& st : strokes) {
        dv::freehand::Options o;
        o.size = st.size;
        dv::freehand::Live live(o);
        std::vector<dv::Vec3> pts;
        size_t settled_sent[2] = {0, 0}, chunks[2] = {0, 0}, unsealed_from[2] = {0, 0};
        double before[kCarrierCount];
        for (int c = 0; c < kCarrierCount; ++c) before[c] = t[c].wire;
        double end_ms = st.s.back().v[3], next_live = 0;
        size_t fed = 0;
        bool tail_dirty = false;
        for (double now = 0; fed < st.s.size(); now += kStep) {
            while (fed < st.s.size() && st.s[fed].v[3] <= now) {
                pts.push_back({st.s[fed].v[0], st.s[fed].v[1], st.s[fed].v[2]});
                ++fed;
            }
            if (fed == st.s.size()) break;
            if (pts.empty()) continue;
            live.frame(pts);
            std::span<const dv::Vec2> side[2] = {live.settled_left(), live.settled_right()};
            size_t nlive = live.live().size();
            for (int s = 0; s < 2; ++s) {
                // Today: a chunk element per 32 settled points per side, created in the step it fills.
                while (side[s].size() >= (chunks[s] + 1) * kChunkPts) {
                    ++chunks[s];
                    for (int c : {kTailChunks, kUsedCount}) {
                        t[c].wire += double(msg_create_one(kChunkSize));
                        t[c].journal += double(msg_create_one(kChunkSize));
                        t[c].elements += 1;
                    }
                }
                size_t fresh = side[s].size() - settled_sent[s];
                if (fresh) {
                    t[kAppend].wire += double(msg_append(fresh * 8));
                    t[kAppend].journal += double(msg_append(fresh * 8));
                    size_t q = msg_append(packed(side[s].subspan(settled_sent[s])));
                    t[kAppendPacked].wire += double(q);
                    t[kAppendPacked].journal += double(q);
                    settled_sent[s] = side[s].size();
                }
                while (side[s].size() - unsealed_from[s] >= kSealPts) {
                    t[kSealed].wire += double(msg_blob(kSealPts * 8) + msg_append(16));
                    t[kSealed].journal += double(msg_blob(kSealPts * 8) + msg_append(16));
                    unsealed_from[s] += kSealPts;
                }
            }
            tail_dirty = true;
            placement += double(msg_set(kPlacement));
            if (now >= next_live && tail_dirty) {
                next_live = now + kLive;
                tail_dirty = false;
                size_t rest = side[0].size() - chunks[0] * kChunkPts + side[1].size() - chunks[1] * kChunkPts;
                t[kTailChunks].wire += double(msg_live(kTailSize));
                t[kUsedCount].wire += double(msg_live(16 + (rest + nlive) * 8));
                t[kAppend].wire += double(msg_live(16 + nlive * 8));
                t[kAppendPacked].wire += double(msg_live(16 + packed(live.live())));
                size_t unsealed = side[0].size() - unsealed_from[0] + side[1].size() - unsealed_from[1];
                t[kSealed].wire += double(msg_live(16 + (unsealed + nlive) * 8));
                for (auto& x : t) x.live_msgs += 1;
            }
        }
        // Finish: the stroke's outline is final; the live state goes away.
        dv::freehand::Options fo = o;
        fo.last = true;
        std::vector<dv::Vec3> all;
        for (const Sample& s : st.s) all.push_back({s.v[0], s.v[1], s.v[2]});
        live.frame(all);
        std::vector<dv::Vec2> poly = dv::freehand::outline(all, fo);
        std::span<const dv::Vec2> sl = live.settled_left();
        bool prefix = poly.size() >= sl.size() && std::equal(sl.begin(), sl.end(), poly.begin(),
                                                             [](const dv::Vec2& a, const dv::Vec2& b) { return a.x == b.x && a.y == b.y; });
        mismatched += !prefix;
        size_t settled_now = settled_sent[0] + settled_sent[1];
        outline_pts += poly.size();
        sample_pts += st.s.size();
        size_t common = kRemove * 2 + msg_set(kStrokeSize);
        for (int c : {kTailChunks, kUsedCount}) {
            size_t made = chunks[0] + chunks[1];
            t[c].wire += double(common + made * kDestroy + kBlobWant + msg_blob(poly.size() * 8));
            t[c].journal += double(common + made * kDestroy + msg_blob(poly.size() * 8));
        }
        size_t rest = prefix ? poly.size() - std::min(poly.size(), settled_now) : poly.size();
        t[kAppend].wire += double(common + msg_append(rest * 8));
        t[kAppend].journal += double(common + msg_append(rest * 8));
        size_t rest_packed = msg_append(packed(std::span<const dv::Vec2>(poly).last(rest)));
        t[kAppendPacked].wire += double(common + rest_packed);
        t[kAppendPacked].journal += double(common + rest_packed);
        size_t unsealed = poly.size() - std::min(poly.size(), unsealed_from[0] + unsealed_from[1]);
        size_t blocks = (unsealed + kSealPts - 1) / kSealPts;
        t[kSealed].wire += double(common + msg_blob(unsealed * 8) + blocks * msg_append(16));
        t[kSealed].journal += double(common + msg_blob(unsealed * 8) + blocks * msg_append(16));
        for (int c = 0; c < kCarrierCount; ++c) {
            t[c].seconds += end_ms / 1000;
            t[c].per_stroke.push_back(t[c].wire - before[c]);
        }
    }
    std::printf("\n== (b) live stroke carriers, %s: %zu strokes, %.1f outline points per pen sample ==\n", label, strokes.size(),
                double(outline_pts) / double(sample_pts));
    std::printf("steps at 120 Hz, live sync at 60 Hz, one viewer\n");
    std::printf("%-46s %14s %14s %14s %16s\n", "carrier", "wire KB/s", "wire KB/stroke", "elements/stroke", "journal KB/stroke");
    for (int c = 0; c < kCarrierCount; ++c)
        std::printf("%-46s %14.1f %14.2f %14.2f %16.2f\n", kCarrierName[c], t[c].wire / t[c].seconds / 1024, median(t[c].per_stroke) / 1024,
                    t[c].elements / double(strokes.size()), t[c].journal / double(strokes.size()) / 1024);
    std::printf("plus, for every carrier, the growing bounds: %.2f KB/stroke on the wire and in the journal (a Placement set per step)\n",
                placement / double(strokes.size()) / 1024);
    std::printf("strokes whose finished outline does not start with the settled points: %zu of %zu\n", mismatched, strokes.size());
}

// Outlines are the render data every viewer holds; the same encodings on their points.
void outline_sizes(const std::vector<Stroke>& strokes, const char* label) {
    std::vector<Stroke> outlines;
    size_t pts = 0;
    for (const Stroke& st : strokes) {
        dv::freehand::Options o;
        o.size = st.size;
        o.last = true;
        std::vector<dv::Vec3> all;
        for (const Sample& s : st.s) all.push_back({s.v[0], s.v[1], s.v[2]});
        Stroke ol;
        for (const dv::Vec2& p : dv::freehand::outline(all, o)) {
            Sample s{};
            s.v[0] = p.x;
            s.v[1] = p.y;
            ol.s.push_back(s);
        }
        if (ol.s.size() < 2) continue;
        pts += ol.s.size();
        outlines.push_back(std::move(ol));
    }
    Quanta qs;
    std::printf("\n== outline points, %s: %zu outlines, %zu points ==\n", label, outlines.size(), pts);
    for (int e : {kRaw, kHalf, kVar2, kPackAuto, kRawDeflate}) {
        Out o;
        for (const Stroke& s : outlines) encode(Enc(e), s, 2, qs, o);
        std::printf("%-40s %8.2f B/point %10.3f GB per 1M strokes\n", kEncName[e], double(o.b.size()) / double(pts),
                    double(o.b.size()) / double(outlines.size()) * 1e6 / 1e9);
    }
}

// ---- (c) The built ink ----

namespace pk = dv::packed;

std::vector<dv::ink::Sample> pen_samples(const Stroke& st) {
    std::vector<dv::ink::Sample> out;
    for (const Sample& s : st.s) out.push_back({s.v[0], s.v[1], s.v[2], s.v[3], s.v[4], s.v[5]});
    return out;
}

template <class T> std::vector<std::byte> packed_stream(const pk::Schema& schema, uint8_t fields, uint32_t lane, std::span<const T> records) {
    pk::State s;
    s.fields = fields;
    s.step = dv::ink::position_step(1);
    std::vector<std::byte> out;
    pk::begin(out, s);
    pk::append(out, s, schema, lane, records);
    return out;
}

std::vector<std::byte> pen_stream(uint8_t fields, std::span<const dv::ink::Sample> s) { return packed_stream(dv::ink::sample_schema(), fields, 0, s); }

// Bytes per sample and per outline point through dv::packed with ink's schemas, as the library stores and sends them.
void built_codec(const std::vector<Stroke>& strokes, bool speed, const char* label) {
    size_t samples = 0, pen = 0, tilted = 0, points = 0, outline = 0;
    double max_err = 0;
    std::vector<std::vector<dv::ink::Sample>> all;
    for (const Stroke& st : strokes) {
        std::vector<dv::ink::Sample> s = pen_samples(st);
        std::vector<std::byte> bytes = pen_stream(dv::ink::kPenFields, s);
        std::vector<dv::ink::Sample> back[pk::kLanes];
        pk::unpack(bytes, dv::ink::sample_schema(), back);
        for (size_t i = 0; i < s.size() && i < back[0].size(); ++i)
            max_err = std::max({max_err, double(std::fabs(back[0][i].x - s[i].x)), double(std::fabs(back[0][i].y - s[i].y))});
        samples += s.size();
        pen += bytes.size();
        tilted += pen_stream(dv::ink::kPenFields | dv::ink::kAltitude | dv::ink::kAzimuth, s).size();
        dv::freehand::Options o;
        o.size = st.size;
        o.last = true;
        std::vector<dv::Vec3> xyz;
        for (const Sample& p : st.s) xyz.push_back({p.v[0], p.v[1], p.v[2]});
        std::vector<dv::Vec2> poly = dv::freehand::outline(xyz, o);
        points += poly.size();
        outline += packed_stream(dv::ink::point_schema(), dv::ink::kPointFields, 2, std::span<const dv::Vec2>(poly)).size();
        if (speed) all.push_back(std::move(s));
    }
    std::printf("\n== (c1) the built codec (dv::packed, ink's schemas), %s: %zu strokes, %zu samples ==\n", label, strokes.size(), samples);
    std::printf("B/sample x,y,p,t %.2f   + tilt, azimuth %.2f   B/outline point %.2f   GB per 1M strokes (x,y,p,t) %.3f   max x,y err %.4f pt\n",
                double(pen) / double(samples), double(tilted) / double(samples), double(outline) / double(points),
                double(pen) / double(strokes.size()) * 1e6 / 1e9, max_err);
    if (!speed) return;
    std::vector<double> enc, dec;
    for (int rep = 0; rep < 9; ++rep) {
        std::vector<std::vector<std::byte>> out;
        Timer t;
        for (const auto& s : all) out.push_back(pen_stream(dv::ink::kPenFields, s));
        enc.push_back(t.ns() / double(samples));
        std::vector<dv::ink::Sample> back[pk::kLanes];
        Timer d;
        for (const auto& b : out) {
            pk::unpack(b, dv::ink::sample_schema(), back);
            g_sink = g_sink + back[0].size();
        }
        dec.push_back(d.ns() / double(samples));
    }
    std::printf("encode %.1f ns/sample, decode %.1f ns/sample\n", median(enc), median(dec));
}

// Passes a link's traffic through and counts it: blobs by kind, Set and Live values by component type.
class Tap : public dv::sync::Link {
public:
    Tap(std::unique_ptr<dv::sync::Link> l, std::function<bool(dv::Hash128)> is_samples) : l_(std::move(l)), is_samples_(std::move(is_samples)) {}
    bool send(const std::byte* p, size_t n) override {
        pending_.insert(pending_.end(), p, p + n);
        dv::sync::each_raw_frame(pending_, [&](const std::byte* f, size_t len) { tally(dv::sync::Msg(uint8_t(f[4])), f + 5, len); });
        return l_->send(p, n);
    }
    void recv(std::vector<std::byte>& into) override { l_->recv(into); }
    bool up() const override { return l_->up(); }
    void close() override { l_->close(); }
    int fd() const override { return l_->fd(); }
    void on_arrival(std::function<void()> f) override { l_->on_arrival(std::move(f)); }
    size_t unsent() const override { return l_->unsent(); }

    double total = 0, outline_blobs = 0, outline_data = 0, sample_blobs = 0, live_headers = 0, creates = 0, other = 0;
    std::map<uint32_t, double> by_type;

private:
    void tally(dv::sync::Msg kind, const std::byte* body, size_t len) {
        using dv::sync::Msg;
        total += double(len);
        dv::Reader r(body, len - 5);
        if (kind == Msg::BlobChunk) {
            dv::Hash128 h{r.u64(), r.u64()};
            bool samples = is_samples_(h);
            (samples ? sample_blobs : outline_blobs) += double(len);
            for (int i = 0; i < 4; ++i) r.u64();
            if (!samples) outline_data += double(r.bytes().second);
        } else if (kind == Msg::Set) {
            r.id();
            by_type[r.u32()] += double(len);
        } else if (kind == Msg::Live) {
            r.u64(), r.u64(), r.id(), r.u32();
            uint32_t n = r.u32();
            size_t start = r.left();
            for (uint32_t i = 0; i < n && !r.failed(); ++i) {
                uint32_t t = r.u32();
                size_t before = r.left() + 4;
                r.raw(size_t(r.var()));
                by_type[t] += double(before - r.left());
            }
            live_headers += double(len - start);
        } else if (kind == Msg::Create) {
            creates += double(len);
        } else {
            other += double(len);
        }
    }
    std::unique_ptr<dv::sync::Link> l_;
    std::function<bool(dv::Hash128)> is_samples_;
    std::vector<std::byte> pending_;
};

struct Counts {
    double total, outline, samples, end, bounds, values, live_headers, creates, other;
};

double file_bytes(const std::string& dir, const char* prefix) {
    double n = 0;
    for (auto& f : std::filesystem::recursive_directory_iterator(dir))
        if (f.is_regular_file() && f.path().filename().string().rfind(prefix, 0) == 0) n += double(f.file_size());
    return n;
}

// Live strokes drawn on one iPad, seen by another, through a node that saves the board.
void built_live(const std::vector<Stroke>& strokes, size_t count, float live_hz, const char* label) {
    using namespace dv;
    sync::Timing timing;
    timing.steps_per_second = 120;
    char tmpl[] = "/tmp/dvinkbench-XXXXXX";
    std::string dir = mkdtemp(tmpl);
    constexpr size_t kReserve = size_t(4) << 30;
    auto node = World::create(0, kReserve);
    board::Library node_lib(*node);
    Id root = node_lib.open();
    node->set(root, StepRate{120});
    save::Config cfg;
    cfg.snapshot_every = uint64_t(1) << 40;
    std::unique_ptr<save::Saver> saver = std::make_unique<save::Saver>(*node, dir, 1, cfg);
    sync::Server server(*node, 1, timing);
    std::unordered_set<Hash128, Hash128Hash> sample_hashes;
    auto is_samples = [&](Hash128 h) { return sample_hashes.count(h) != 0; };
    struct Pad {
        std::unique_ptr<World> w;
        std::unique_ptr<sync::Client> c;
        std::unique_ptr<board::Library> lib;
        Tap *down = nullptr, *up = nullptr;
    } pads[2];
    for (int k = 0; k < 2; ++k) {
        Pad& p = pads[k];
        p.w = World::create(0, kReserve);
        p.c = std::make_unique<sync::Client>(*p.w, uint64_t(100 + k), timing);
        auto [x, y] = sync::loop_pair();
        auto down = std::make_unique<Tap>(std::move(x), is_samples);
        auto up = std::make_unique<Tap>(std::move(y), is_samples);
        p.down = down.get();
        p.up = up.get();
        server.attach(std::move(down));
        p.c->connect(std::move(up));
    }
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node->step();
            for (Pad& p : pads) p.w->step();
        }
    };
    run(6);
    for (Pad& p : pads) {
        p.lib = std::make_unique<board::Library>(*p.w);
        p.lib->open();
    }
    run(6);
    World& a = *pads[0].w;
    World& b = *pads[1].w;
    TypeId t_stroke = node->type<ink::Stroke>(), t_end = node->type<ink::Unsettled>(), t_place = node->type<Placement>();
    auto counts = [&](const Tap& t) {
        auto of = [&](TypeId ty) {
            auto it = t.by_type.find(ty);
            return it == t.by_type.end() ? 0.0 : it->second;
        };
        double typed = 0;
        for (auto& [ty, n] : t.by_type) typed += n;
        double values = of(t_stroke);
        return Counts{t.total, t.outline_blobs, t.sample_blobs, of(t_end), of(t_place), values, t.live_headers, t.creates,
                      t.other + typed - values - of(t_end) - of(t_place)};
    };
    Counts idle0 = counts(*pads[1].down);
    run(600);
    Counts idle1 = counts(*pads[1].down);
    double idle_per_step = (idle1.total - idle0.total) / 600;
    Counts down0 = counts(*pads[1].down), up0 = counts(*pads[0].up);
    double seconds = 0, steps = 0, final_bytes = 0;
    size_t whole_by_extension = 0, drawn = 0;
    for (size_t k = 0; k < count && k < strokes.size(); ++k) {
        const Stroke& st = strokes[k];
        ink::Brush brush;
        brush.size = st.size;
        Id s = ink::begin(a, brush, ink::Pen{}, Placement{}, root);
        if (live_hz > 0) a.set(s, LiveSync{live_hz, 0});
        std::vector<ink::Sample> in = pen_samples(st);
        double data_before = pads[1].down->outline_data;
        size_t fed = 0;
        for (double now = 0; fed < in.size(); now += 1000.0 / 120) {
            size_t from = fed;
            while (fed < in.size() && in[fed].t <= now) ++fed;
            ink::add(a, s, std::span<const ink::Sample>(in).subspan(from, fed - from));
            if (fed == in.size()) ink::end(a, s);
            run(1);
            ++steps;
            if (const ink::Stroke* sm = a.get<ink::Stroke>(s); sm && sm->samples) sample_hashes.insert(sm->samples);
        }
        for (int i = 0; i < 120; ++i) {
            const ink::Stroke* there = b.get<ink::Stroke>(s);
            if (there && there->complete && b.payloads().get(there->outline) && !b.has<ink::Unsettled>(s)) break;
            run(1);
            ++steps;
            if (const ink::Stroke* sm = a.get<ink::Stroke>(s); sm && sm->samples) sample_hashes.insert(sm->samples);
        }
        const ink::Stroke* there = b.get<ink::Stroke>(s);
        const std::vector<std::byte>* whole = there ? b.payloads().get(there->outline) : nullptr;
        if (whole) final_bytes += double(whole->size());
        if (whole && pads[1].down->outline_data - data_before == double(whole->size())) ++whole_by_extension;
        seconds += double(in.back().t) / 1000;
        ++drawn;
    }
    Counts down1 = counts(*pads[1].down), up1 = counts(*pads[0].up);
    saver->flush();
    saver.reset();
    double journal = file_bytes(dir, "journal-"), payload_files = 0;
    size_t files = 0;
    for (auto& f : std::filesystem::directory_iterator(dir + "/payloads")) payload_files += double(f.file_size()), ++files;
    std::filesystem::remove_all(dir);

    std::printf("\n== (c2) the built ink, live strokes through a node and two iPads, %s: %zu strokes, steps 120 Hz, live %s ==\n", label, drawn,
                live_hz > 0 ? (std::to_string(int(live_hz)) + " Hz").c_str() : "library default");
    std::printf("idle traffic to a viewer (step framing, summaries): %.2f KB/s\n", idle_per_step * 120 / 1024);
    auto row = [&](const char* name, const Counts& c0, const Counts& c1, double idle) {
        auto kb = [&](double v0, double v1) { return (v1 - v0) / double(drawn) / 1024; };
        double all = c1.total - c0.total - idle;
        std::printf("%-22s %8.1f KB/s  %6.2f KB/stroke | outline blobs %.2f, sample blobs %.2f, unsettled end %.2f, bounds (Placement) %.2f, "
                    "stroke+samples values %.2f, live headers %.2f, creates %.2f, other %.2f KB/stroke\n",
                    name, all / seconds / 1024, all / double(drawn) / 1024, kb(c0.outline, c1.outline), kb(c0.samples, c1.samples), kb(c0.end, c1.end),
                    kb(c0.bounds, c1.bounds), kb(c0.values, c1.values), kb(c0.live_headers, c1.live_headers), kb(c0.creates, c1.creates),
                    kb(c0.other, c1.other) - idle / double(drawn) / 1024);
        std::printf("%-22s %8.1f KB/s without the bounds\n", "", (all - (c1.bounds - c0.bounds)) / seconds / 1024);
    };
    row("node -> viewer", down0, down1, idle_per_step * steps);
    row("drawing iPad -> node", up0, up1, 0);
    std::printf("viewer received exactly the finished outline's bytes, every version as an extension: %zu of %zu strokes; finished outline %.3f KB/stroke\n",
                whole_by_extension, drawn, final_bytes / double(drawn) / 1024);
    std::printf("node disk: journal %.2f KB/stroke; payload files %.2f KB/stroke in %.1f files/stroke (every version kept until history is collected)\n",
                journal / double(drawn) / 1024, payload_files / double(drawn) / 1024, double(files) / double(drawn));
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string file;
    size_t synthetic = 20000, live = 3000;
    bool speed = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--strokes") file = argv[++i];
        else if (a == "--synthetic") synthetic = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--speed") speed = true;
        else if (a == "--live") live = std::strtoull(argv[++i], nullptr, 10);
    }
    if (!file.empty()) {
        std::vector<Stroke> real = load(file);
        std::printf("real strokes from %s (no per-sample time or tilt: time spread evenly, tilt columns are zero)\n", file.c_str());
        encodings(real, false, "real");
        carriers(real, "real");
        outline_sizes(real, "real");
        built_codec(real, false, "real");
    }
    if (synthetic) {
        std::vector<Stroke> syn = synthesize(synthetic, 7);
        encodings(syn, speed, "synthetic 240 Hz");
        carriers(syn, "synthetic 240 Hz");
        outline_sizes(syn, "synthetic 240 Hz");
        built_codec(syn, speed, "synthetic 240 Hz");
        if (live) {
            built_live(syn, live, 60, "synthetic 240 Hz");
            built_live(syn, live, 0, "synthetic 240 Hz");
        }
    }
    return 0;
}
