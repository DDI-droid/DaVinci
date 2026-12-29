#pragma once
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// The render description: a render graph as data, executed the same way by the Vulkan and the Metal backend.
namespace dv::render {

constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kDescriptionMagic = 0x44525644; // "DVRD"
constexpr uint32_t kDescriptionVersion = 2;

// Limits a decoded description must stay within, so data from a peer cannot exhaust memory.
constexpr uint32_t kMaxResources = 256;
constexpr uint32_t kMaxPipelines = 64;
constexpr uint32_t kMaxPasses = 64;
constexpr uint32_t kMaxCommands = 1024;
constexpr uint32_t kMaxBinds = 32;
constexpr uint32_t kMaxAttachments = 8;
constexpr uint32_t kMaxNames = 32;
constexpr uint32_t kMaxNameBytes = 128;
constexpr uint32_t kMaxConstantBytes = 64 << 10;
constexpr uint64_t kMaxBufferBytes = uint64_t(1) << 30;
constexpr uint32_t kMaxTexturePixels = 16384;

// The last is of pictures that come from a node, never of a description's own resources.
enum class Format : uint8_t { RGBA8Unorm, RGBA16Float, RGBA32Float, R8Unorm, R16Float, R32Float, RG16Float, RG32Float, R32Uint, Depth32Float, RGBA8Srgb };

// The working colour space: linear light, Display P3 primaries, premultiplied alpha, in half floats.
constexpr Format kWorkingFormat = Format::RGBA16Float;

enum class Kind : uint8_t { Buffer, Texture, Sampler };

// Where a resource's contents come from.
enum class Origin : uint8_t {
    Transient,  // made for one rendering; its contents start undefined
    Persistent, // kept for the element while this device draws it, starting zeroed; local, never synced or saved
    Constant,   // bytes the description holds
    World,      // bound from the world each rendering
};

// What a world resource is bound to; the scene's sources are for instances descriptions only.
enum class Source : uint8_t {
    Target,        // the colour target the element draws into
    View,          // ViewData of the viewer drawn for
    Time,          // TimeData of the board
    Element,       // ElementData of the element (element scope)
    Component,     // the bytes of the element's component `type` (element scope)
    Payload,       // field `field` of component `type` through view `view`: the element's, or a segment's own element's
    Instances,     // the scene's item records, one per quad drawn
    TextureSource, // the element's texture source
    Elements,      // the scene's element records, ElementData each
    Order,         // the scene's item indices in draw order
    Segments,      // the first and end draw-order positions of each segment
    Counts,        // SceneData: items, segments and elements in the scene
    Atlas,         // the outline atlas's texels
};

struct WorldBinding {
    Source source = Source::Target;
    std::string type;
    std::string field;
    std::string view;
};

// A texture's size: a share of the target's size, or pixels.
struct Extent {
    bool relative = true;
    float width = 1, height = 1;
};

enum class Filter : uint8_t { Linear, Nearest };
enum class Address : uint8_t { Clamp, Repeat, Mirror };

struct Resource {
    std::string name;
    Kind kind = Kind::Buffer;
    Origin origin = Origin::Transient;
    Format format = kWorkingFormat;
    Extent extent;
    // A buffer holds `bytes`, plus `per_instance` bytes per item and `per_segment` bytes per segment drawn.
    uint64_t bytes = 0;
    uint32_t per_instance = 0;
    uint32_t per_segment = 0;
    Filter filter = Filter::Linear;
    Address address = Address::Clamp;
    std::vector<std::byte> data;
    WorldBinding world;
};

enum class Topology : uint8_t { Triangles, TriangleStrip, Lines, LineStrip, Points };
// Colours are premultiplied: Over is src + dst * (1 - src.a).
enum class Blend : uint8_t { Over, Add, Replace };
enum class Cull : uint8_t { None, Back, Front };
enum class Depth : uint8_t { Off, Test, TestWrite };

// A render pipeline names a vertex and a fragment entry point; a compute pipeline names a compute one.
struct Pipeline {
    Hash128 shader;
    std::string vertex, fragment, compute;
    Topology topology = Topology::Triangles;
    Blend blend = Blend::Over;
    Cull cull = Cull::None;
    Depth depth = Depth::Off;
    bool is_compute() const { return !compute.empty(); }
};

enum class Action : uint8_t { Draw, DrawIndexed, Dispatch };

// What a count is measured from: itself, the items drawn, the target's width or height in pixels, or the segments.
enum class Basis : uint8_t { Constant, Instances, TargetWidth, TargetHeight, Segments };

// A constant `value`, or its basis divided by `value`, rounded up.
struct Count {
    Basis basis = Basis::Constant;
    uint32_t value = 0;
    static Count of(uint32_t n) { return {Basis::Constant, n}; }
    static Count instances(uint32_t per = 1) { return {Basis::Instances, per}; }
    static Count target_width(uint32_t per = 1) { return {Basis::TargetWidth, per}; }
    static Count target_height(uint32_t per = 1) { return {Basis::TargetHeight, per}; }
    static Count segments(uint32_t per = 1) { return {Basis::Segments, per}; }
};

// A shader parameter, by name, takes a resource.
struct Bind {
    std::string param;
    uint32_t resource = kNone;
};

// Draw counts are vertices and instances, dispatch counts groups; indirect and per-segment counts come from a buffer.
struct Command {
    Action action = Action::Draw;
    uint32_t pipeline = kNone;
    std::vector<Bind> binds;
    Count count[3] = {Count::of(0), Count::of(1), Count::of(1)};
    uint32_t indices = kNone;
    uint32_t indirect = kNone;
    uint32_t indirect_offset = 0;
    bool per_segment = false;
};

enum class Load : uint8_t { Keep, Clear, Discard };

struct Attachment {
    uint32_t resource = kNone;
    Load load = Load::Keep;
    Vec4 clear{};
};

enum class PassKind : uint8_t { Render, Compute };

struct Pass {
    std::string name;
    PassKind kind = PassKind::Render;
    std::vector<Attachment> color;
    Attachment depth;
    std::vector<Command> commands;
};

// Element: drawn once for each element carrying it. Instances: drawn once for all elements matching `query`.
enum class Scope : uint8_t { Element, Instances };

struct Description {
    Scope scope = Scope::Element;
    std::vector<std::string> query;
    std::vector<std::string> instance_data;
    std::vector<Resource> resources;
    std::vector<Pipeline> pipelines;
    std::vector<Pass> passes;
};

// Render features a device reports and a description needs; a description a device lacks one for is refused by name.
enum Feature : uint32_t {
    kFeatureCompute = 1u << 0,
    kFeatureIndirect = 1u << 1,
    kFeatureDepth = 1u << 2,
    kFeatureFloat32Targets = 1u << 3,
    kFeaturePersistent = 1u << 4,
    kFeatureTextureSource = 1u << 5,
};
constexpr uint32_t kAllFeatures = (1u << 6) - 1;

uint32_t features(const Description& d);
// The names of the features in `needed` missing from `supported`, comma separated; empty when none.
std::string missing_features(uint32_t needed, uint32_t supported);
// The payload views a description reads payloads through; a device must know each of them.
std::vector<std::string> payload_views(const Description& d);

// The first problem found, or empty when the description is well formed.
std::string validate(const Description& d);

std::vector<std::byte> encode(const Description& d);
// Decodes and validates; on failure returns nothing and says why.
std::optional<Description> decode(std::span<const std::byte> bytes, std::string* error = nullptr);

// Stores the encoded description as a payload; the same description always has the same hash.
Hash128 put(World& w, const Description& d);
std::optional<Description> get(World& w, Hash128 h, std::string* error = nullptr);

uint32_t find_resource(const Description& d, std::string_view name);

} // namespace dv::render

namespace dv {

// The element's render description; without one, the description registered for its kind draws it.
struct RenderDescription {
    Hash128 description;
    // How far the drawing reaches from its origin, which gives its entity's Bounds; zero leaves them to whoever sets them.
    Vec2 size;
};

// Why a machine can't draw an entity by its description, so it shows there as if it had none, or why no picture of it comes from another machine; for its author, written once by the machine that finds out.
struct RenderFailure {
    // The low half of the description's hash; 0 when the description isn't why.
    uint64_t description = 0;
    char why[248] = {};
};

// How the reason begins when it is the main node's and not the entity's.
inline constexpr const char* kDrawsNothing = "the main node draws nothing for the iPads: ";

} // namespace dv

DV_FIELDS(dv::RenderDescription, description, size)
DV_DELIVERY(dv::RenderDescription, ::dv::Delivery::Pushed, description)
DV_SPARSE(dv::RenderDescription)
DV_FIELDS(dv::RenderFailure, description, why)
DV_SPARSE(dv::RenderFailure)
