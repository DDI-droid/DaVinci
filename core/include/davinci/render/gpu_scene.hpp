#pragma once
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/lib/surface_stream.hpp"
#include "davinci/render/atlas.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/device.hpp"
#include "davinci/render/draw_order.hpp"
#include "davinci/spatial.hpp"
#include "davinci/steady.hpp"

namespace dv::input {
class Picking;
}

// Item-maker elements become ordered quads drawn by one kind-branching instances description.
namespace dv::render {

class Smoothing;

enum class ItemKind : uint32_t { Outline = 0, Image = 1 };

// Whether what an entity is drawn from is on the device: not yet, or never, for which there is an error.
enum class OnDevice : uint8_t { All, Coming, Never };

// Quad data: local rect, shape coordinates, premultiplied working-space colour, kind, atlas offset and element slot.
struct Item {
    Vec4 rect;
    Vec4 shape;
    Vec4 color;
    uint32_t kind = 0, atlas = 0, element = 0, pad = 0;
};

// The scene's counts, as shaders read them.
struct SceneData {
    uint32_t items = 0, segments = 0, elements = 0, pad = 0;
};

static_assert(sizeof(Item) == 64 && sizeof(SceneData) == 16);

// Draw-order range for one indirect draw, with its first key and optional image element.
struct Segment {
    uint32_t begin = 0, end = 0;
    DrawKey first;
    Id image;
};

// What a node drew of an entity, in a texture of this device.
struct NodePicture {
    DeviceHandle texture = kNoHandle;
    surface::Surface surface;
    // The board step it shows.
    uint64_t step = 0;
};

// Until when an update makes what came from elsewhere, and the place on the board whose surroundings come first.
struct MakingTime {
    std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max();
    Vec2d around;
    // What the screen shows of the board; none when one entity is drawn alone.
    std::optional<Box2> shown;
};

// The area over an entity's box while its own look is on its way or can't be drawn, in sRGB.
constexpr Vec4 kPlainLook{0.91f, 0.91f, 0.92f, 1};

// Where an item maker puts one element's items.
class ItemBuilder {
public:
    // With a loader, for an entity whose outline may be encoded beside the frame; one that isn't needed at once leaves some room in the atlas.
    explicit ItemBuilder(Atlas& atlas, Id entity = {}, Loader* beside = nullptr, bool at_once = true)
        : atlas_(atlas), entity_(entity), beside_(beside), at_once_(at_once), turned_away_(atlas.turned_away()) {}
    Atlas& atlas() { return atlas_; }
    // The blob of a closed outline; Waiting while it is encoded beside the frame, after which the entity is made again.
    Lookup encoded(std::vector<Vec2> points);
    // An item covering an atlas blob, which it holds while it lives; nothing when the blob is not Ready or the rect is empty.
    void outline(Vec4 rect, Vec4 shape, const Lookup& blob, Vec4 color);
    // An item showing the element's image across `rect`, drawn in a segment of its own.
    void image(Vec4 rect, Vec4 color);
    // The plain look over an entity's whole box; those of any size share one outline.
    void area(const Bounds& box);
    // Something the items need isn't here yet: they are made again once it is, and until then the entity keeps those it has.
    void wait() { waiting_ = true; }

    std::vector<Item> items;
    std::vector<AtlasKey> held;
    bool has_image = false, has_area = false;
    bool waiting() const { return waiting_; }
    // Whether some of it waits because the atlas has no room.
    bool no_room() const { return atlas_.turned_away() != turned_away_; }

private:
    Atlas& atlas_;
    Id entity_;
    Loader* beside_;
    bool at_once_, waiting_ = false;
    uint64_t turned_away_;
};

// Turns one element into items; the renderer registers the library's kinds, and agent code may add its own.
using ItemMaker = std::function<void(World& w, Id id, ItemBuilder& out)>;

class GpuScene {
public:
    // With the hit tests' index, it holds only what NearView says is near what the screen shows; without it, all that is on the board.
    GpuScene(World& w, const order::Index& order, const input::Picking* places = nullptr);
    ~GpuScene();
    GpuScene(const GpuScene&) = delete;
    GpuScene& operator=(const GpuScene&) = delete;

    // Register or replace a type's maker and the components that retrigger it.
    void add_maker(std::string type, ItemMaker maker, std::vector<std::string> also = {});
    // Whether an entity's image is on the device, for whoever draws the images, and whether it is wanted before the others; without it each is.
    std::function<OnDevice(Id, bool first)> image_here;
    // The component types that have makers, sorted.
    std::vector<std::string> kinds() const;

