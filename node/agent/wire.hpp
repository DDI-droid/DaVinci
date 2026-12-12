#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace dv::board_process {

// A message on a stream socket: a kind and its bytes.
struct Frame {
    uint32_t kind = 0;
    std::vector<std::byte> body;
};

// Bigger frames are refused, so a broken peer cannot make the reader allocate without bound.
constexpr size_t kMaxFrame = size_t(256) << 20;

// Writes a whole frame, blocking; false once the peer is gone. Never raises SIGPIPE.
bool send_frame(int fd, uint32_t kind, std::span<const std::byte> body);
// Blocks for one whole frame; false once the peer is gone or sent a broken frame.
bool recv_frame(int fd, Frame& out);

// Queues frames for a socket and writes them as it takes them, without ever blocking.
class FrameWriter {
public:
    void add(uint32_t kind, std::span<const std::byte> body);
    // Writes what the socket takes now; false once the peer is gone.
    bool flush(int fd);
    bool empty() const { return at_ == buf_.size(); }
    // Bytes queued and not yet taken by the socket.
    size_t pending() const { return buf_.size() - at_; }

private:
    std::vector<std::byte> buf_;
    size_t at_ = 0;
};

// Gathers frames from a socket as their bytes arrive, without ever blocking.
class FrameReader {
public:
    explicit FrameReader(size_t max_frame = kMaxFrame) : max_(max_frame) {}
    // Takes what the socket holds now, up to one biggest frame unread; false once the peer has closed or broke the stream.
    bool pump(int fd);
    // Pops the next whole frame.
    bool next(Frame& out);
    // A frame said it was bigger than the limit.
    bool broken() const { return broken_; }

private:
    std::vector<std::byte> buf_;
    size_t at_ = 0;
    size_t max_;
    bool broken_ = false;
};

} // namespace dv::board_process
