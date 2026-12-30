#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/render/renderer.hpp"
#include "picture.hpp"

// dv.render on a node: draws the entities whose RenderOn names it, each into a surface of its own, and sends their pictures.
namespace dv::stream {

struct PicturesConfig {
    render::VulkanDevice* device = nullptr;
    // Null on a machine without a video encoder.
    Encoders* encoders = nullptr;
    std::unique_ptr<Passes> passes;
    // The scene's shaders, the ones every iPad draws text, ink and images with.
    Hash128 scene_cull, scene_draw;
    // The way into the stream the entity's StreamSink names; called once its picture is first drawn.
    std::function<std::unique_ptr<Records>(World&, Id)> open_stream;
};

// The entities that RenderOn puts on this node.
std::vector<Id> drawn_on_node(World& w);
// Why an entity that RenderOn puts on this node has no picture whatever the GPU does, or null. Only code gives it a way out: a StreamSink that names a stream of this node.
const char* unwired(World& w, Id id);
// The same for an entity that shows a stream which isn't there, whoever makes its pictures.
inline constexpr const char* kNoSource = "its StreamSink names no entity with a StreamSource, so no picture can come: wire it to a stream that is there";

// What a view shows of its machine's tree, in board units, and its pixels for each of them.
struct View {
    Id tree;
    Vec2d min, max;
    float zoom = 1, scale = 1;
    float density() const { return zoom * scale; }
    bool shows(Id machine, const WorldPlacement& at) const;
};
// Of every iPad whose link is up.
std::vector<View> views(World& w);

inline constexpr float kLeastRate = 0.1f;
// One that could not be drawn or taken is tried again after this.
inline constexpr float kTryAgainSeconds = 2;
// Of those that show a stream, the one its picture is made for: the one it was so far, so that another that comes changes nothing.
Id made_for(const std::vector<Id>& shown, Id so_far);
PictureStream settings_of(World& w, Id id);
Sending sending(const PictureStream& s, float steps_a_second, uint64_t counted);

class Pictures {
public:
    Pictures(World& w, const order::Index& order, PicturesConfig config);
    ~Pictures();
    Pictures(const Pictures&) = delete;
    Pictures& operator=(const Pictures&) = delete;

    // What dv.render runs: draws each picture some view shows into its stream, once for all entities that show the same stream.
    void render();
    // After steps that render() missed, whose changes it did not see.
    void look_again();

    // The picture an entity shows, or null while it has none.
    const Picture* picture(Id id) const;
    // Why an entity's picture could not be drawn or kept on the GPU the last time, or nothing.
    std::string failure(Id id) const;
    // Why nothing is drawn any more, or nothing.
    const std::string& stopped() const { return stopped_; }
    uint64_t drawings() const { return drawings_; }

private:
    // What a picture depends on besides the entity's other components: nothing of where the entity is.
    struct Look {
        Quat rot;
        Vec3 scale;
        Bounds bounds;
    };
    struct Part {
        Vec2d min, max;
    };
    struct Drawn {
        // The one drawn, of those that show the stream.
        Id id;
        std::unique_ptr<Picture> picture;
        Look look;
        Part part;
        View view;
        // The density its surface has: the view's, or less while it plays.
        double density = 0;
        // The density a view asks for, and since which step.
        float wanted = 0;
        uint64_t wanted_since = 0;
        bool changed = true, animated = false, refused = false;
        // Nothing shows it any more; it goes once its picture has ended.
        bool leaving = false;
        std::string failed;
        // The last steps it was drawn at, was in a view, and could not be drawn.
        uint64_t step = 0, seen = 0, failed_at = 0;
        // The steps in which a change waited for room, for its turn or for the last surface to be out.
        uint64_t waited = 0;
    };

    void note_changes();
    std::optional<View> seen_by(const std::vector<View>& all, const std::vector<Id>& shown, const WorldPlacement& at) const;
    void consider(uint64_t stream, const std::vector<Id>& shown, const std::vector<View>& all);
    void let_go(uint64_t stream, float rate);
    Part part_for(const WorldPlacement& at, const View& view) const;
    double density_for(const Drawn& d, const Part& part, const View& view, const Sending& how) const;
    bool needs_surface(Drawn& d, const Look& look, const WorldPlacement& at, const View& view, bool seen, const Sending& how) const;
    bool begin_surface(Id id, Drawn& d, const Look& look, const WorldPlacement& at, const View& view, const Sending& how);
    void draw(Id id, Drawn& d, const WorldPlacement& at, const Sending& how);
    bool make_target(uint32_t width, uint32_t height);
    bool uses_time(Id id);
    const Drawn* drawn(Id id) const;
    void tell(Id id, const std::string& why);
    void fail(Id id, Drawn& d, const std::string& why);

    World& w_;
    PicturesConfig config_;
    render::VulkanDevice& device_;
    render::Renderer renderer_;
    // By the stream each goes into.
    std::unordered_map<uint64_t, Drawn> drawn_;
    std::unordered_map<Hash128, bool, Hash128Hash> timed_;
    // Every drawing goes through this one texture, one after another.
    render::DeviceHandle target_ = render::kNoHandle;
    uint32_t target_width_ = 0, target_height_ = 0;
    uint64_t drawings_ = 0;
    std::string stopped_;
};

} // namespace dv::stream
