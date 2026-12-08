#pragma once
#include "davinci/world.hpp"

// Components DaVinci itself needs. Code reads and writes them like any other component.
namespace dv {

// Where an element sits, relative to its parent; mask is a shape-mask payload, none for its bounds.
struct Placement {
    Vec3d pos;
    Quat rot;
    Vec3 scale{1, 1, 1};
    int32_t layer = 0;
    Vec3 bmin, bmax;
    Hash128 mask;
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

// One connected iPad's view of the board. Owned by that iPad.
struct Viewer {
    uint16_t device = 0;
    uint16_t slot = 0;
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

// Which viewers see the element. Mode 0: everyone except the slots in mask. Mode 1: only the slots in mask.
struct Audience {
    uint64_t mask[4] = {};
    uint32_t mode = 0;
    uint32_t pad = 0;
};

// Marks an element that holds per-viewer values: its components replace target's components for that viewer.
struct OverrideOf {
    Id target;
    uint16_t slot = 0;
    uint16_t pad[3] = {};
};

// High-frequency sync for this element: changed components go out every step at up to rate_hz, latest value only.
struct LiveSync {
    float rate_hz = 60;
    float precision = 0;
};

// Short-lived elements, such as other users' pens: synced live, never saved, deleted when their device disconnects.
struct Transient {};

// The board's step rate, set by code on the root; the node advances the board at this rate.
struct StepRate {
    float hz = 60;
};

constexpr uint16_t kNodeDevice = 0;
constexpr uint16_t kMaxViewers = 256;

// Registers the framework components in a fixed order, so every board numbers them the same way.
void register_framework(World& w);

inline Authority authority_of(World& w, Id id) {
    if (const Authority* a = w.get<Authority>(id)) return *a;
    return Authority{id.device(), 0, 0};
}

inline bool audience_allows(const Audience& a, uint16_t slot) {
    bool in = (a.mask[slot >> 6] >> (slot & 63)) & 1;
    return a.mode == 0 ? !in : in;
}

} // namespace dv

DV_FIELDS(dv::Placement, pos, rot, scale, layer, bmin, bmax, mask)
DV_FIELDS(dv::ElementRef, board, id)
DV_FIELDS(dv::Authority, device, pad, number)
DV_SPARSE(dv::Authority)
DV_FIELDS(dv::LogicOn, device, pad)
DV_SPARSE(dv::LogicOn)
DV_FIELDS(dv::RenderOn, method, pad)
DV_SPARSE(dv::RenderOn)
DV_FIELDS(dv::Viewer, device, slot, zoom, camera, screen, scale, caps, step_seen)
DV_SPARSE(dv::Viewer)
DV_FIELDS(dv::Connection, device, connected, pad, pad2, last_seen_step)
DV_SPARSE(dv::Connection)
DV_FIELDS(dv::Audience, mask, mode, pad)
DV_SPARSE(dv::Audience)
DV_FIELDS(dv::OverrideOf, target, slot, pad)
DV_SPARSE(dv::OverrideOf)
DV_FIELDS(dv::LiveSync, rate_hz, precision)
DV_SPARSE(dv::LiveSync)
DV_TAG(dv::Transient)
DV_SPARSE(dv::Transient)
DV_FIELDS(dv::StepRate, hz)
DV_SPARSE(dv::StepRate)
