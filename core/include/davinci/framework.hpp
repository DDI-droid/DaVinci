#pragma once
#include <cmath>

#include "davinci/world.hpp"

// Components DaVinci itself needs. Code reads and writes them like any other component.
namespace dv {

// Where an element sits, relative to its parent; mask is a shape-mask payload, none for its bounds.
struct Placement {
    Vec3d pos;
    Quat rot;
    Vec3 scale{1, 1, 1};
    int32_t layer = 0;
    Hash128 mask;
};

// The element's extent in its own space, derived on each device from its shape; never synced or saved. Empty while min > max.
struct Bounds {
    Vec3 min{INFINITY, INFINITY, INFINITY};
    Vec3 max{-INFINITY, -INFINITY, -INFINITY};
};

// An element on this board (board 0) or on another board.
struct ElementRef {
    uint64_t board = 0;
    Id id;
};

// The one device allowed to write the element; absent means its creator at authority number 0.
struct Authority {
    uint16_t device = 0;
    uint16_t pad = 0;
    uint32_t number = 0;
};

// Where the element's logic runs; absent means wherever its authority is.
struct LogicOn {
    uint16_t device = 0;
    uint16_t pad = 0;
};

enum class RenderMethod : uint8_t { IPadNative = 0, NodeEncode = 1, VulkanHook = 2, Process = 3, None = 4 };

// How the element reaches the screen; absent means drawn natively on the iPad.
struct RenderOn {
    RenderMethod method = RenderMethod::IPadNative;
    uint8_t pad[3] = {};
};

// One connected iPad's view of the board. Owned by that iPad; caps are the capability flags it reported.
struct Viewer {
    uint16_t device = 0;
    uint16_t pad = 0;
    float zoom = 1;
    Vec3d camera;
    Vec2 screen;
    float scale = 1;
    uint32_t caps = 0;
    uint64_t step_seen = 0;
};

// Whether a viewer's device is connected. Owned by the node.
struct Connection {
    uint16_t device = 0;
    uint8_t connected = 0;
    uint8_t pad = 0;
    uint32_t pad2 = 0;
    uint64_t last_seen_step = 0;
};

enum class AudienceMode : uint8_t { Everyone = 0, Only = 1, Except = 2 };

// Which viewers see the element; viewers is a payload of sorted viewer ids.
struct Audience {
    Hash128 viewers;
    AudienceMode mode = AudienceMode::Everyone;
    uint8_t pad[7] = {};
};

// Marks an element that holds one viewer's values: its components replace target's components for that viewer.
struct OverrideOf {
    Id target;
    Id viewer;
};

// High-frequency sync: which components (a list of board type numbers, none for all), how often, how precisely, to whom.
struct LiveSync {
    float rate_hz = 60;
    float precision = 0;
    Hash128 types;
    Hash128 viewers;
    AudienceMode viewers_mode = AudienceMode::Everyone;
    uint8_t pad[7] = {};
};

// Marks the board's root, which holds the board's settings.
struct Root {};

// Who may change an element: the nearest Access up the tree applies, unless an enforced one above it does; the highest enforced wins.
struct Access {
    // Per Right, who holds it: the element's owner, the listed iPads, every iPad, in any mix.
    uint8_t grants[kRights] = {kToOwner, kToOwner, kToOwner, kToOwner, kToOwner};
    uint8_t enforced = 0;
    uint8_t pad[2] = {};
    // Device numbers on the board, a sorted list payload.
    Hash128 listed;
};

// Raised on the writer, by its element, when a write, event or move it made was dropped instead of applied.
struct WriteDropped {
    Id target;
    // The writer's numbered message, or its write batch for a write it made as owner.
    uint64_t write = 0;
    TypeId type = kNoType;
    WriteOp op = WriteOp::Set;
    DropReason reason = DropReason::Refused;
    uint8_t batch = 0;
    uint8_t pad = 0;
};

// Raised on the viewer element once this device has joined the board and holds what it should.
struct BoardJoined {
    uint64_t step = 0;
};

// The board's step rate, set by code on the root; the node advances the board at this rate.
struct StepRate {
    float hz = 60;
};

constexpr uint16_t kNodeDevice = 0;

// Registers the framework components in a fixed order, so every board numbers them the same way.
void register_framework(World& w);

// The board's root, or none before it is created or has arrived.
Id root(World& w);

// A setting held on the root, or nullptr.
template <class T> const T* root_setting(World& w) {
    Id r = root(w);
    return r ? w.get<T>(r) : nullptr;
}

// The board's step rate from the root, or the given default.
float steps_per_second(World& w, float fallback = 60);

inline Authority authority_of(World& w, Id id) {
    if (const Authority* a = w.get<Authority>(id)) return *a;
    return Authority{id.device(), 0, 0};
}

// The board element's default: an element's owner may do everything to it, and every iPad may add child elements.
Access default_access();
// Access giving these rights to every iPad on top of the default, such as where the agent's elements go.
Access open_access(std::initializer_list<Right> rights);
// A sorted list of device numbers, for Access::listed.
Hash128 device_list(World& w, std::span<const uint16_t> devices);
// The element whose Access governs id: the highest enforced one above it or on it, else the nearest; parentless
// elements sit under the board's root. None means the default.
Id access_source(World& w, Id id);
Access effective_access(World& w, Id id);
// Whether device holds right over id; the node always does.
bool may(World& w, Id id, Right right, uint16_t device);

// A sorted, deduplicated list of 64-bit values stored as a payload; none for an empty list.
Hash128 sorted_list(World& w, std::vector<uint64_t> values);
// Stores a list of viewers as a payload, sorted, for Audience and LiveSync.
Hash128 viewer_list(World& w, std::span<const Id> viewers);
std::vector<Id> read_viewer_list(World& w, Hash128 list);
bool listed_allows(AudienceMode mode, std::span<const uint64_t> sorted, Id viewer);

// Shows the element to everyone, only to the listed viewers, or to everyone except them.
void set_audience(World& w, Id id, AudienceMode mode, std::span<const Id> viewers = {});

// Syncs the element live in one call; types are this world's type numbers, none for every component.
void live_sync(World& w, Id id, float rate_hz = 60, float precision = 0, std::span<const TypeId> types = {},
               AudienceMode viewers_mode = AudienceMode::Everyone, std::span<const Id> viewers = {});

} // namespace dv

