#pragma once
#include <cstdint>
#include <mutex>
#include <vector>

#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"

namespace dv::vkhook {

// This process's own display connection to the node, opened on first use over the tree's shared hook channel.
// Nothing here ever blocks or raises SIGPIPE: a node that is behind loses frames, a node that is gone ends capture.
class Connection {
public:
    static Connection& get();

    // Whether the node can be reached; the first call opens the connection, and a failure is final.
    bool open();
    // Sends a frame with its buffer; false when it did not go out.
    bool send(const process::display::Frame& frame, int buffer);
    // The sequences of the frames the node has returned since the last call.
    std::vector<uint64_t> returned();

private:
    bool connect_locked();
    void close_locked() { fd_.reset(); }

    std::mutex mutex_;
    process::Fd fd_;
    bool tried_ = false;
};

} // namespace dv::vkhook
