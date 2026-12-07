#include "pipewire_client.h"

#include <pipewire/pipewire.h>

#include <stdexcept>
#include <string_view>

namespace davinci::capture {

namespace {

struct EnumState {
    pw_main_loop* loop;
    pw_core* core;
    std::vector<PipewireNode>* nodes;
    int pendingSync = -1;
};

void onGlobal(void* data, uint32_t id, uint32_t /*permissions*/, const char* type,
              uint32_t /*version*/, const spa_dict* props) {
    if (std::string_view(type) != "PipeWire:Interface:Node") return;
    auto* state = static_cast<EnumState*>(data);
    PipewireNode node;
    node.id = id;
    if (props) {
        if (const char* name = spa_dict_lookup(props, "node.name")) node.name = name;
        if (const char* cls = spa_dict_lookup(props, "media.class")) node.mediaClass = cls;
    }
    state->nodes->push_back(std::move(node));
}

void onCoreDone(void* data, uint32_t id, int seq) {
    auto* state = static_cast<EnumState*>(data);
    if (id == PW_ID_CORE && seq == state->pendingSync) {
        pw_main_loop_quit(state->loop);
    }
}

} // namespace

std::vector<PipewireNode> enumeratePipewireNodes() {
    pw_init(nullptr, nullptr);

    pw_main_loop* loop = pw_main_loop_new(nullptr);
    pw_context* context = pw_context_new(pw_main_loop_get_loop(loop), nullptr, 0);
    pw_core* core = pw_context_connect(context, nullptr, 0);
    if (!core) {
        pw_context_destroy(context);
        pw_main_loop_destroy(loop);
        pw_deinit();
        throw std::runtime_error("pw_context_connect failed — is the PipeWire daemon running?");
    }

    std::vector<PipewireNode> nodes;
    EnumState state{loop, core, &nodes};

    pw_registry* registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    spa_hook registryListener{};
    pw_registry_events registryEvents{};
    registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
    registryEvents.global = onGlobal;
    pw_registry_add_listener(registry, &registryListener, &registryEvents, &state);

    spa_hook coreListener{};
    pw_core_events coreEvents{};
    coreEvents.version = PW_VERSION_CORE_EVENTS;
    coreEvents.done = onCoreDone;
    pw_core_add_listener(core, &coreListener, &coreEvents, &state);

    // A sync round-trip: once the daemon replies with `done` for this exact sequence,
    // every `global` event for objects that existed at connect time has already fired.
    state.pendingSync = pw_core_sync(core, PW_ID_CORE, 0);
    pw_main_loop_run(loop);

    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
    pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(loop);
    pw_deinit();
    return nodes;
}

} // namespace davinci::capture
