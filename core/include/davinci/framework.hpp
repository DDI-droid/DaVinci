#pragma once
#include <cmath>

#include "davinci/input.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/world.hpp"

// Components DaVinci itself needs. Code reads and writes them like any other component.
namespace dv {

// Where an element sits relative to its parent; order is its fractional index within its layer (dv::order).
struct Placement {
    Vec3d pos;
    Quat rot;
    Vec3 scale{1, 1, 1};
    int32_t layer = 0;
    uint8_t order[16] = {};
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

enum class RenderMethod : uint8_t { IPadNative = 0, NodeEncode = 1, VulkanHook = 2, Process = 3, None = 4 };

// How the element reaches the screen; absent means drawn natively on the iPad.
struct RenderOn {
    RenderMethod method = RenderMethod::IPadNative;
    uint8_t pad[3] = {};
};

// An address a machine can be reached at: IPv6, or IPv4 as ::ffff:a.b.c.d, and a port.
struct NetAddress {
    uint8_t ip[16] = {};
    uint16_t port = 0;
    uint8_t pad[2] = {};
};

constexpr size_t kMaxAddresses = 8;

// A machine's addresses: its interfaces' with its port, then the one its router's port mapping reports. Written only by the machine.
struct Addresses {
    NetAddress list[kMaxAddresses];
    uint8_t count = 0;
    uint8_t pad[3] = {};
};

// The SHA-256 of a machine's public key, which every connection to it proves. Written by the main node's pairing system.
struct MachineKey {
    uint8_t sha256[32] = {};
};

// The DaVinci commit a machine runs, in hex. Written by the main node's pairing system from the machine's first message.
struct Version {
    char commit[40] = {};
};

enum class ProcessorType : uint8_t { None = 0, X64 = 1, Arm64 = 2 };

// The processor of a machine, which code that goes there is compiled for. Each machine writes its own.
struct Processor {
    ProcessorType type = ProcessorType::None;
};

// Marks a machine element that is an iPad and keeps today's TCP pairing key, zero for a machine paired over the network.
struct IPad { uint64_t id = 0; };

// Marks a machine element that is a node.
struct Node {};

// Marks the main node's machine element, always the first id of device 0.
struct MainNode {};

// What a machine says it is in its first message.
enum class MachineKind : uint8_t { None = 0, IPad = 1, Node = 2 };

// One end of a connection, in its machine's tree: everything that machine needs to reach the peer. Written by the main node.
struct Connection {
    Id peer;
    uint8_t key[32] = {};
    NetAddress addresses[kMaxAddresses];
    uint8_t address_count = 0;
    uint8_t dials = 0; // This end's machine dials; the peer's end waits for it.
    uint8_t pad[6] = {};
};

// Failed: the last attempt failed for the reason given, and the network keeps trying while the end exists.
enum class ConnectionStatus : uint8_t { Connecting = 0, Up = 1, Down = 2, Failed = 3 };

// How this machine's end of a connection is doing, with the path in use. Written only by that machine's network system.
struct ConnectionState {
    ConnectionStatus status = ConnectionStatus::Connecting;
    uint8_t pad[3] = {};
    uint32_t rtt_us = 0;
    NetAddress local;
    NetAddress peer;
    char reason[112] = {};
};

// Raised on the main node's machine element when a machine's connection to it says what the machine is.
struct MachineArrived {
    uint8_t key[32] = {};
    MachineKind kind = MachineKind::None;
    char commit[40] = {};
    uint8_t pad[7] = {};
};

// The main node's machine element: the first id of device 0.
inline constexpr Id kMainMachine(uint16_t(0), 1);

// Marks an input source part.
struct InputSource {};

// The input category a part produces.
struct InputCategory { input::Source category = input::Source::Finger; };

enum class InputBindingTarget : uint8_t { Element, Focus, UnderPointer };

// Where this source part sends its input.
struct InputBinding {
    Id element;
    InputBindingTarget target = InputBindingTarget::Element;
    uint8_t pad[7] = {};
};

// On the Pencil's entity while the Pencil touches or hovers: its newest sample, written once a step by its iPad, and only there unless LiveSync on the entity asks for it.
struct PencilPosition {
    // On the board.
    Vec2d at;
    // The topmost entity there, or the board; while the Pencil touches, the one it went down on.
    Id under;
    // Below 0 where none is measured, as while it hovers.
    float pressure = -1;
    float altitude = 0, azimuth = 0;
    uint8_t touching = 0;
    uint8_t pad[3] = {};
};

// Marks a part that provides output.
struct OutputPort {};

// A screen's display characteristics.
struct Screen {
    Vec2 size;
    float scale = 1;
    float refresh_hz = 60;
    render::Primaries colour = render::kDisplayP3;
};

// The view shown by this screen.
struct ScreenView { Id view; };

// What a view displays: the board camera, or one fullscreen element.
struct ViewState {
    Vec3d camera;
    float zoom = 1;
    Id fullscreen;
};

// High-frequency sync: which components (a list of board type numbers, none for all), how often, how precisely.
struct LiveSync {
    float rate_hz = 60;
    float precision = 0;
    Hash128 types;
};

// Marks the board's root, which holds the board's settings.
struct Root {};

// On a machine's entity, saved, never synced: how far this world holds the other side's steps, and the ranges of ids it holds back until their bytes are here.
struct SyncCursor {
    uint64_t run = 0;
    uint64_t step = 0;
    uint64_t held_first[8] = {};
    uint64_t held_last[8] = {};
    bool operator==(const SyncCursor&) const = default;
};

// On the main node, on an element of a machine's tree, saved and never synced: the step of the main node's last change to its place and to each component; older component changes fold into rest.
struct MainChanges {
    uint64_t place = 0;
    uint64_t rest = 0;
    uint32_t types[6] = {};
    uint64_t steps[6] = {};
};

// Raised on a machine's element once its tree holds the main node's copy and is live: the main node's step it joined at.
struct BoardJoined {
    uint64_t step = 0;
};

// The board's step rate, set by code on the root; the main node steps the board at this rate, and says it on every iPad's board.
struct StepRate {
    float hz = 60;
};

// How often a machine's sync sends, set by the main node on the machine's element; absent or zero, every step.
struct SyncRate {
    float hz = 0;
};

// On an iPad's machine entity, set by code: how far from what its screen shows an entity comes to be drawn from the GPU's memory, and how far it goes again, in screens on each side; the defaults when absent.
struct NearView {
    float comes = 1, goes = 2;
};

// On a machine's element, written by the main node as the machine joins: past every id it has had from the machine's device, deleted ones included; the machine numbers on from there.
struct NextId {
    uint64_t counter = 0;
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

// How often the main node steps the board, or the given default until that is known.
float steps_per_second(World& w, float fallback = 60);
// How often this machine steps: the main node as often as the board, an iPad as often as its display shows frames, any other the given default.
float own_steps_per_second(World& w, float fallback = 60);

// A sorted, deduplicated list of 64-bit values stored as a payload; none for an empty list.
Hash128 sorted_list(World& w, std::vector<uint64_t> values);

// Syncs the element live in one call; types are this world's type numbers, none for every component.
void live_sync(World& w, Id id, float rate_hz = 60, float precision = 0, std::span<const TypeId> types = {});

} // namespace dv

DV_FIELDS(dv::Placement, pos, rot, scale, layer, order, mask)
DV_FIELDS(dv::Bounds, min, max)
DV_FIELDS(dv::ElementRef, board, id)
DV_FIELDS(dv::RenderOn, method, pad)
DV_SPARSE(dv::RenderOn)
DV_FIELDS(dv::NetAddress, ip, port, pad)
DV_FIELDS(dv::Addresses, list, count, pad)
DV_SPARSE(dv::Addresses)
DV_FIELDS(dv::MachineKey, sha256)
DV_SPARSE(dv::MachineKey)
DV_FIELDS(dv::Version, commit)
DV_SPARSE(dv::Version)
DV_FIELDS(dv::Processor, type)
DV_SPARSE(dv::Processor)
DV_FIELDS(dv::IPad, id)
DV_SPARSE(dv::IPad)
DV_TAG(dv::Node)
DV_SPARSE(dv::Node)
DV_TAG(dv::MainNode)
DV_SPARSE(dv::MainNode)
DV_FIELDS(dv::Connection, peer, key, addresses, address_count, dials, pad)
DV_SPARSE(dv::Connection)
DV_FIELDS(dv::ConnectionState, status, pad, rtt_us, local, peer, reason)
DV_SPARSE(dv::ConnectionState)
DV_FIELDS(dv::MachineArrived, key, kind, commit, pad)
DV_LOCAL(dv::MachineArrived)
DV_TAG(dv::InputSource)
DV_SPARSE(dv::InputSource)
DV_FIELDS(dv::InputCategory, category)
DV_SPARSE(dv::InputCategory)
DV_FIELDS(dv::InputBinding, element, target, pad)
DV_SPARSE(dv::InputBinding)
DV_FIELDS(dv::PencilPosition, at, under, pressure, altitude, azimuth, touching, pad)
DV_SPARSE(dv::PencilPosition)
DV_TAG(dv::OutputPort)
DV_SPARSE(dv::OutputPort)
DV_FIELDS(dv::Screen, size, scale, refresh_hz, colour)
DV_SPARSE(dv::Screen)
DV_FIELDS(dv::ScreenView, view)
DV_SPARSE(dv::ScreenView)
DV_FIELDS(dv::ViewState, camera, zoom, fullscreen)
DV_SPARSE(dv::ViewState)
DV_FIELDS(dv::LiveSync, rate_hz, precision, types)
DV_DELIVERY(dv::LiveSync, ::dv::Delivery::Pushed, types)
DV_SPARSE(dv::LiveSync)
DV_FIELDS(dv::SyncCursor, run, step, held_first, held_last)
DV_FIELDS(dv::MainChanges, place, rest, types, steps)
DV_SPARSE_LOCAL_SAVED(dv::MainChanges)
DV_FIELDS(dv::BoardJoined, step)
DV_LOCAL(dv::BoardJoined)
DV_SPARSE_LOCAL_SAVED(dv::SyncCursor)
DV_TAG(dv::Root)
DV_SPARSE(dv::Root)
DV_FIELDS(dv::StepRate, hz)
DV_SPARSE(dv::StepRate)
DV_FIELDS(dv::SyncRate, hz)
DV_SPARSE(dv::SyncRate)
DV_FIELDS(dv::NearView, comes, goes)
DV_SPARSE(dv::NearView)
DV_FIELDS(dv::NextId, counter)
DV_SPARSE(dv::NextId)
