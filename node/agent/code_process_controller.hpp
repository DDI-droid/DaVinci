#pragma once
#include <memory>
#include <string>

#include "agent/cli_server.hpp"
#include "agent/host.hpp"
#include "agent/observer_turns.hpp"
#include "agent/session_record.hpp"
#include "agent/system_turns.hpp"

namespace dv::code_process {

// A board's agent code on the node: its code process, session, systems, observers and the Clang CLI's socket.
class CodeProcessController {
public:
    // Starts the code process with the board's saved session; null with the reason when the CLI socket fails.
    static std::unique_ptr<CodeProcessController> open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                            std::string* error);
    ~CodeProcessController();
    // The system dv.code_process runs this as each step begins, so what a compile added runs in that step's Systems.
    void poll();
    Host& host() { return host_; }
    const SystemTurns& systems() const { return systems_; }
    const ObserverTurns& observers() const { return observers_; }

private:
    CodeProcessController(SharedWorld& shared, World& w, Id board, HostSettings settings);

    World& w_;
    SessionRecord record_;
    Host host_;
    SystemTurns systems_;
    ObserverTurns observers_;
    std::unique_ptr<CliServer> cli_;
};

} // namespace dv::code_process
