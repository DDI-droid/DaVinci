#include "lasso_lines.hpp"

#include <algorithm>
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

// Screen points; shorter dashes would only make more of them.
constexpr float kShortestDash = 1;
// A line one long and one thick, which each piece turns and stretches.
constexpr Vec4 kPieceBox{0, -0.5f, 1, 0.5f};
constexpr Vec2 kPiece[] = {{kPieceBox.x, kPieceBox.y}, {kPieceBox.z, kPieceBox.y}, {kPieceBox.z, kPieceBox.w}, {kPieceBox.x, kPieceBox.w}};

double distance(Vec2d a, Vec2d b) { return std::hypot(b.x - a.x, b.y - a.y); }

Vec2d between(Vec2d a, Vec2d b, double share) { return {a.x + (b.x - a.x) * share, a.y + (b.y - a.y) * share}; }

// Lines as straight pieces, equally thick on the screen at any zoom.
class Lines {
public:
    Lines(Atlas& atlas, double zoom) : made(atlas), point_(zoom > 0 ? 1 / zoom : 1) {}

    // The next lines look as this tool says.
    void take(const input::Lasso& look) {
        color_ = working_colour(look.color);
        thick_ = look.thickness * point_;
        dash_ = std::max(kShortestDash, look.dash) * point_;
        gap_ = std::max(0.f, look.gap) * point_;
    }

    // From the line's first point on, so that its dashes stay where they are while it grows.
    void dashed(std::span<const Vec2d> line) {
        if (line.empty()) return;
        Vec2d start = line.front();
        bool drawn = true;
        double left = dash_;
        for (size_t i = 1; i < line.size(); ++i) {
            const double length = distance(line[i - 1], line[i]);
            double at = 0;
            while (length - at > left) {
                at += left;
                const Vec2d end = between(line[i - 1], line[i], at / length);
                if (drawn) straight(start, end);
                start = end;
                drawn = !drawn;
                left = drawn ? dash_ : gap_;
            }
            left -= length - at;
        }
        if (drawn) straight(start, line.back());
    }

    void frame(const Box2& box) {
        if (box.empty()) return;
        const double corner = thick_ / 2;
        for (const double y : {box.min.y, box.max.y}) straight({box.min.x - corner, y}, {box.max.x + corner, y});
        for (const double x : {box.min.x, box.max.x}) straight({x, box.min.y}, {x, box.max.y});
    }

    ItemBuilder made;
    std::vector<ElementData> records;

private:
    void straight(Vec2d from, Vec2d to) {
        const double length = distance(from, to);
        if (!piece_) piece_ = made.atlas().outline(content_hash(kPiece, sizeof(kPiece)), kPiece);
        if (piece_->found != Found::Ready || length <= 0 || thick_ <= 0) return;
        WorldPlacement at;
        at.pos = {from.x, from.y, 0};
        at.rot = input::turn(float(std::atan2(to.y - from.y, to.x - from.x)));
        at.scale = {float(length), float(thick_), 1};
        made.outline(kPieceBox, piece_->blob->box, *piece_, color_);
        records.push_back(element_data(Id{}, at, Bounds{}));
    }

    std::optional<Lookup> piece_;
    // How long a screen point is on the board; the lengths below are the board's too.
    double point_;
    double thick_ = 0, dash_ = 0, gap_ = 0;
    Vec4 color_;
};

} // namespace

void draw_lasso(World& w, GpuScene& scene, double zoom) {
    Lines lines(scene.atlas(), zoom);
    w.query<const ViewState>().each([&](Id view, const ViewState&) {
        if (!machines::in_own_tree(w, view)) return;
        lines.take(input::lasso_of(w, view));
        if (const input::LassoLoop* loop = w.get<input::LassoLoop>(view); loop && !loop->closed) lines.dashed({loop->points, loop->count});
        lines.frame(input::selection_frame(w, view, zoom, [&](Id id) { return scene.drawn_at(id); }));
    });
    scene.draw_over(lines.made, lines.records);
}

} // namespace dv::render