    // From the first call on, what another machine moves is drawn on its way between the places it sent: here, at this time in seconds of a steady clock.
    void show_at(double seconds);
    // Where an entity is drawn: at its place on the board or on its way there; null without one.
    const WorldPlacement* drawn_at(Id id) const;
    // Selects the one view whose screen descendants can be drawn.
    void select_view(Id view);
    bool screen_entity(Id id) const;
    // The board step that is drawn, for the input made on what it shows.
    uint64_t shown_step() const;
    // The same with the part of the next step that has passed, for what plays.
    double shown_time() const;

    struct Near {
        Box2 comes, goes;
        bool operator==(const Near& o) const { return std::memcmp(this, &o, sizeof(o)) == 0; }
    };
    Near near_boxes(const Box2& shown) const;
    bool uses_distances() const { return near_.has_value(); }
    void file_view(const Box2& shown);

    // Has the entity's items made again before all else that waits for time.
    void make_next(Id id) { next_.push_back(id); }
    // Whether such a component of an entity with a description of its own was changed on this machine since the last update.
    bool changed_here(Id id, std::string_view component) const;
    // Draws an entity as its kind is, although it has a description of its own; for one that can't be drawn by it.
    void set_plain(Id id, bool on);

    // From the next update on, draws an entity as this picture, in its own place and order; the texture stays the caller's.
    void show_picture(Id id, const NodePicture& picture);
    // The picture an entity is drawn as; null once this device draws it itself again, which it does when RenderOn says so and all it needs is here.
    const NodePicture* picture(Id id) const;
    void drop_picture(Id id);
    // Draws the entity's own look again, and the picture until that is made or there is none; one shown after this stays.
    void let_picture_go(Id id);
    // Whether the entity has a look that isn't made here, and whose reason goes before its image's.
    bool has_own_look(Id id) const;
    // Whether RenderOn says that this device draws the entity.
    bool belongs_here(Id id, uint32_t methods) const;
    // Whether it does: also one that a node draws, as long as there is no picture of it, or that one is to go.
    bool draws(Id id, uint32_t methods) const;

    // Brings items, element records and draw order up to date for the entities drawn by `methods`, one bit per RenderMethod; what the time isn't enough for keeps its look until a later update.
    void update(uint32_t methods, const MakingTime& time = {});
    // The draw order cut into runs, around every key in `others` (sorted in draw order) and around each image.
    std::vector<Segment> segments(std::span<const DrawKey> others) const;
    // One entity's own run, or none when the scene has no items of it.
    std::vector<Segment> segments_of(Id only) const;
    // Items over the whole board until the next call, each with a record of its own: this device's own lines.
    void draw_over(const ItemBuilder& made, std::span<const ElementData> records);

    const std::vector<Item>& items() const { return items_; }
    const std::vector<ElementData>& elements() const { return elements_; }
    // Item indices in draw order: each entity's items together, entities in draw order; free places between them name an item that no view shows.
    const std::vector<uint32_t>& order() const { return order_; }
    size_t size() const { return members_.size(); }
    size_t pending_near() const { return came_.size(); }
    uint64_t queue_scans() const;
    size_t pending_eviction_scan() const { return to_look_at_; }
    bool pending_work() const;
    uint32_t items_drawn() const { return items_placed_ + over_.count; }
    // Whether something the entity's items need had not arrived at the last update.
    bool waits(Id id) const { return waiting_.contains(id.v); }
    Atlas& atlas() { return atlas_; }

    // What was written since the last call, for the device copies.
    std::vector<std::pair<uint32_t, uint32_t>> take_items_written();
    std::vector<std::pair<uint32_t, uint32_t>> take_elements_written();
    std::vector<std::pair<uint32_t, uint32_t>> take_order_written();

private:
    // An entity's place in draw order, and its items.
    struct Placed {
        DrawKey key;
        uint32_t slot = 0, first = 0, count = 0;
        bool image = false;
        bool operator==(const Placed&) const = default;
    };
    // Where an entity was and where it goes; empty before it comes and once it is gone.
    struct Move {
        Placed from, to;
    };
    // An entity the scene draws: its record slot, its items, the blobs they hold, and how the order has it.
    struct Member {
        uint32_t slot = 0, first = 0, count = 0;
        std::vector<AtlasKey> held;
        bool image = false, area = false;
        Placed placed;
    };
    // Some entities that follow each other in draw order, and the places of the order they have: those of their items, then free ones.
    struct Block {
        uint32_t begin = 0, room = 0, items = 0;
        std::vector<Placed> placed;
        bool images = false;
    };
    struct Maker {
        ItemMaker make;
        std::vector<std::string> also;
    };
    struct FromNode {
        NodePicture picture;
        bool leaving = false;
    };
    struct Pools;

