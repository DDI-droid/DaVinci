#pragma once

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net {

// What tests and benchmarks do to a running stack that production code never does.
struct QuicStackTesting {
    // Closes the link's connection from this side as a lost network would; the dialing side reconnects and both resume.
    static bool break_connection(QuicStack& stack, LinkId link);
    // Makes the next control message this side sends carry a resume that names another session's epoch, as a late message from an old connection would.
    static bool send_stale_resume(QuicStack& stack, LinkId link);
};

} // namespace dv::net
