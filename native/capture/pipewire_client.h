#pragma once
// A minimal PipeWire client: connects, enumerates nodes. Proves the compositor-level
// capture path's connection mechanics; a real screencast still needs a desktop
// compositor with a working xdg-desktop-portal ScreenCast backend (docs/node-framework-
// design.md §2a item 3) — not available in either environment this was built against.

#include <cstdint>
#include <string>
#include <vector>

namespace davinci::capture {

struct PipewireNode {
    uint32_t id;
    std::string name;        // "node.name", empty if absent
    std::string mediaClass;  // "media.class", e.g. "Audio/Sink"; empty if absent
};

// Connects to the PipeWire daemon, enumerates every node currently registered, then
// disconnects. Throws std::runtime_error on connection failure.
std::vector<PipewireNode> enumeratePipewireNodes();

} // namespace davinci::capture
