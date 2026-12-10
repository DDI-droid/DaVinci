#include "davinci/packed.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

#include "davinci/bytes.hpp"

namespace dv::packed {

namespace {

// Quantized values stay within this many steps of zero, so a residual fits 48 bits.
constexpr double kLimit = double(int64_t(1) << 46);
constexpr uint32_t kMaxWidth = 56;
constexpr uint8_t kOrderOne = 0x80, kWidthMask = 0x7F;
constexpr uint32_t kLaneShift = 4, kCountMask = 15;
constexpr size_t kHeader = 5;
// A varint: 7 bits a byte, the top bit set while more follow.
constexpr uint32_t kVarBits = 7;
constexpr uint8_t kVarMore = 0x80;
constexpr uint32_t kByteBits = 8;

uint64_t zig(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
int64_t unzig(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }
int64_t plus(int64_t a, int64_t b) { return int64_t(uint64_t(a) + uint64_t(b)); }

bool has(const State& s, uint32_t f) { return s.fields & (1u << f); }

float step_of(const Schema& schema, const State& s, uint32_t f) { return schema.fields[f].step > 0 ? schema.fields[f].step : s.step; }

bool quantize(float v, float step, int64_t& q) {
    double x = std::round(double(v) / double(step));
    if (!std::isfinite(x) || std::fabs(x) > kLimit) return false;
    q = int64_t(x);
    return true;
}

float value(int64_t q, float step) { return float(double(q) * double(step)); }

float field_at(const std::byte* record, const Field& f) {
    float v;
    std::memcpy(&v, record + f.offset, sizeof(v));
    return v;
}

void put(std::vector<std::byte>& out, uint8_t b) { out.push_back(std::byte(b)); }

void put_var(std::vector<std::byte>& out, uint64_t v) {
    for (; v >= kVarMore; v >>= kVarBits) put(out, uint8_t(v) | kVarMore);
    put(out, uint8_t(v));
}

void put_bits(std::vector<std::byte>& out, const uint64_t* v, size_t n, uint32_t width) {
    uint64_t acc = 0;
    uint32_t have = 0;
    for (size_t i = 0; i < n; ++i) {
        acc |= v[i] << have;
        for (have += width; have >= kByteBits; have -= kByteBits, acc >>= kByteBits) put(out, uint8_t(acc));
    }
    if (have) put(out, uint8_t(acc));
}

bool get_bits(Reader& r, uint64_t* v, size_t n, uint32_t width) {
    const std::byte* p = r.raw((n * width + kByteBits - 1) / kByteBits);
    if (!p) return false;
    uint64_t acc = 0, mask = (uint64_t(1) << width) - 1;
    uint32_t have = 0;
    for (size_t i = 0; i < n; ++i) {
        for (; have < width; have += kByteBits) acc |= uint64_t(uint8_t(*p++)) << have;
        v[i] = acc & mask;
        acc >>= width;
        have -= width;
    }
    return true;
}

int64_t predict(const int64_t* seq, uint32_t j, int order) {
    if (order == 2 && j >= 2) return int64_t(2 * uint64_t(seq[j - 1]) - uint64_t(seq[j - 2]));
    return seq[j - 1];
}

// One field's run of a lane: the values already in the lane (at most two), then this block's.
struct Run {
    int64_t seq[2 + kBlock];
    uint32_t held, end;

    Run(const int64_t (&last)[2], uint64_t count, uint32_t m) : held(uint32_t(std::min<uint64_t>(count, 2))), end(held + m) {
        if (held == 2) seq[0] = last[1];
        if (held) seq[held - 1] = last[0];
    }
    // A lane's first value is written whole, from the record before it; the rest as packed residuals.
    uint32_t packed_from() const { return held ? held : 1; }
    void keep(int64_t (&last)[2], int64_t& prev) const {
        last[0] = seq[end - 1];
        last[1] = end >= 2 ? seq[end - 2] : 0;
        prev = seq[end - 1];
    }
};

uint32_t residuals(const Run& run, int order, uint64_t* out) {
    uint64_t all = 0;
    for (uint32_t j = run.packed_from(); j < run.end; ++j) {
        out[j - run.packed_from()] = zig(run.seq[j] - predict(run.seq, j, order));
        all |= out[j - run.packed_from()];
    }
    return uint32_t(std::bit_width(all));
}

void put_field(std::vector<std::byte>& out, const Run& run, int64_t prev) {
    if (!run.held) put_var(out, zig(run.seq[0] - prev));
    uint32_t n = run.end - run.packed_from();
    if (!n) return;
    uint64_t r2[kBlock], r1[kBlock];
    uint32_t w2 = residuals(run, 2, r2), w1 = residuals(run, 1, r1);
    bool first = w1 < w2;
    uint32_t width = first ? w1 : w2;
    put(out, uint8_t(width | (first ? kOrderOne : 0)));
    put_bits(out, first ? r1 : r2, n, width);
}

bool get_field(Reader& r, Run& run, int64_t prev) {
    if (!run.held) run.seq[0] = plus(prev, unzig(r.var()));
    uint32_t n = run.end - run.packed_from();
    if (!n) return !r.failed();
    uint8_t h = r.u8();
    uint32_t width = h & kWidthMask;
    uint64_t res[kBlock];
    if (r.failed() || width > kMaxWidth || !get_bits(r, res, n, width)) return false;
    int order = h & kOrderOne ? 1 : 2;
    for (uint32_t j = run.packed_from(); j < run.end; ++j) run.seq[j] = plus(predict(run.seq, j, order), unzig(res[j - run.packed_from()]));
    return true;
}

bool put_block(std::vector<std::byte>& out, State& s, const Schema& schema, uint32_t lane, const std::byte* records, uint32_t m) {
    put(out, uint8_t(lane << kLaneShift | (m - 1)));
    Lane& ln = s.lanes[lane];
    for (uint32_t f = 0; f < schema.fields.size(); ++f) {
        if (!has(s, f)) continue;
        Run run(ln.last[f], ln.count, m);
        for (uint32_t i = 0; i < m; ++i)
            if (!quantize(field_at(records + size_t(i) * schema.size, schema.fields[f]), step_of(schema, s, f), run.seq[run.held + i])) return false;
        put_field(out, run, s.prev[f]);
        run.keep(ln.last[f], s.prev[f]);
    }
    ln.count += m;
    return true;
}

bool get_block(Reader& r, State& s, const Schema& schema, const std::function<void(uint32_t, const std::byte*)>& out, size_t& left) {
    uint8_t tag = r.u8();
    uint32_t lane = tag >> kLaneShift, m = (tag & kCountMask) + 1;
    if (r.failed() || lane >= kLanes || m > left) return false;
    left -= m;
    std::vector<std::byte> records(size_t(m) * schema.size);
    for (uint32_t i = 0; i < m; ++i) std::memcpy(records.data() + size_t(i) * schema.size, schema.blank.data(), schema.size);
    Lane& ln = s.lanes[lane];
    for (uint32_t f = 0; f < schema.fields.size(); ++f) {
        if (!has(s, f)) continue;
        Run run(ln.last[f], ln.count, m);
        if (!get_field(r, run, s.prev[f])) return false;
        for (uint32_t i = 0; i < m; ++i) {
            int64_t q = run.seq[run.held + i];
            // Only values the encoder could have written decode.
            if (std::fabs(double(q)) > kLimit) return false;
            float v = value(q, step_of(schema, s, f));
            std::memcpy(records.data() + size_t(i) * schema.size + schema.fields[f].offset, &v, sizeof(v));
        }
        run.keep(ln.last[f], s.prev[f]);
    }
    ln.count += m;
    for (uint32_t i = 0; i < m; ++i) out(lane, records.data() + size_t(i) * schema.size);
    return true;
}

bool valid_header(const State& s, const Schema& schema) {
    uint32_t known = uint32_t(1u << schema.fields.size()) - 1;
    return s.fields && !(s.fields & ~known) && s.step >= kMinStep && s.step <= kMaxStep;
}

} // namespace

void begin(std::vector<std::byte>& out, State& s) {
    s = State{s.fields, {}, std::clamp(s.step, kMinStep, kMaxStep)};
    put(out, s.fields);
    std::byte p[sizeof(float)];
    std::memcpy(p, &s.step, sizeof(float));
    out.insert(out.end(), p, p + sizeof(float));
}

bool append(std::vector<std::byte>& out, State& s, const Schema& schema, uint32_t lane, const void* records, size_t n) {
    if (lane >= kLanes) return false;
    State next = s;
    size_t was = out.size();
    auto* r = static_cast<const std::byte*>(records);
    for (size_t at = 0; at < n; at += kBlock)
        if (!put_block(out, next, schema, lane, r + at * schema.size, uint32_t(std::min<size_t>(kBlock, n - at)))) {
            out.resize(was);
            return false;
        }
    s = next;
    return true;
}

bool unpack(std::span<const std::byte> in, const Schema& schema, const std::function<void(uint32_t, const std::byte*)>& out, State* end, size_t limit) {
    if (in.size() < kHeader || schema.fields.size() > kMaxFields || schema.blank.size() != schema.size) return false;
    Reader r(in.data(), in.size());
    State s;
    s.fields = r.u8();
    s.step = r.get<float>();
    if (!valid_header(s, schema)) return false;
    size_t left = limit;
    while (!r.done())
        if (!get_block(r, s, schema, out, left)) return false;
    if (end) *end = s;
    return true;
}

bool kept(const Schema& schema, const State& s, const void* in, void* out) {
    std::vector<std::byte> record(schema.blank);
    auto* src = static_cast<const std::byte*>(in);
    for (uint32_t f = 0; f < schema.fields.size(); ++f) {
        if (!has(s, f)) continue;
        int64_t q;
        float step = step_of(schema, s, f);
        if (!quantize(field_at(src, schema.fields[f]), step, q)) return false;
        float v = value(q, step);
        std::memcpy(record.data() + schema.fields[f].offset, &v, sizeof(v));
    }
    std::memcpy(out, record.data(), schema.size);
    return true;
}

} // namespace dv::packed
