// pipewire_probe: connects to the real PipeWire daemon and lists registered nodes.

#include "pipewire_client.h"

#include <cstdio>

int main() {
    try {
        auto nodes = davinci::capture::enumeratePipewireNodes();
        std::printf("found %zu node(s):\n", nodes.size());
        for (const auto& n : nodes) {
            std::printf("  id=%u name=%s media.class=%s\n", n.id,
                        n.name.empty() ? "?" : n.name.c_str(),
                        n.mediaClass.empty() ? "?" : n.mediaClass.c_str());
        }
        std::printf("PASS: connected to PipeWire and enumerated nodes\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
