#include "davinci/process/display.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <numbers>

namespace dv::process::display {

namespace {

constexpr const char* kDmabufLink = "/dmabuf:";
constexpr size_t kLinkMax = 64;
constexpr uint32_t kMaxCursorScale = 8;
constexpr double kDegreesPerRadian = 180.0 / std::numbers::pi;
constexpr double kQuarterTurn = 90.0;
constexpr double kFullTurn = 360.0;

using Error = std::optional<std::string>;

bool known_format(uint32_t format) {
    return std::find(std::begin(kFormats), std::end(kFormats), format) != std::end(kFormats);
}

// The bytes behind an fd, if it is the kind of buffer the message says it is.
std::optional<uint64_t> buffer_size(int fd, bool shared_memory) {
    if (shared_memory) {
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
        return uint64_t(st.st_size);
    }
    char link[kLinkMax] = {};
    std::string path = "/proc/self/fd/" + std::to_string(fd);
    if (::readlink(path.c_str(), link, sizeof(link) - 1) <= 0 || std::strncmp(link, kDmabufLink, std::strlen(kDmabufLink)) != 0) {
        return std::nullopt;
    }
    off_t end = ::lseek(fd, 0, SEEK_END);
    if (end < 0) return std::nullopt;
    return uint64_t(end);
}

bool same_file(int a, int b) {
    struct stat of_a {}, of_b {};
    return ::fstat(a, &of_a) == 0 && ::fstat(b, &of_b) == 0 && of_a.st_dev == of_b.st_dev && of_a.st_ino == of_b.st_ino;
}

Error check(const ReceivedFrame& r) {
    const Frame& f = r.frame;
    if (f.width == 0 || f.height == 0 || f.width > kMaxDimension || f.height > kMaxDimension) return "frame size out of range";
    if (!known_format(f.format)) return "unknown frame format";
    const uint32_t most_planes = f.shared_memory ? 1 : kMaxPlanes;
    if (f.planes < 1 || f.planes > most_planes || r.fds.size() != f.planes) return "frame planes do not match its fds";
    for (uint32_t p = 0; p < f.planes; ++p) {
        // The first plane has the pixels; how many rows the others have only the driver knows.
        const uint32_t row = p ? 1 : f.width * kBytesPerPixel, rows = p ? 1 : f.height;
        if (f.strides[p] < row) return "frame stride too small";
        const auto size = buffer_size(r.fds[p].get(), f.shared_memory != 0);
        if (!size) return "frame fd is not the buffer it claims";
        if (!same_file(r.fds[0].get(), r.fds[p].get())) return "frame planes are not in one buffer";
        if (uint64_t(f.offsets[p]) + uint64_t(f.strides[p]) * rows > *size) return "frame buffer smaller than the frame";
    }
    bool damage_inside = f.damage_x >= 0 && f.damage_y >= 0 && f.damage_width >= 0 && f.damage_height >= 0 &&
                         uint64_t(f.damage_x) + uint64_t(f.damage_width) <= f.width &&
                         uint64_t(f.damage_y) + uint64_t(f.damage_height) <= f.height;
    if (!damage_inside) return "frame damage outside the frame";
    return std::nullopt;
}

Error check_image(const Cursor& c, int fd) {
    if (c.width == 0 || c.height == 0 || c.width > kMaxCursorSide || c.height > kMaxCursorSide) return "cursor size out of range";
    if (c.scale == 0 || c.scale > kMaxCursorScale) return "cursor scale out of range";
    if (c.stride < c.width * kBytesPerPixel) return "cursor stride too small";
    if (c.hotspot_x < 0 || c.hotspot_y < 0 || uint32_t(c.hotspot_x) >= c.width || uint32_t(c.hotspot_y) >= c.height) {
        return "cursor hotspot outside the image";
    }
    auto size = buffer_size(fd, true);
    if (!size) return "cursor fd is not shared memory";
    if (uint64_t(c.stride) * c.height > *size) return "cursor buffer smaller than the image";
    return std::nullopt;
}

Error check(const ReceivedCursor& r, size_t fds) {
    const Cursor& c = r.cursor;
    bool image = c.kind == CursorKind::Image;
    if (c.kind != CursorKind::Hidden && c.kind != CursorKind::Named && !image) return "unknown cursor kind";
    if (fds != (image ? 1u : 0u)) return image ? "cursor image needs one fd" : "cursor carries fds it should not";
    if (image) return check_image(c, r.image.get());
    if (c.kind == CursorKind::Named && (c.shape < 1 || c.shape > kLastCursorShape)) return "unknown cursor shape";
    return std::nullopt;
}

bool inside_output(double v) { return std::isfinite(v) && v >= 0 && v <= double(kMaxDimension); }
bool within_dimension(int32_t v) { return v >= -int32_t(kMaxDimension) && v <= int32_t(kMaxDimension); }

Error check(const PointerState& p) {
    if (p.constraint != Constraint::None && p.constraint != Constraint::Locked && p.constraint != Constraint::Confined) {
        return "unknown pointer constraint";
    }
    if (!inside_output(p.x) || !inside_output(p.y)) return "pointer outside the output";
    return std::nullopt;
}

Error check(const TextInputState& t) {
    if (t.enabled > 1) return "text input state is neither enabled nor disabled";
    bool caret_inside = within_dimension(t.caret_x) && within_dimension(t.caret_y) && t.caret_width >= 0 &&
                        t.caret_height >= 0 && within_dimension(t.caret_width) && within_dimension(t.caret_height);
    if (!caret_inside) return "text caret out of range";
    return std::nullopt;
}

template <class M>
M read_as(const char* packet) {
    M m;
    std::memcpy(&m, packet, sizeof(M));
    return m;
}

// A plain message from the compositor: exact size, no fds.
template <class M>
std::optional<Message> plain(const char* packet, size_t size, size_t fds, std::string& why) {
    if (size != sizeof(M)) why = "message size does not match its kind";
    else if (fds != 0) why = "message carries fds it should not";
    else if (auto bad = check(read_as<M>(packet))) why = *bad;
    else return Message{read_as<M>(packet)};
    return std::nullopt;
}

std::optional<Message> parse(const char* packet, size_t size, std::vector<Fd> fds, std::string& why) {
    Header h = read_as<Header>(packet);
    size_t fd_count = fds.size();
    switch (h.kind) {
    case Kind::Frame: {
        if (size != sizeof(Frame)) break;
        ReceivedFrame r{read_as<Frame>(packet), std::move(fds)};
        if (auto bad = check(r)) {
            why = *bad;
            return std::nullopt;
        }
        return Message{std::move(r)};
    }
    case Kind::Cursor: {
        if (size != sizeof(Cursor)) break;
        ReceivedCursor r{read_as<Cursor>(packet), {}};
        if (fd_count == 1) r.image = std::move(fds[0]);
        if (auto bad = check(r, fd_count)) {
            why = *bad;
            return std::nullopt;
        }
        return Message{std::move(r)};
    }
    case Kind::PointerState:
        return plain<PointerState>(packet, size, fd_count, why);
    case Kind::TextInputState:
        return plain<TextInputState>(packet, size, fd_count, why);
    default:
        why = "unknown message kind";
        return std::nullopt;
    }
    why = "message size does not match its kind";
    return std::nullopt;
}

// UTF-8's shape (RFC 3629): lead bytes by sequence length, continuation bytes, and the smallest value per length.
constexpr unsigned char kTwoByteLead = 0xC2, kThreeByteLead = 0xE0, kFourByteLead = 0xF0, kLastLead = 0xF4;
constexpr unsigned char kAsciiEnd = 0x80, kContinuationMask = 0xC0, kContinuationTag = 0x80, kPayloadMask = 0x3F;
constexpr int kPayloadBits = 6;
constexpr uint32_t kMinForLength[] = {0, 0, 0x80, 0x800, 0x10000};
constexpr uint32_t kLastCodePoint = 0x10FFFF, kFirstSurrogate = 0xD800, kLastSurrogate = 0xDFFF;

// Length of the UTF-8 sequence led by b, or 0 for a byte that cannot lead one.
size_t sequence_length(unsigned char b) {
    if (b > 0 && b < kAsciiEnd) return 1;
    if (b >= kTwoByteLead && b < kThreeByteLead) return 2;
    if (b >= kThreeByteLead && b < kFourByteLead) return 3;
    if (b >= kFourByteLead && b <= kLastLead) return 4;
    return 0;
}

bool cursor_inside(const TextEdit& e) {
    if (e.preedit_cursor_begin == -1 && e.preedit_cursor_end == -1) return true;
    return e.preedit_cursor_begin >= 0 && e.preedit_cursor_begin <= e.preedit_cursor_end &&
           uint32_t(e.preedit_cursor_end) <= e.preedit.size();
}

double wrap_degrees(double degrees) {
    double d = std::fmod(degrees, kFullTurn);
    if (d < 0) d += kFullTurn;
    return d >= kFullTurn ? d - kFullTurn : d;
}

} // namespace

std::optional<Message> receive(int channel, std::string* error) {
    char packet[kMaxMessage];
    char control[CMSG_SPACE(sizeof(int) * kMaxPlanes)] = {};
    iovec iov{packet, sizeof(packet)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t n = ::recvmsg(channel, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return std::nullopt;
    int failure = errno;
    std::vector<Fd> fds = take_fds(msg);
    std::string why;
    std::optional<Message> m;
    // A sender that closes with messages from the node still unread resets the connection instead of ending it.
    bool closed = n == 0 || (n < 0 && failure == ECONNRESET);
    if (closed) why = kClosed;
    else if (n < 0) why = std::string("cannot read the display channel: ") + std::strerror(failure);
    else if (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) why = "message cut short";
    else if (size_t(n) < sizeof(Header)) why = "message shorter than its header";
    else if (read_as<Header>(packet).size != size_t(n)) why = "message size does not match its header";
    else m = parse(packet, size_t(n), std::move(fds), why);
    if (!m && error) *error = why;
    return m;
}

std::optional<std::vector<char>> text_message(const TextEdit& edit) {
    if (edit.commit.size() > kMaxTextBytes || edit.preedit.size() > kMaxTextBytes) return std::nullopt;
    Text t;
    t.delete_before = edit.delete_before;
    t.delete_after = edit.delete_after;
    t.commit_bytes = uint32_t(edit.commit.size());
    t.preedit_bytes = uint32_t(edit.preedit.size());
    t.preedit_cursor_begin = edit.preedit_cursor_begin;
    t.preedit_cursor_end = edit.preedit_cursor_end;
    t.header.size = uint32_t(sizeof(Text) + edit.commit.size() + edit.preedit.size());
    std::vector<char> packet(sizeof(Text));
    std::memcpy(packet.data(), &t, sizeof(t));
    packet.insert(packet.end(), edit.commit.begin(), edit.commit.end());
    packet.insert(packet.end(), edit.preedit.begin(), edit.preedit.end());
    return packet;
}

std::optional<TextEdit> parse_text(const char* packet, size_t size) {
    if (size < sizeof(Text)) return std::nullopt;
    Text t = read_as<Text>(packet);
    if (t.header.kind != Kind::Text || t.commit_bytes > kMaxTextBytes || t.preedit_bytes > kMaxTextBytes) return std::nullopt;
    size_t total = sizeof(Text) + t.commit_bytes + t.preedit_bytes;
    if (t.header.size != total || size != total) return std::nullopt;
    TextEdit e;
    e.commit.assign(packet + sizeof(Text), t.commit_bytes);
    e.preedit.assign(packet + sizeof(Text) + t.commit_bytes, t.preedit_bytes);
    e.preedit_cursor_begin = t.preedit_cursor_begin;
    e.preedit_cursor_end = t.preedit_cursor_end;
    e.delete_before = t.delete_before;
    e.delete_after = t.delete_after;
    if (!decode_utf8(e.commit) || !decode_utf8(e.preedit) || !cursor_inside(e)) return std::nullopt;
    return e;
}

std::optional<std::u32string> decode_utf8(const std::string& text) {
    std::u32string out;
    for (size_t i = 0; i < text.size();) {
        auto lead = static_cast<unsigned char>(text[i]);
        size_t len = sequence_length(lead);
        if (len == 0 || i + len > text.size()) return std::nullopt;
        uint32_t cp = len == 1 ? lead : lead & (0xFFu >> (len + 1));
        for (size_t k = 1; k < len; ++k) {
            auto c = static_cast<unsigned char>(text[i + k]);
            if ((c & kContinuationMask) != kContinuationTag) return std::nullopt;
            cp = cp << kPayloadBits | (c & kPayloadMask);
        }
        if (cp < kMinForLength[len] || cp > kLastCodePoint || (cp >= kFirstSurrogate && cp <= kLastSurrogate)) return std::nullopt;
        out.push_back(char32_t(cp));
        i += len;
    }
    return out;
}

PenTilt pen_tilt(double altitude, double azimuth) {
    double rotation = wrap_degrees(azimuth * kDegreesPerRadian - kQuarterTurn); // 0 when the pen points north
    double tilt = kQuarterTurn - std::min(kQuarterTurn, std::abs(altitude * kDegreesPerRadian)); // 0 when upright
    double r = std::sin(tilt / kDegreesPerRadian);
    double z = std::cos(tilt / kDegreesPerRadian);
    double turn = -rotation / kDegreesPerRadian;
    return {std::atan2(std::sin(turn) * r, z) * kDegreesPerRadian, std::atan2(std::cos(turn) * r, z) * kDegreesPerRadian};
}

double pen_rotation(double roll) { return wrap_degrees(roll * kDegreesPerRadian); }

} // namespace dv::process::display
