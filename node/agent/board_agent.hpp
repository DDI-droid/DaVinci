#pragma once
#include <memory>
#include <string>

#include "agent/cli_server.hpp"
#include "agent/host.hpp"
#include "agent/session_record.hpp"

namespace dv::agent {

// A board's agent code on the node: its agent process, the session it keeps in the world, and the Clang CLI's socket.
class BoardAgent {
public:
    // Starts the agent process with the board's saved session; null with the reason when the CLI socket fails.
    static std::unique_ptr<BoardAgent> open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                            std::string* error);
    // Once a step, before the step runs.
    void poll();
    Host& host() { return host_; }

private:
    BoardAgent(SharedWorld& shared, World& w, Id board, HostSettings settings);

    SessionRecord record_;
    Host host_;
    std::unique_ptr<CliServer> cli_;
};

} // namespace dv::agent
