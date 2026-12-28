#include "davinci/lib/surface_stream.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <utility>

#include "davinci/bytes.hpp"

namespace dv::surface {

namespace {

constexpr uint32_t kByteBits = 8;

enum Flag : uint8_t { kBegins = 1, kWhole = 2, kAlpha = 4, kTurned = 8, kLast = 16 };
constexpr uint8_t kAllFlags = kBegins | kWhole | kAlpha | kTurned | kLast;

struct Pixel {
    uint8_t r = 0, g = 0, b = 0, a = 0;
    bool operator==(const Pixel&) const = default;
};
static_assert(sizeof(Pixel) == kPixelBytes);

// QOI's chunks: the first byte's top bits say which, except for the two whole pixels.
constexpr uint8_t kSeen = 0x00, kDiff = 0x40, kLuma = 0x80, kRun = 0xC0, kRgb = 0xFE, kRgba = 0xFF;
constexpr uint8_t kChunkMask = 0xC0, kValueMask = 0x3F;
constexpr uint32_t kLongestRun = 62;
constexpr size_t kLongestChunk = 5;
constexpr size_t kSeenPixels = 64;
constexpr Pixel kFirst{0, 0, 0, 255};

size_t slot(Pixel p) { return size_t(p.r * 3 + p.g * 5 + p.b * 7 + p.a * 11) % kSeenPixels; }

// How far a channel moved, wrapping around as bytes do.
int moved(uint8_t from, uint8_t to) { return int8_t(uint8_t(to - from)); }

bool within(int v, int low, int high) { return v >= low && v <= high; }

uint8_t* put(uint8_t* at, std::initializer_list<int> bytes) {
    for (int b : bytes) *at++ = uint8_t(b);
    return at;
}

uint8_t* put_pixel(uint8_t* at, Pixel last, Pixel p) {
    if (p.a != last.a) return put(at, {kRgba, p.r, p.g, p.b, p.a});
    const int r = moved(last.r, p.r), g = moved(last.g, p.g), b = moved(last.b, p.b);
    if (within(r, -2, 1) && within(g, -2, 1) && within(b, -2, 1)) return put(at, {kDiff | (r + 2) << 4 | (g + 2) << 2 | (b + 2)});
    if (within(g, -32, 31) && within(r - g, -8, 7) && within(b - g, -8, 7)) return put(at, {kLuma | (g + 32), (r - g + 8) << 4 | (b - g + 8)});
    return put(at, {kRgb, p.r, p.g, p.b});
}

// Chunks are kept only where they are shorter, so as many bytes as the pixels have means the pixels themselves.
bool is_plain(size_t packed, uint32_t width, uint32_t height) { return packed == size_t(width) * height * kPixelBytes; }

void write_head(Writer& w, Kind kind, const Head& h) {
    const Surface& s = h.surface;
    const bool turned = s.turn.x != 0 || s.turn.y != 0 || s.turn.z != 0;
    w.u8(uint8_t(kind));
    w.u8(uint8_t((h.begins ? kBegins : 0) | (h.whole ? kWhole : 0) | (s.alpha ? kAlpha : 0) | (turned ? kTurned : 0) | (h.last ? kLast : 0)));
    w.u8(uint8_t(s.colours));
    w.var(h.step);
    w.var(s.number);
    w.var(s.width);
    w.var(s.height);
    w.put(s.min);
    w.put(s.max);
    if (turned) w.put(s.turn);
}

bool finite(Vec2 v) { return std::isfinite(v.x) && std::isfinite(v.y); }

bool read_head(Reader& r, Kind& kind, Head& h) {
    const uint8_t what = r.u8(), flags = r.u8(), colours = r.u8();
    h.step = r.var();
    const uint64_t number = r.var(), width = r.var(), height = r.var();
    Surface& s = h.surface;
    s.min = r.get<Vec2>();
    s.max = r.get<Vec2>();
    if (flags & kTurned) s.turn = r.get<Quat>();
    if (r.failed() || what > uint8_t(Kind::Video) || (flags & ~kAllFlags) || colours > uint8_t(Colours::Srgb)) return false;
    if (number > UINT32_MAX || !width || !height || width > kMaxSide || height > kMaxSide) return false;
    if (!finite(s.min) || !finite(s.max) || !(s.min.x < s.max.x) || !(s.min.y < s.max.y)) return false;
    kind = Kind(what);
    h.begins = flags & kBegins;
    h.whole = flags & kWhole;
    h.last = flags & kLast;
    s.alpha = flags & kAlpha;
    s.colours = Colours(colours);
    s.number = uint32_t(number);
    s.width = uint32_t(width);
    s.height = uint32_t(height);
    return true;
}

bool read_squares(Reader& r, uint32_t count, std::vector<Square>& out) {
    const uint64_t n = r.var();
    if (r.failed() || n > count) return false;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t index = r.var();
        const auto [bytes, size] = r.bytes();
        if (r.failed() || index >= count) return false;
        out.push_back({uint32_t(index), {bytes, size}});
    }
    return true;
}

bool read_video(Reader& r, uint32_t count, Video& v) {
    const uint64_t number = r.var(), after = r.var();
    const std::byte* bits = r.raw((count + kByteBits - 1) / kByteBits);
    const auto [bytes, size] = r.bytes();
    if (r.failed() || !size || !number || number > UINT32_MAX || after >= number) return false;
    v.number = uint32_t(number);
    v.after = uint32_t(after);
    v.hevc = {bytes, size};
    for (uint32_t i = 0; i < count; ++i)
        if (uint8_t(bits[i / kByteBits]) >> (i % kByteBits) & 1) v.squares.push_back(i);
    return true;
}

} // namespace

