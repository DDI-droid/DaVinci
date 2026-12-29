#include "lasso_lines.hpp"

#include <cmath>
#include <optional>
#include <span>
#include <vector>

#include "davinci/lib/lasso.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"

namespace dv::render {

namespace {

// Screen points: how thick both lines are, and the loop's dashes and gaps.
constexpr double kThick = 1.5, kDash = 6, kGap = 4;
// iPadOS's blue.
constexpr Vec4 kBlue{0, 0.478f, 1, 1};
// A line one long and one thick, which each piece turns and stretches.
constexpr Vec4 kPieceBox{0, -0.5f, 1, 0.5f};
constexpr Vec2 kPiece[] = {{kPieceBox.x, kPieceBox.y}, {kPieceBox.z, kPieceBox.y}, {kPieceBox.z, kPieceBox.w}, {kPieceBox.x, kPieceBox.w}};

double distance(Vec2d a, Vec2d b) { return std::hypot(b.x - a.x, b.y - a.y); }

Vec2d between(Vec2d a, Vec2d b, double share) { return {a.x + (b.x - a.x) * share, a.y + (b.y - a.y) * share}; }

// Lines as straight pieces, equally thick on the screen at any zoom.
class Lines {
public:
    Lines(Atlas& atlas, double zoom) : made(atlas), color_(working_colour(kBlue)), point_(zoom > 0 ? 1 / zoom : 1) {}

    // From the line's first point on, so that its dashes stay where they are while it grows.
    void dashed(std::span<const Vec2d> line) {
        if (line.empty()) return;
        Vec2d start = line.front();
        bool drawn = true;
        double left = kDash * point_;
        for (size_t i = 1; i < line.size(); ++i) {
            const double length = distance(line[i - 1], line[i]);
            double at = 0;
            while (length - at > left) {
                at += left;
                const Vec2d end = between(line[i - 1], line[i], at / length);
                if (drawn) straight(start, end);
                start = end;
                drawn = !drawn;
                left = (drawn ? kDash : kGap) * point_;
            }
            left -= length - at;
        }
        if (drawn) straight(start, line.back());
    }

    void frame(const Box2& box) {
        if (box.empty()) return;
        const double corner = kThick * point_ / 2;
        for (const double y : {box.min.y, box.max.y}) straight({box.min.x - corner, y}, {box.max.x + corner, y});
        for (const double x : {box.min.x, box.max.x}) straight({x, box.min.y}, {x, box.max.y});
    }

    ItemBuilder made;
    std::vector<ElementData> records;

private:
    void straight(Vec2d from, Vec2d to) {
        const double length = distance(from, to);
        if (!piece_) piece_ = made.atlas().outline(content_hash(kPiece, sizeof(kPiece)), kPiece);
        if (piece_->found != Found::Ready || length <= 0) return;
        WorldPlacement at;
        at.pos = {from.x, from.y, 0};
        at.rot = input::turn(float(std::atan2(to.y - from.y, to.x - from.x)));
        at.scale = {float(length), float(kThick * point_), 1};
        made.outline(kPieceBox, piece_->blob->box, *piece_, color_);
        records.push_back(element_data(Id{}, at, Bounds{}));
    }

    std::optional<Lookup> piece_;
    Vec4 color_;
    double point_;
};

} // namespace

void draw_lasso(World& w, GpuScene& scene, double zoom) {
    Lines lines(scene.atlas(), zoom);
    w.query<const ViewState>().each([&](Id view, const ViewState&) {
        if (!machines::in_own_tree(w, view)) return;
        if (const input::LassoLoop* loop = w.get<input::LassoLoop>(view); loop && !loop->closed) lines.dashed({loop->points, loop->count});
        lines.frame(input::selection_frame(w, view, zoom, [&](Id id) { return scene.drawn_at(id); }));
    });
    scene.draw_over(lines.made, lines.records);
}

} // namespace dv::render
