#include "agent/wire.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace dv::board_process {

namespace {

struct Header {
    uint32_t kind;
    uint32_t pad;
    uint64_t bytes;
};

bool write_all(int fd, const void* p, size_t n) {
    auto* c = static_cast<const char*>(p);
    while (n) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w;
        n -= size_t(w);
    }
    return true;
}

bool read_all(int fd, void* p, size_t n) {
    auto* c = static_cast<char*>(p);
    while (n) {
        ssize_t r = read(fd, c, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        c += r;
        n -= size_t(r);
    }
    return true;
}

constexpr size_t kReadChunk = size_t(64) << 10;

} // namespace

bool send_frame(int fd, uint32_t kind, std::span<const std::byte> body) {
    Header h{kind, 0, body.size()};
    return write_all(fd, &h, sizeof(h)) && write_all(fd, body.data(), body.size());
}

bool recv_frame(int fd, Frame& out) {
    Header h;
    if (!read_all(fd, &h, sizeof(h)) || h.bytes > kMaxFrame) return false;
    out.kind = h.kind;
    out.body.resize(size_t(h.bytes));
    return read_all(fd, out.body.data(), out.body.size());
}

void FrameWriter::add(uint32_t kind, std::span<const std::byte> body) {
    Header h{kind, 0, body.size()};
    auto* hb = reinterpret_cast<const std::byte*>(&h);
    buf_.insert(buf_.end(), hb, hb + sizeof(h));
    buf_.insert(buf_.end(), body.begin(), body.end());
}

bool FrameWriter::flush(int fd) {
    while (at_ < buf_.size()) {
        ssize_t w = send(fd, buf_.data() + at_, buf_.size() - at_, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        if (w <= 0) return false;
        at_ += size_t(w);
    }
    buf_.clear();
    at_ = 0;
    return true;
}

bool FrameReader::pump(int fd) {
    buf_.erase(buf_.begin(), buf_.begin() + ptrdiff_t(at_));
    at_ = 0;
    for (;;) {
        if (broken_) return false;
        // The rest waits in the socket until what is here has been taken.
        if (buf_.size() >= max_ + sizeof(Header)) return true;
        size_t have = buf_.size();
        buf_.resize(have + kReadChunk);
        ssize_t r = recv(fd, buf_.data() + have, kReadChunk, MSG_DONTWAIT);
        buf_.resize(have + size_t(r > 0 ? r : 0));
        if (r > 0) continue;
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return !broken_;
        return false;
    }
}

bool FrameReader::next(Frame& out) {
    if (buf_.size() - at_ < sizeof(Header)) return false;
    Header h;
    std::memcpy(&h, buf_.data() + at_, sizeof(h));
    if (h.bytes > max_) {
        broken_ = true;
        return false;
    }
    if (buf_.size() - at_ - sizeof(Header) < h.bytes) return false;
    const std::byte* body = buf_.data() + at_ + sizeof(Header);
    out.kind = h.kind;
    out.body.assign(body, body + h.bytes);
    at_ += sizeof(Header) + size_t(h.bytes);
    return true;
}

} // namespace dv::board_process