DV_FIELDS(dv::Placement, pos, rot, scale, layer, mask)
DV_FIELDS(dv::Bounds, min, max)
DV_FIELDS(dv::ElementRef, board, id)
DV_FIELDS(dv::Authority, device, pad, number)
DV_SPARSE(dv::Authority)
DV_FIELDS(dv::LogicOn, device, pad)
DV_SPARSE(dv::LogicOn)
DV_FIELDS(dv::RenderOn, method, pad)
DV_SPARSE(dv::RenderOn)
DV_FIELDS(dv::Viewer, device, pad, zoom, camera, screen, scale, caps, step_seen)
DV_SPARSE(dv::Viewer)
DV_FIELDS(dv::Connection, device, connected, pad, pad2, last_seen_step)
DV_SPARSE(dv::Connection)
DV_FIELDS(dv::Audience, viewers, mode, pad)
DV_DELIVERY(dv::Audience, ::dv::Delivery::Pushed, viewers)
DV_SPARSE(dv::Audience)
DV_FIELDS(dv::OverrideOf, target, viewer)
DV_SPARSE(dv::OverrideOf)
DV_FIELDS(dv::LiveSync, rate_hz, precision, types, viewers, viewers_mode, pad)
DV_DELIVERY(dv::LiveSync, ::dv::Delivery::Pushed, types, viewers)
DV_SPARSE(dv::LiveSync)
DV_FIELDS(dv::Access, grants, enforced, pad, listed)
DV_DELIVERY(dv::Access, ::dv::Delivery::Pushed, listed)
DV_SPARSE(dv::Access)
DV_FIELDS(dv::WriteDropped, target, write, type, op, reason, batch, pad)
DV_SPARSE(dv::WriteDropped)
DV_FIELDS(dv::BoardJoined, step)
DV_LOCAL(dv::BoardJoined)
DV_TAG(dv::Root)
DV_SPARSE(dv::Root)
DV_FIELDS(dv::StepRate, hz)
DV_SPARSE(dv::StepRate)