uint32_t square_count(uint32_t width, uint32_t height) { return ((width + kSquare - 1) / kSquare) * ((height + kSquare - 1) / kSquare); }

Area square_area(uint32_t width, uint32_t height, uint32_t index) {
    const uint32_t columns = (width + kSquare - 1) / kSquare;
    const uint32_t x = index % columns * kSquare, y = index / columns * kSquare;
    return {x, y, std::min(kSquare, width - x), std::min(kSquare, height - y)};
}

void pack(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height, std::vector<std::byte>& out) {
    const size_t start = out.size(), plain = size_t(width) * height * kPixelBytes;
    out.resize(start + size_t(width) * height * kLongestChunk);
    uint8_t* const first = reinterpret_cast<uint8_t*>(out.data() + start);
    uint8_t* at = first;
    std::array<Pixel, kSeenPixels> seen{};
    Pixel last = kFirst;
    uint32_t run = 0;
    auto end_run = [&] {
        if (run) *at++ = uint8_t(kRun | (run - 1));
        run = 0;
    };
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            Pixel p;
            std::memcpy(&p, rgba + y * stride + size_t(x) * kPixelBytes, sizeof(p));
            if (p == last) {
                if (++run == kLongestRun) end_run();
                continue;
            }
            end_run();
            Pixel& before = seen[slot(p)];
            if (before == p) *at++ = uint8_t(kSeen | slot(p));
            else at = put_pixel(at, last, p);
            before = last = p;
        }
    end_run();
    const size_t chunks = size_t(at - first);
    out.resize(start + std::min(chunks, plain));
    if (chunks < plain) return;
    for (uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + start + y * size_t(width) * kPixelBytes, rgba + y * stride, size_t(width) * kPixelBytes);
}

