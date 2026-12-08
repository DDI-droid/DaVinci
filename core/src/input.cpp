#include "davinci/input.hpp"

#include <cstring>

namespace dv::input {

namespace {

enum Field : uint32_t {
    kSeq = 1u << 0,
    kStep = 1u << 1,
    kTime = 1u << 2,
    kOf = 1u << 3,
    kTarget = 1u << 4,
    kAt = 1u << 5,
    kScreen = 1u << 6,
    kDelta = 1u << 7,
    kPressure = 1u << 8,
    kAltitude = 1u << 9,
    kAzimuth = 1u << 10,
    kRoll = 1u << 11,
    kPointer = 1u << 12,
    kCode = 1u << 13,
    kMods = 1u << 14,
    kText = 1u << 15,
};
constexpr uint32_t kAllFields = (1u << 16) - 1;
constexpr float kNoPressure = -1;

uint64_t zigzag(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
int64_t unzigzag(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }

bool is_absolute_move(const Input& in) {
    if (in.kind == Kind::Axis) return true;
    if (in.kind != Kind::Pointer) return false;
    if (in.phase == Phase::Hover) return true;
    return in.phase == Phase::Move && (in.source == Source::Mouse || in.source == Source::Trackpad);
}

bool is_summed(const Input& in) { return in.kind == Kind::Motion || in.kind == Kind::Scroll; }

void put_vec(Writer& w, Vec2 v) {
    w.put(v.x);
    w.put(v.y);
}

Vec2 get_vec(Reader& r) {
    Vec2 v;
    v.x = r.get<float>();
    v.y = r.get<float>();
    return v;
}

uint32_t present(const Input& in, const Input& prev) {
    uint32_t m = 0;
    if (in.seq != prev.seq) m |= kSeq;
    if (in.step != prev.step) m |= kStep;
    if (in.time_ns != prev.time_ns) m |= kTime;
    if (in.of) m |= kOf;
    if (in.target) m |= kTarget;
    if (in.at.x != 0 || in.at.y != 0) m |= kAt;
    if (in.screen.x != 0 || in.screen.y != 0) m |= kScreen;
    if (in.delta.x != 0 || in.delta.y != 0) m |= kDelta;
    if (in.pressure != kNoPressure) m |= kPressure;
    if (in.altitude != 0) m |= kAltitude;
    if (in.azimuth != 0) m |= kAzimuth;
    if (in.roll != 0) m |= kRoll;
    if (in.pointer) m |= kPointer;
    if (in.code) m |= kCode;
    if (in.mods) m |= kMods;
    if (in.text_len) m |= kText;
    return m;
}

bool valid(const Input& in) {
    return uint8_t(in.kind) < kKindCount && uint8_t(in.source) < kSourceCount && uint8_t(in.phase) < kPhaseCount && in.text_len <= kTextBytes;
}

} // namespace

bool mergeable(const Input& prev, const Input& next) {
    if (prev.kind != next.kind || prev.source != next.source || prev.phase != next.phase || prev.pointer != next.pointer) return false;
    if (prev.target != next.target || ((prev.flags | next.flags) & kEstimated) || prev.code != next.code || prev.mods != next.mods) return false;
    return is_absolute_move(next) || is_summed(next);
}

void merge_into(Input& prev, const Input& next) {
    uint64_t seq = prev.seq;
    Vec2 sum{prev.delta.x + next.delta.x, prev.delta.y + next.delta.y};
    prev = next;
    prev.seq = seq;
    if (is_summed(next)) prev.delta = sum;
}

uint64_t Stream::push(const Input& in) {
    if (!queue_.empty() && mergeable(queue_.back(), in)) {
        merge_into(queue_.back(), in);
        return queue_.back().seq;
    }
    queue_.push_back(in);
    queue_.back().seq = next_++;
    return queue_.back().seq;
}

std::vector<Input> Stream::take() {
    std::vector<Input> out;
    out.swap(queue_);
    return out;
}

bool Receiver::accept(const Input& in) {
    if (in.seq <= applied_) return false;
    applied_ = in.seq;
    return true;
}

void encode(Writer& w, std::span<const Input> records) {
    w.var(records.size());
    Input prev;
    prev.pressure = kNoPressure;
    for (const Input& in : records) {
        uint32_t m = present(in, prev);
        w.var(m);
        w.u8(uint8_t(in.kind));
        w.u8(uint8_t(in.source));
        w.u8(uint8_t(in.phase));
        w.u8(in.flags);
        if (m & kSeq) w.var(zigzag(int64_t(in.seq - prev.seq)));
        if (m & kStep) w.var(zigzag(int64_t(in.step - prev.step)));
        if (m & kTime) w.var(zigzag(int64_t(in.time_ns - prev.time_ns)));
        if (m & kOf) w.var(in.of);
        if (m & kTarget) w.id(in.target);
        if (m & kAt) {
            w.put(in.at.x);
            w.put(in.at.y);
        }
        if (m & kScreen) put_vec(w, in.screen);
        if (m & kDelta) put_vec(w, in.delta);
        if (m & kPressure) w.put(in.pressure);
        if (m & kAltitude) w.put(in.altitude);
        if (m & kAzimuth) w.put(in.azimuth);
        if (m & kRoll) w.put(in.roll);
        if (m & kPointer) w.var(in.pointer);
        if (m & kCode) w.var(in.code);
        if (m & kMods) w.var(in.mods);
        if (m & kText) w.bytes(in.text, in.text_len);
        prev = in;
    }
}

bool decode(Reader& r, std::vector<Input>& out) {
    uint64_t n = r.var();
    if (r.failed() || n > r.left()) return false;
    Input prev;
    prev.pressure = kNoPressure;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t m = r.var();
        if (m & ~uint64_t(kAllFields)) return false;
        Input in;
        in.kind = Kind(r.u8());
        in.source = Source(r.u8());
        in.phase = Phase(r.u8());
        in.flags = r.u8();
        in.seq = m & kSeq ? prev.seq + uint64_t(unzigzag(r.var())) : prev.seq;
        in.step = m & kStep ? prev.step + uint64_t(unzigzag(r.var())) : prev.step;
        in.time_ns = m & kTime ? prev.time_ns + uint64_t(unzigzag(r.var())) : prev.time_ns;
        if (m & kOf) in.of = r.var();
        if (m & kTarget) in.target = r.id();
        if (m & kAt) {
            in.at.x = r.get<double>();
            in.at.y = r.get<double>();
        }
        if (m & kScreen) in.screen = get_vec(r);
        if (m & kDelta) in.delta = get_vec(r);
        if (m & kPressure) in.pressure = r.get<float>();
        if (m & kAltitude) in.altitude = r.get<float>();
        if (m & kAzimuth) in.azimuth = r.get<float>();
        if (m & kRoll) in.roll = r.get<float>();
        if (m & kPointer) in.pointer = uint32_t(r.var());
        if (m & kCode) in.code = uint32_t(r.var());
        if (m & kMods) in.mods = uint32_t(r.var());
        if (m & kText) {
            auto [p, len] = r.bytes();
            if (len > kTextBytes) return false;
            in.text_len = uint8_t(len);
            if (len) std::memcpy(in.text, p, len);
        }
        if (r.failed() || !valid(in)) return false;
        out.push_back(in);
        prev = in;
    }
    return true;
}

bool deliver(World& w, const Input& in) {
    if (!in.target || !w.alive(in.target)) return false;
    w.emit(in.target, in);
    return true;
}

} // namespace dv::input
