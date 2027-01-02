#pragma once
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "agent/cli_server.hpp"
#include "agent/drawing_failures.hpp"
#include "agent/host.hpp"
#include "agent/machine_systems.hpp"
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
    // The system dv.code_process runs this as each step begins, so what a compile added runs in that step's Systems, and agents' code sees the systems as they are then.
    void poll();
    // Adds one of the agents' own systems, which runs in the agent process, where it has the name `what`. The session doesn't keep it.
    void run_in_agent_process(const std::string& name, const std::string& what, uint16_t agent) { systems_.run_in_agent_process(name, what, agent); }
    Host& host() { return host_; }
    const SystemTurns& systems() const { return systems_; }
    const ObserverTurns& observers() const { return observers_; }

private:
    CodeProcessController(SharedWorld& shared, World& w, Id board, HostSettings settings);
    void open_systems();
    void open_agents();
    void add_agent(Id ipad);
    // What agents' code asked of the systems and observers.
    void carry_out(const Registered& asked, uint16_t agent);
    void keep_session();

    World& w_;
    Id board_;
    std::string board_directory_;
    SessionRecord record_;
    AgentComponents components_;
    Host host_;
    MachineSystems machines_;
    Telling telling_;
    SystemTurns systems_;
    ObserverTurns observers_;
    DrawingFailures drawing_failures_;
    std::unique_ptr<CliServer> cli_;
    // World::systems_version() as the session last kept the list.
    std::optional<uint64_t> kept_;
    ShownSystems shown_;
    bool opened_ = false;
    // Whose snippet compiled last.
    uint16_t last_agent_ = 0;
    struct ToolCompile { Id agent; uint64_t call, stops; };
    std::map<uint64_t, ToolCompile> tool_compiles_;
};

} // namespace dv::code_process
