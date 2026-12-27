#include "pictures.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"

namespace dv::stream {

using namespace render;

namespace {

constexpr const char* kSystem = "dv.render";
constexpr uint32_t kDrawnHere = 1u << uint32_t(RenderMethod::NodeEncode);
// How far past each side of a view a picture too big for it goes, as a share of the view.
constexpr double kMargin = 0.25;
// A new density is drawn once the view has kept it for this many steps; until then the iPad scales the picture it has.
constexpr uint64_t kRestSteps = 6;
constexpr double kSameDensity = 1e-4;
// A picture that plays is drawn no larger than its video, unless the iPad would scale it up more than this.
constexpr double kOutgrown = 2;
// How far inside the entity the centres of its surface's last pixels are at least, in pixels.
constexpr double kInside = 0.01;
constexpr float kLeastRate = 0.1f;
// A picture that no view shows keeps its memory for this long; one that could not be drawn is tried again after this.
constexpr float kKeepUnseenSeconds = 10, kTryAgainSeconds = 2;

template <class T> bool same(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

struct Box {
    Vec2d min, max;
};

// A part of the board, from where the entity is.
Box relative(const WorldPlacement& at, Vec2d min, Vec2d max) { return {{min.x - at.pos.x, min.y - at.pos.y}, {max.x - at.pos.x, max.y - at.pos.y}}; }

Box common(const Box& a, const Box& b) {
    return {{std::max(a.min.x, b.min.x), std::max(a.min.y, b.min.y)}, {std::min(a.max.x, b.max.x), std::min(a.max.y, b.max.y)}};
}

bool overlap(const Vec2d& amin, const Vec2d& amax, const Vec2d& bmin, const Vec2d& bmax) {
    return amax.x >= bmin.x && amin.x <= bmax.x && amax.y >= bmin.y && amin.y <= bmax.y;
}

PictureStream settings_of(World& w, Id id) { return w.read<PictureStream>(id).value_or(PictureStream{}); }

bool differ(double a, double b) { return std::abs(a - b) > kSameDensity * b; }

Sending sending(const PictureStream& s, float steps_a_second, uint64_t counted) {
    const float rate = s.video_rate > 0 ? std::min(std::max(s.video_rate, kLeastRate), steps_a_second) : steps_a_second;
    return {s.encoder, rate, s.bits_per_second, s.video_side, {s.still_steps, s.few_squares}, counted};
}

// The pixels whose centres are inside, so the last ones at the entity's edges are not empty.
uint32_t pixels(double units, double density) {
    return uint32_t(std::clamp(std::ceil(units * density - 0.5 - kInside), 1.0, double(surface::kMaxSide)));
}

} // namespace

Pictures::Pictures(World& w, const order::Index& order, PicturesConfig config)
    : w_(w), config_(std::move(config)), device_(*config_.device), renderer_(w, device_, order) {}

std::unique_ptr<Pictures> Pictures::make(World& w, const order::Index& order, PicturesConfig config, std::string* why) {
    std::unique_ptr<Pictures> p(new Pictures(w, order, std::move(config)));
    p->passes_ = Passes::make(p->device_, std::move(p->config_.surface_shader), why);
    if (!p->passes_) return nullptr;
    w.type<PictureStream>();
    if (p->config_.scene_draw)
        p->renderer_.set_scene(put(w, scene_description(p->config_.scene_cull, p->config_.scene_draw, p->renderer_.scene().kinds())));
    library_system(w, kSystem, [self = p.get()](World&) { self->render(); });
    return p;
}

Pictures::~Pictures() {
    w_.remove_system(kSystem);
    drawn_.clear();
    device_.destroy(target_);
}

const Picture* Pictures::picture(Id id) const {
    const auto it = drawn_.find(id.v);
    return it == drawn_.end() ? nullptr : it->second.picture.get();
}

void Pictures::tell(Id id, const std::string& why) { w_.report("entity %llu is not drawn here: %s", (unsigned long long)id.v, why.c_str()); }

// One the GPU has no room for waits and leaves the others alone; without a GPU nothing is drawn any more.
void Pictures::fail(Id id, Drawn& d, const std::string& why) {
    if (!std::exchange(d.failed, true)) tell(id, why);
    d.failed_at = w_.step_number();
    stopped_ = device_.lost();
}

// Any change to an entity but its place may change what it looks like; drawing it shows whether it did.
void Pictures::note_changes() {
    const uint64_t arrivals = w_.payloads().arrivals();
    const bool arrived = std::exchange(arrivals_, arrivals) != arrivals;
    if (drawn_.empty()) return;
    if (arrived)
        for (auto& [id, d] : drawn_) d.changed = d.changed || d.lacks;
    const TypeId place = w_.type<Placement>(), placed = w_.type<WorldPlacement>();
    const auto changed = [&](Id id, TypeId type) {
        if (type == place || type == placed) return;
        if (const auto it = drawn_.find(id.v); it != drawn_.end()) it->second.changed = true;
    };
    for (const Change& c : w_.step_changes()) changed(c.id, c.type);
    for (const LoggedOp& o : w_.step_ops())
        if (o.op.op == Op::Add || o.op.op == Op::Remove) changed(o.op.id, o.op.type);
}

std::vector<Pictures::View> Pictures::views() {
    std::vector<View> out;
    w_.query<const Screen, const ScreenView>().each([&](Id part, const Screen& screen, const ScreenView& shown) {
        const ViewState* v = w_.alive(shown.view) ? w_.get<ViewState>(shown.view) : nullptr;
        if (!v || !(v->zoom > 0) || !(screen.scale > 0)) return;
        const double half_width = screen.size.x / 2.0 / v->zoom, half_height = screen.size.y / 2.0 / v->zoom;
        out.push_back({machines::machine_of(w_, part),
                       {v->camera.x - half_width, v->camera.y - half_height},
                       {v->camera.x + half_width, v->camera.y + half_height},
                       v->zoom,
                       screen.scale});
    });
    return out;
}

// The closest look any view of its machine has at it, or null when none shows it.
const Pictures::View* Pictures::seen_by(const std::vector<View>& all, Id id, const WorldPlacement& at) const {
    const Id tree = machines::machine_of(w_, id);
    const View* best = nullptr;
    for (const View& v : all) {
        if (v.tree != tree || !overlap({at.bmin.x, at.bmin.y}, {at.bmax.x, at.bmax.y}, v.min, v.max)) continue;
        if (!best || v.density() > best->density()) best = &v;
    }
    return best;
}

void Pictures::render() {
    if (stopped_) return;
    std::vector<Id> here;
    w_.query<const RenderOn>().each([&](Id id, const RenderOn& on) {
        if (on.method == RenderMethod::NodeEncode) here.push_back(id);
    });
    std::sort(here.begin(), here.end(), [](Id a, Id b) { return a.v < b.v; });
    note_changes();
    std::erase_if(drawn_, [&](const auto& d) {
        return !std::binary_search(here.begin(), here.end(), Id(d.first), [](Id a, Id b) { return a.v < b.v; });
    });
    if (here.empty()) return;
    const std::vector<View> all = views();
    for (Id id : here)
        if (const WorldPlacement* at = w_.get<WorldPlacement>(id)) consider(id, *at, all);
}

void Pictures::let_go(Id id, float rate) {
    const auto it = drawn_.find(id.v);
    if (it == drawn_.end() || !it->second.picture->pixels()) return;
    if (double(w_.step_number() - it->second.seen) > kKeepUnseenSeconds * rate && it->second.picture->idle()) it->second.picture->drop();
}

void Pictures::consider(Id id, const WorldPlacement& at, const std::vector<View>& all) {
    if (stopped_ || !(at.bmax.x > at.bmin.x) || !(at.bmax.y > at.bmin.y) || !(at.scale.x > 0) || !(at.scale.y > 0)) return;
    const float rate = steps_per_second(w_);
    const PictureStream settings = settings_of(w_, id);
    const View* seen = seen_by(all, id, at);
    if (!seen && (!settings.unseen || all.empty())) return let_go(id, rate);
    const View& view = seen ? *seen : all.front();
    const uint64_t step = w_.step_number();
    Drawn& d = drawn_[id.v];
    d.seen = step;
    if (d.failed && double(step - d.failed_at) < kTryAgainSeconds * rate) return;
    if (!d.picture) d.picture = std::make_unique<Picture>(device_, *passes_, config_.encoders, config_.open_stream(w_, id));
    d.picture->listen();
    if (const std::string problem = d.picture->problem(); !problem.empty()) w_.report("%s", problem.c_str());

    const Sending how = sending(settings, rate, step - d.waited);
    const Bounds* bounds = w_.get<Bounds>(id);
    const Look look{at.rot, at.scale, bounds ? *bounds : Bounds{}};
    if (needs_surface(d, look, at, view, seen, how) && (!d.picture->idle() || !begin_surface(id, d, look, at, view, how))) {
        d.waited += d.changed || d.animated;
        return;
    }
    if (d.changed) d.animated = uses_time(id);
    if (!d.changed && !d.animated) return d.picture->sharpen(how);
    const float most = d.picture->plays(how) ? how.rate : std::max(settings.exact_rate, kLeastRate);
    const bool in_turn = !d.step || double(step - d.step) >= rate / most;
    if (in_turn && d.picture->free()) return draw(id, d, at, how);
    ++d.waited;
    d.picture->sharpen(how);
}

// All of it when that is little more than the view; else what the view shows, and a margin for moving it.
Pictures::Part Pictures::part_for(const WorldPlacement& at, const View& view) const {
    const Box whole = relative(at, {at.bmin.x, at.bmin.y}, {at.bmax.x, at.bmax.y});
    const double width = view.max.x - view.min.x, height = view.max.y - view.min.y;
    const double most = 1 + 2 * kMargin;
    if (whole.max.x - whole.min.x <= width * most && whole.max.y - whole.min.y <= height * most) return {whole.min, whole.max};
    const Vec2d margin{width * kMargin, height * kMargin};
    const Box part = common(whole, relative(at, {view.min.x - margin.x, view.min.y - margin.y}, {view.max.x + margin.x, view.max.y + margin.y}));
    const bool shows = part.max.x > part.min.x && part.max.y > part.min.y;
    return shows ? Part{part.min, part.max} : Part{whole.min, whole.max};
}

// The view's; while something moves, no more than code allows and its video has room for, so that a zoom needs no new video.
double Pictures::density_for(const Drawn& d, const Part& part, const View& view, const Sending& how) const {
    const double full = view.density();
    if (!d.picture->moves(how)) return full;
    const double width = part.max.x - part.min.x, height = part.max.y - part.min.y;
    const double most = how.video_side ? std::min(full, how.video_side / std::max(width, height)) : full;
    const VideoFormat* video = d.picture->plays(how) ? d.picture->video() : nullptr;
    const double room = video ? std::min(video->width / width, video->height / height) : most;
    return most > kOutgrown * room ? most : std::min(most, room);
}

// When it failed or looks different, when it has another density than it should by now, or when the view shows more than it has.
bool Pictures::needs_surface(Drawn& d, const Look& look, const WorldPlacement& at, const View& view, bool seen, const Sending& how) const {
    if (d.failed || !d.picture->pixels() || !same(d.look, look)) return true;
    const uint64_t step = w_.step_number();
    if (differ(view.density(), d.wanted)) {
        d.wanted = view.density();
        d.wanted_since = step;
    }
    const surface::Surface& s = d.picture->surface();
    const bool moves = d.picture->moves(how), too_large = how.video_side && std::max(s.width, s.height) > how.video_side;
    if (moves ? too_large : differ(d.density, d.view.density())) return true;
    if (differ(d.wanted, d.view.density()) && step - d.wanted_since >= kRestSteps) {
        if (differ(density_for(d, part_for(at, view), view, how), d.density)) return true;
        d.view = view;
    }
    if (!seen) return false;
    const Box shown = common(relative(at, view.min, view.max), relative(at, {at.bmin.x, at.bmin.y}, {at.bmax.x, at.bmax.y}));
    const double pixel = 1 / d.density;
    return shown.min.x < d.part.min.x - pixel || shown.min.y < d.part.min.y - pixel || shown.max.x > d.part.max.x + pixel ||
           shown.max.y > d.part.max.y + pixel;
}

bool Pictures::begin_surface(Id id, Drawn& d, const Look& look, const WorldPlacement& at, const View& view, const Sending& how) {
    const Part part = part_for(at, view);
    const double density = density_for(d, part, view, how);
    surface::Surface s;
    s.width = pixels(part.max.x - part.min.x, density);
    s.height = pixels(part.max.y - part.min.y, density);
    s.min = {float(part.min.x / at.scale.x), float(part.min.y / at.scale.y)};
    s.max = {float((part.min.x + s.width / density) / at.scale.x), float((part.min.y + s.height / density) / at.scale.y)};
    s.turn = at.rot;
    d.part = part;
    d.look = look;
    d.view = view;
    d.density = density;
    d.wanted = view.density();
    d.wanted_since = w_.step_number();
    d.changed = true;
    if (d.picture->begin(s, how)) return true;
    fail(id, d, "the GPU has no memory for its picture");
    return false;
}

bool Pictures::make_target(uint32_t width, uint32_t height) {
    if (width <= target_width_ && height <= target_height_) return true;
    device_.destroy(target_);
    target_width_ = std::max(width, target_width_);
    target_height_ = std::max(height, target_height_);
    target_ = device_.create_texture({target_width_, target_height_, kWorkingFormat, kUseAttachment | kUseSampled});
    if (target_) return true;
    target_width_ = target_height_ = 0;
    return false;
}

void Pictures::draw(Id id, Drawn& d, const WorldPlacement& at, const Sending& how) {
    const surface::Surface& s = d.picture->surface();
    if (!make_target(s.width, s.height)) return fail(id, d, "the GPU has no memory to draw it in");
    const double density = d.density;
    ViewParams view;
    view.camera = {at.pos.x + d.part.min.x + s.width / density / 2, at.pos.y + d.part.min.y + s.height / density / 2, at.pos.z};
    view.zoom = float(density / d.view.scale);
    view.scale = d.view.scale;
    view.screen = {float(s.width) / view.scale, float(s.height) / view.scale};
    device_.hold(true);
    const RenderResult r = renderer_.render(view, target_, s.width, s.height, {true, kDrawnHere, id});
    device_.hold(false);
    d.changed = false;
    const bool waits = renderer_.scene().waits(id);
    d.lacks = !r.refused.empty() || r.to_come || waits;
    std::string why = r.failed;
    // One that can't be drawn by its description goes out with its plain look, once that is whole.
    const bool plain = w_.has<RenderDescription>(id) && r.refused.size() == 1 && r.scene_items && !waits;
    if (!r.refused.empty() && !plain) {
        // Nothing half drawn goes out; a payload that arrives or a change brings it back here.
        device_.submit(nullptr);
        if (!std::exchange(d.refused, true)) tell(id, r.refused.front().reason);
        return;
    }
    d.refused = false;
    d.step = w_.step_number();
    if (why.empty() && d.picture->take(target_, d.step, how, &why)) {
        ++drawings_;
        d.failed = false;
        return;
    }
    // What was recorded of it goes nowhere.
    device_.submit(nullptr);
    fail(id, d, why);
}

bool Pictures::uses_time(Id id) {
    const RenderDescription* rd = w_.get<RenderDescription>(id);
    if (!rd) return false;
    const auto [it, fresh] = timed_.try_emplace(rd->description, false);
    if (!fresh) return it->second;
    const std::optional<Description> d = render::get(w_, rd->description);
    if (!d) {
        timed_.erase(it);
        return false;
    }
    it->second = std::any_of(d->resources.begin(), d->resources.end(),
                             [](const Resource& r) { return r.origin == Origin::World && r.world.source == Source::Time; });
    return it->second;
}

} // namespace dv::stream
