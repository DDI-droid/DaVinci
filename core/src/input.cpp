#include "davinci/input.hpp"

#include <cmath>
#include <cstring>
#include <limits>

#include "davinci/framework.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/payloads.hpp"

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
    kSource = 1u << 16,
};
constexpr uint32_t kAllFields = (1u << 17) - 1;
constexpr float kNoPressure = -1;

uint64_t zigzag(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
int64_t unzigzag(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }

// Not a hat's, whose positions are a D-pad's presses.
bool is_axis_move(const Input& in) { return in.kind == Kind::Axis && in.code != hid::usage(hid::kGenericDesktop, hid::kHatSwitch); }

// Hover and axis positions merge; contact samples are never dropped.
bool is_absolute_move(const Input& in) { return is_axis_move(in) || (in.kind == Kind::Pointer && in.phase == Phase::Hover); }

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
    if (in.source != prev.source) m |= kSource;
    return m;
}

bool finite(const Input& in) {
    for (double v : {in.at.x, in.at.y, double(in.screen.x), double(in.screen.y), double(in.delta.x), double(in.delta.y), double(in.pressure),
                     double(in.altitude), double(in.azimuth), double(in.roll)})
        if (!std::isfinite(v)) return false;
    return true;
}

bool valid(const Input& in) {
    return uint8_t(in.kind) < kKindCount && in.source && uint8_t(in.phase) < kPhaseCount && in.text_len <= kTextBytes &&
           !(in.flags & ~kPeerFlags) && finite(in);
}

// A 32-bit field from the wire; false when the peer sent more.
bool narrow(Reader& r, uint32_t& out) {
    uint64_t v = r.var();
    out = uint32_t(v);
    return v <= std::numeric_limits<uint32_t>::max();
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

bool beside(const Input& prev, const Input& next) {
    return is_axis_move(prev) && is_axis_move(next) && prev.source == next.source && prev.code != next.code;
}

uint64_t Stream::push(const Input& in) {
    if (kept_.size() > head_ && kept_.back().seq > sent_ && mergeable(kept_.back(), in)) {
        merge_into(kept_.back(), in);
        return kept_.back().seq;
    }
    kept_.push_back(in);
    kept_.back().seq = next_++;
    return kept_.back().seq;
}

std::span<const Input> Stream::after(uint64_t seq) const {
    uint64_t from = std::max(seq + 1, first());
    if (from > last()) return {};
    return std::span<const Input>(kept_).subspan(head_ + size_t(from - first()));
}

void Stream::ack(uint64_t upto) {
    while (head_ < kept_.size() && kept_[head_].seq <= upto) ++head_;
    if (head_ * 2 >= kept_.size()) {
        kept_.erase(kept_.begin(), kept_.begin() + std::ptrdiff_t(head_));
        head_ = 0;
    }
}

void Stream::welcomed(uint64_t applied) {
    if (welcomed_) return ack(applied);
    welcomed_ = true;
    uint64_t seq = applied;
    for (size_t i = head_; i < kept_.size(); ++i) kept_[i].seq = ++seq;
    next_ = seq + 1;
}

bool Receiver::accept(uint64_t seq, const Input&) {
    if (seq != applied_ + 1) return false;
    applied_ = seq;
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
        if (m & kSource) w.id(in.source);
        prev = in;
    }
}

namespace {

bool decode_run(Reader& r, std::vector<Input>& out) {
    uint64_t n = r.var();
    if (r.failed() || n > r.left()) return false;
    Input prev;
    prev.pressure = kNoPressure;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t m = r.var();
        if (m & ~uint64_t(kAllFields)) return false;
        Input in;
        in.source = prev.source;
        in.kind = Kind(r.u8());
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
        if (m & kPointer) in.pointer = r.var();
        if ((m & kCode) && !narrow(r, in.code)) return false;
        if ((m & kMods) && !narrow(r, in.mods)) return false;
        if (m & kText) {
            auto [p, len] = r.bytes();
            if (len > kTextBytes) return false;
            in.text_len = uint8_t(len);
            if (len) std::memcpy(in.text, p, len);
        }
        if (m & kSource) in.source = r.id();
        if (r.failed() || !valid(in)) return false;
        out.push_back(in);
        prev = in;
    }
    return true;
}

} // namespace

bool decode(Reader& r, std::vector<Input>& out) {
    std::vector<Input> got;
    if (!decode_run(r, got)) return false;
    out.insert(out.end(), got.begin(), got.end());
    return true;
}

std::optional<Source> source_category(World& w, Id source_part) {
    if (!w.has<InputSource>(source_part)) return std::nullopt;
    if (const InputCategory* category = w.get<InputCategory>(source_part)) {
        if (uint8_t(category->category) >= kSourceCount) return std::nullopt;
        return category->category;
    }
    const HidDescription* description = w.get<HidDescription>(source_part);
    if (!description || !description->descriptor) return std::nullopt;
    const PayloadBytes* bytes = w.payloads().held(description->descriptor, w.step_number());
    if (!bytes) return std::nullopt;
    auto descriptor = std::span(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
    return category_from_hid(descriptor);
}

bool deliver(World& w, const Input& in) {
    if (!in.target || !w.alive(in.target)) return false;
    w.emit(in.target, in);
    return true;
}

} // namespace dv::input