bool unpack(std::span<const std::byte> packed, uint32_t width, uint32_t height, uint8_t* rgba, size_t stride) {
    const size_t row = size_t(width) * kPixelBytes;
    if (is_plain(packed.size(), width, height)) {
        for (uint32_t y = 0; y < height; ++y) std::memcpy(rgba + y * stride, packed.data() + y * row, row);
        return true;
    }
    const uint8_t* at = reinterpret_cast<const uint8_t*>(packed.data());
    const uint8_t* const end = at + packed.size();
    std::array<Pixel, kSeenPixels> seen{};
    Pixel p = kFirst;
    uint32_t run = 0;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            if (run) {
                --run;
            } else {
                if (at == end) return false;
                const uint8_t first = *at++, value = first & kValueMask;
                const size_t more = first == kRgba ? 4 : first == kRgb ? 3 : (first & kChunkMask) == kLuma ? 1 : 0;
                if (size_t(end - at) < more) return false;
                if (first == kRgba || first == kRgb) {
                    p = {at[0], at[1], at[2], first == kRgba ? at[3] : p.a};
                } else if ((first & kChunkMask) == kSeen) {
                    p = seen[value];
                } else if ((first & kChunkMask) == kDiff) {
                    p = {uint8_t(p.r + (value >> 4) - 2), uint8_t(p.g + (value >> 2 & 3) - 2), uint8_t(p.b + (value & 3) - 2), p.a};
                } else if ((first & kChunkMask) == kLuma) {
                    const int g = value - 32;
                    p = {uint8_t(p.r + g + (at[0] >> 4) - 8), uint8_t(p.g + g), uint8_t(p.b + g + (at[0] & 0x0F) - 8), p.a};
                } else {
                    run = value;
                }
                at += more;
                seen[slot(p)] = p;
            }
            std::memcpy(rgba + y * stride + size_t(x) * kPixelBytes, &p, sizeof(p));
        }
    return at == end && !run;
}

std::vector<std::byte> write_squares(const Head& head, std::span<const Square> squares) {
    Writer w;
    write_head(w, Kind::Squares, head);
    w.var(squares.size());
    for (const Square& s : squares) {
        w.var(s.index);
        w.bytes(s.packed.data(), s.packed.size());
    }
    return std::move(w.buf());
}

std::vector<std::byte> write_video(const Head& head, const Video& video) {
    Writer w;
    write_head(w, Kind::Video, head);
    w.var(video.number);
    w.var(video.after);
    std::vector<uint8_t> bits((square_count(head.surface.width, head.surface.height) + kByteBits - 1) / kByteBits);
    for (uint32_t i : video.squares) bits[i / kByteBits] |= uint8_t(1u << (i % kByteBits));
    w.raw(bits.data(), bits.size());
    w.bytes(video.hevc.data(), video.hevc.size());
    return std::move(w.buf());
}

std::optional<Record> read(std::span<const std::byte> bytes) {
    Reader r(bytes.data(), bytes.size());
    Record out;
    if (!read_head(r, out.kind, out.head)) return std::nullopt;
    const uint32_t count = square_count(out.head.surface.width, out.head.surface.height);
    const bool ok = out.kind == Kind::Squares ? read_squares(r, count, out.squares) : read_video(r, count, out.video);
    if (!ok || !r.done()) return std::nullopt;
    return out;
}

bool Place::take(const Record& r) {
    if (r.head.begins) {
        begun_ = true;
        video_ = 0;
    }
    if (!begun_) return false;
    if (r.kind == Kind::Squares) return true;
    if (r.video.after > video_) return false;
    video_ = r.video.number;
    return true;
}

bool Follower::take(std::span<const std::byte> bytes) {
    const std::optional<Record> r = read(bytes);
    if (r && (r->head.begins || r->head.step >= head_.step) && place_.take(*r) && draw(*r)) return true;
    place_.lose();
    drawn_ = false;
    return false;
}

bool Follower::draw(const Record& r) {
    const Head& h = r.head;
    // What a beginning finds unshown may have lost its last records.
    if (h.step > head_.step && !h.begins && !show()) return false;
    if (h.begins || h.surface.number != head_.surface.number) picture_.begin(h.surface);
    head_ = h;
    if (!(r.kind == Kind::Squares ? picture_.draw(h.surface, r.squares) : picture_.draw(h.surface, r.video))) return false;
    drawn_ = true;
    return !h.last || show();
}

bool Follower::show() { return !std::exchange(drawn_, false) || !head_.whole || picture_.show(head_); }

} // namespace dv::surface