    void observe(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void make_in_time(Id id);
    void follow(const Box2& shown);
    void line_up(std::chrono::steady_clock::time_point until);
    bool is_far(Id id) const;
    bool in_shown(Id id) const;
    void let_go(const MakingTime& time, const std::unordered_set<uint64_t>& made, const std::unordered_set<uint64_t>& moved);
    Member* member(Id id) const;
    const ItemMaker* maker_for(Id id) const;
    RenderMethod method_of(Id id) const;
    bool drawn_here(Id id) const;
    bool make(Id id, bool first, ItemBuilder& out);
    void remake(Id id, bool first, Loader* beside);
    void refresh(Id id, Member& m);
    void write(Id id, Member& m, const WorldPlacement& at);
    void remove(Id id);
    void place();
    size_t block_of(const DrawKey& key) const;
    void put_in_order(const Placed& p);
    void take_from_order(const Placed& p);
    void make_room(size_t block);
    void lay_out(size_t first, size_t end);
    void write_block(size_t block);
    uint32_t unseen_item();
    void order_over();

    World& w_;
    const order::Index& order_index_;
    const input::Picking* places_;
    // What is near the view since it was given one, what came near and isn't lined up yet, and the entity's record that was looked at last for whether it goes, of so many still to be looked at.
    struct NearTiles { Box2 box; Vec2d size; };
    std::optional<Near> near_;
    std::optional<Box2> shown_;
    std::deque<NearTiles> came_;
    std::deque<Id> in_view_;
    bool view_dirty_ = false;
    uint64_t room_seen_ = 0;
    size_t looked_at_ = 0, to_look_at_ = 0;
    // The system that follows the world for this scene; a second scene of the world has one of its own, "dv.scene.2".
    std::string system_ = "dv.scene";
    std::map<std::string, Maker> makers_;
    std::unordered_set<TypeId> watched_;
    SteadyMap<uint64_t, std::unique_ptr<Member>> members_;
    std::unordered_map<uint64_t, FromNode> pictures_;
    std::unordered_set<uint64_t> to_make_, to_refresh_, moved_, waiting_;
    std::deque<Id> next_;
    std::set<std::pair<uint64_t, TypeId>> changed_here_;
    std::unordered_set<uint64_t> plain_;
    std::vector<Item> items_;
    std::vector<ElementData> elements_;
    std::vector<uint32_t> order_;
    std::vector<Block> blocks_;
    // What the order doesn't have yet.
    std::vector<Move> moves_;
    std::optional<uint32_t> unseen_;
    // What is drawn over the board, its items after the board's in the order, and the slots of its records.
    Member over_;
    uint32_t board_items_ = 0, items_placed_ = 0;
    std::unique_ptr<Pools> pools_;
    std::unique_ptr<Smoothing> smoothing_;
    Atlas atlas_;
    Id view_;
    mutable std::optional<WorldPlacement> screen_at_;
    uint32_t methods_ = 0;
    uint64_t ranks_seen_ = 0;
    bool started_ = false;
};

// The library's kinds: text glyphs and ink outlines from the atlas, images in segments of their own.
void add_ready_made_makers(GpuScene& scene);

// The instances description that culls through `cull` (scene_cull.slang) and draws through `draw` (scene.slang).
Description scene_description(Hash128 cull, Hash128 draw, std::vector<std::string> kinds);

// The entry points of scene_cull.slang, scene.slang, video.slang and model.slang together, each with Metal code of its own.
constexpr uint32_t kSceneEntries = 12;

// The library's shader records, on each iPad's board entity: that iPad draws its scene with the first two, and makes videos into pictures with the third.
struct SceneShaders {
    Hash128 cull, draw, video;
    // The description of every model that has none of its own.
    Hash128 models;
    // The Metal code those records name, so an iPad keeps it with its board.
    Hash128 msl[kSceneEntries];
};

// Names them on every iPad's board entity, now and when pairing makes one, and keeps their payloads; for the main node. The problem, or empty.
std::string share_scene(World& w, Hash128 cull, Hash128 draw, Hash128 video, Hash128 model);

} // namespace dv::render

DV_FIELDS(dv::render::SceneShaders, cull, draw, video, models, msl)
DV_SPARSE(dv::render::SceneShaders)
