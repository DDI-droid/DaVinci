#include "davinci/input.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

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
    kOriginDevice = 1u << 17,
    kOriginSeq = 1u << 18,
};
constexpr uint32_t kAllFields = (1u << 19) - 1;
constexpr float kNoPressure = -1;

uint64_t zigzag(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
int64_t unzigzag(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }

// Hover and axis positions merge; contact samples are never dropped.
bool is_absolute_move(const Input& in) { return in.kind == Kind::Axis || (in.kind == Kind::Pointer && in.phase == Phase::Hover); }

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
    if (in.origin_device != prev.origin_device) m |= kOriginDevice;
    if (in.origin_seq != prev.origin_seq) m |= kOriginSeq;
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

bool valid_record(const Input& in) {
    return uint8_t(in.kind) < kKindCount && in.source && uint8_t(in.phase) < kPhaseCount && in.text_len <= kTextBytes &&
           !(in.flags & ~kPeerFlags) && finite(in);
}

bool input_var(Reader& r, uint64_t& out) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        uint8_t byte = r.u8();
        if (r.failed() || (i == 9 && (byte & 0xfe))) return false;
        value |= uint64_t(byte & 0x7f) << (7 * i);
        if (!(byte & 0x80)) {
            out = value;
            return true;
        }
    }
    return false;
}

// A 16-bit field from the wire; false when the peer sent more.
bool narrow(Reader& r, uint16_t& out) {
    uint64_t v;
    if (!input_var(r, v)) return false;
    out = uint16_t(v);
    return v <= std::numeric_limits<uint16_t>::max();
}

// A 32-bit field from the wire; false when the peer sent more.
bool narrow(Reader& r, uint32_t& out) {
    uint64_t v;
    if (!input_var(r, v)) return false;
    out = uint32_t(v);
    return v <= std::numeric_limits<uint32_t>::max();
}

} // namespace

bool valid(const Input& in) { return valid_record(in); }

bool mergeable(const Input& prev, const Input& next) {
    if (prev.kind != next.kind || prev.source != next.source || prev.phase != next.phase || prev.pointer != next.pointer ||
        prev.origin_device != next.origin_device)
        return false;
    if (prev.target != next.target || ((prev.flags | next.flags) & kEstimated) || prev.code != next.code || prev.mods != next.mods) return false;
    if (is_summed(next) && (!std::isfinite(prev.delta.x + next.delta.x) || !std::isfinite(prev.delta.y + next.delta.y))) return false;
    return is_absolute_move(next) || is_summed(next);
}

void merge_into(Input& prev, const Input& next) {
    uint64_t seq = prev.seq;
    uint64_t origin_seq = next.origin_seq ? next.origin_seq : prev.origin_seq;
    Vec2 sum{prev.delta.x + next.delta.x, prev.delta.y + next.delta.y};
    prev = next;
    prev.seq = seq;
    prev.origin_seq = origin_seq;
    if (is_summed(next)) prev.delta = sum;
}

uint64_t Stream::push(const Input& in) {
    if (kept_.size() > head_ && kept_.back().seq > sent_ && mergeable(kept_.back(), in)) {
        Input next = in;
        if (!next.origin_seq && next.seq) next.origin_seq = next.seq;
        merge_into(kept_.back(), next);
        return kept_.back().seq;
    }
    Input next = in;
    uint64_t seq = next_++;
    if (!next.origin_seq) next.origin_seq = next.seq ? next.seq : seq;
    next.seq = seq;
    kept_.push_back(next);
    return seq;
}

bool Stream::try_push(const Input& in, size_t max_bytes) {
    bool can_merge = kept_.size() > head_ && kept_.back().seq > sent_ && mergeable(kept_.back(), in);
    size_t pending = pending_bytes();
    if (!can_merge && (pending > max_bytes || sizeof(Input) > max_bytes - pending)) return false;
    push(in);
    return true;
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

void Stream::rebase(uint64_t applied) {
    uint64_t seq = applied;
    for (size_t i = head_; i < kept_.size(); ++i) kept_[i].seq = ++seq;
    next_ = seq + 1;
    sent_ = seq;
    welcomed_ = true;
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
        if (m & kOriginDevice) w.var(in.origin_device);
        if (m & kOriginSeq) w.var(in.origin_seq);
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

size_t encode_prefix(Writer& w, std::span<const Input> records, size_t max_bytes) {
    size_t low = 0, high = records.size();
    std::vector<std::byte> best;
    while (low < high) {
        size_t mid = low + (high - low + 1) / 2;
        Writer trial;
        encode(trial, records.first(mid));
        if (trial.size() <= max_bytes) {
            low = mid;
            best = std::move(trial.buf());
        } else {
            high = mid - 1;
        }
    }
    if (!low) return 0;
    w.raw(best.data(), best.size());
    return low;
}

namespace {

bool decode_run(Reader& r, std::vector<Input>& out) {
    uint64_t n;
    if (!input_var(r, n) || n > r.left() / 4 || n > std::numeric_limits<size_t>::max() - out.size()) return false;
    out.reserve(out.size() + size_t(n));
    Input prev;
    prev.pressure = kNoPressure;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t m;
        if (!input_var(r, m) || (m & ~uint64_t(kAllFields))) return false;
        Input in;
        in.source = prev.source;
        in.origin_device = prev.origin_device;
        in.origin_seq = prev.origin_seq;
        in.kind = Kind(r.u8());
        in.phase = Phase(r.u8());
        in.flags = r.u8();
        uint64_t delta;
        if (m & kSeq) {
            if (!input_var(r, delta)) return false;
            in.seq = prev.seq + uint64_t(unzigzag(delta));
        } else {
            in.seq = prev.seq;
        }
        if ((m & kOriginDevice) && !narrow(r, in.origin_device)) return false;
        if ((m & kOriginSeq) && !input_var(r, in.origin_seq)) return false;
        if (m & kStep) {
            if (!input_var(r, delta)) return false;
            in.step = prev.step + uint64_t(unzigzag(delta));
        } else {
            in.step = prev.step;
        }
        if (m & kTime) {
            if (!input_var(r, delta)) return false;
            in.time_ns = prev.time_ns + uint64_t(unzigzag(delta));
        } else {
            in.time_ns = prev.time_ns;
        }
        if (m & kOf) {
            if (!input_var(r, in.of)) return false;
        }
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
        if ((m & kPointer) && !input_var(r, in.pointer)) return false;
        if ((m & kCode) && !narrow(r, in.code)) return false;
        if ((m & kMods) && !narrow(r, in.mods)) return false;
        if (m & kText) {
            uint64_t len;
            if (!input_var(r, len) || len > kTextBytes || len > r.left()) return false;
            const std::byte* p = r.raw(size_t(len));
            if (len) std::memcpy(in.text, p, size_t(len));
            in.text_len = uint8_t(len);
        }
        if (m & kSource) in.source = r.id();
        if (r.failed() || !valid(in) || !in.seq || !in.origin_seq) return false;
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
    const std::vector<std::byte>* bytes = w.payloads().held(description->descriptor, w.step_number());
    if (!bytes) return std::nullopt;
    auto descriptor = std::span(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
    return category_from_hid(descriptor);
}

bool deliver(World& w, const Input& in) {
    if (in.kind == Kind::NotDelivered || !in.target || !w.alive(in.target)) return false;
    w.emit(in.target, in);
    return true;
}

} // namespace dv::input
