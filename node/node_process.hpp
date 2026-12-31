#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"

// The node process: one per machine, without a world. It keeps the machine's key, the paired devices and the list of boards, answers iPads about them, and starts a board process for each board that is opened.
namespace dv::node_process {

struct Settings {
    std::string folder; // Holds the key, the lists and the socket davinci-node pair asks through.
    net::QuicIdentity identity;
    std::uint16_t port = 0; // Where iPads ask; the boards listen on the ports after it. 0 leaves them all to the system.
    bool all_interfaces = false;
    bool port_mapping = false; // Asks the router to let paired devices in from outside.
    std::string address; // The one to put into the pairing link, without the port; empty for the one this machine's own traffic leaves from.
    std::string board; // A folder whose board is opened at the start; empty for none.
    std::vector<std::string> command; // What starts a board process; see BoardProcesses.
};

// The devices paired with every board that goes by this key, the boards, and the socket a running main node hands out new codes on; or, instead of these, the main node this machine has joined.
inline constexpr const char *kPaired = "paired", *kBoards = "boards", *kSocket = "node.sock", *kJoined = "joined";

// How often a node process looks for what has come, which it can't wait for as it does for stops.
inline constexpr int kLookEveryMs = 5;
// A file that gives the stops one at a time, for every thread that starts from now on.
int stops_of_this_process();

// Runs until a stop is asked for, or until the board of the settings has ended without ever listening; returns this process's exit code.
int run(const Settings& settings);

} // namespace dv::node_process
