#pragma once
#include <memory>
#include <string>

#include "agent/cli_server.hpp"
#include "agent/host.hpp"
#include "agent/observer_turns.hpp"
#include "agent/session_record.hpp"
#include "agent/system_turns.hpp"

namespace dv::board_process {

// A board's agent code on the node: its board process, session, systems, observers and the Clang CLI's socket.
class BoardProcessController {
public:
    // Starts the board process with the board's saved session; null with the reason when the CLI socket fails.
    static std::unique_ptr<BoardProcessController> open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                            std::string* error);
    ~BoardProcessController();
    // The system dv.code_process runs this as each step begins, so what a compile added runs in that step's Systems.
    void poll();
    Host& host() { return host_; }
    const SystemTurns& systems() const { return systems_; }
    const ObserverTurns& observers() const { return observers_; }

private:
    BoardProcessController(SharedWorld& shared, World& w, Id board, HostSettings settings);

    World& w_;
    SessionRecord record_;
    Host host_;
    SystemTurns systems_;
    ObserverTurns observers_;
    std::unique_ptr<CliServer> cli_;
};

} // namespace dv::board_process
