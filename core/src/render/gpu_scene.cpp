#include "davinci/render/gpu_scene.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/lib/hud.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/world_data.hpp"
#include "ranges.hpp"
#include "smoothing.hpp"

namespace dv::render {

namespace {

Id screen_owner(World& w, Id id) {
    if (w.has<ViewState>(id)) return id;
    for (Id p = w.parent(id); p; p = w.parent(p))
        if (w.has<ViewState>(p)) return p;
    return {};
}

// Entities to be made when there is time, by when they came and by the square of the board they are in.
class Later {
public:
    bool add(Id id, const Vec3d& at) {
        if (!numbers_.try_emplace(id, next_).second) return false;
        squares_[square_of(at)].push_back({id, next_});
        by_age_.push_back({id, next_++});
        return true;
    }
    void remove(Id id) { numbers_.erase(id); }
    bool contains(Id id) const { return numbers_.contains(id); }
    bool take(Id id) { return numbers_.erase(id); }
    bool empty() const { return numbers_.empty(); }
    uint64_t scans() const { return scans_; }
    // Whether any came since all were left over.
    bool something_new() const { return new_from_ != next_; }
    void all_left_over() { new_from_ = next_; }
    // Takes them out for `make`, first the one that has waited longest, if that has its turn, and then the nearest squares, what is new and while `more` says so also what was left over before, until `make` says it is enough; it hears which were left over.
    template <class F, class G> void take(const Vec2d& around, bool longest, F&& more, G&& make) {
        if (!numbers_.empty()) ++scans_;
        const auto make_one = [&](const Entry& e) { return make(e.id, e.number < new_from_); };
        for (bool found = !longest; !found && !by_age_.empty();) {
            const Entry oldest = by_age_.front();
            by_age_.pop_front();
            found = take(oldest);
            if (found && !make_one(oldest)) return;
        }
        take_nearest(around, more, make_one);
        if (by_age_.size() > 2 * numbers_.size()) std::erase_if(by_age_, [&](const Entry& e) { return over(e); });
    }
private:
    using Square = std::pair<double, double>;
    // Over once its entity has another number or none.
    struct Entry {
        Id id;
        uint64_t number;
    };
    bool over(const Entry& e) const {
        const uint64_t* now = numbers_.find(e.id);
        return !now || *now != e.number;
    }
    bool take(const Entry& e) { return !over(e) && numbers_.erase(e.id); }
    // A square's side on the board.
    static constexpr double kSquare = 512;
    static Square square_of(const Vec3d& at) { return {std::floor(at.x / kSquare), std::floor(at.y / kSquare)}; }
    static double distance(const Square& s, const Vec2d& from) { return std::hypot((s.first + 0.5) * kSquare - from.x, (s.second + 0.5) * kSquare - from.y); }
    template <class F, class G> void take_nearest(const Vec2d& around, F&& more, G&& make) {
        bool left_over = more();
        if (!left_over && !something_new()) return;
        std::vector<std::pair<double, Square>> next;
        next.reserve(squares_.size());
        for (const auto& [square, entries] : squares_) next.push_back({distance(square, around), square});
        const auto farther = [](const auto& a, const auto& b) { return a.first > b.first; };
        std::make_heap(next.begin(), next.end(), farther);
        for (; !next.empty(); next.pop_back()) {
            std::pop_heap(next.begin(), next.end(), farther);
            const auto square = squares_.find(next.back().second);
            std::vector<Entry>& entries = square->second;
            while (!entries.empty() && (left_over || entries.back().number >= new_from_)) {
                const Entry last = entries.back();
                entries.pop_back();
                if (take(last) && !make(last)) return;
                left_over = left_over && more();
            }
            if (entries.empty()) squares_.erase(square);
        }
    }

    // The next one's number, and the first of what isn't left over.
    uint64_t next_ = 0, new_from_ = 0, scans_ = 0;
    SteadyMap<Id, uint64_t, IdHash> numbers_;
    std::map<Square, std::vector<Entry>> squares_;
    std::deque<Entry> by_age_;
};

// Whether an iPad draws with these methods, and not a node for its streams.
bool on_ipad(uint32_t methods) { return (methods & (1u << uint32_t(RenderMethod::IPadNative))) != 0; }

// The box with so many screens more on each side.
Box2 wider(const Box2& shown, double screens) {
    const double x = screens * (shown.max.x - shown.min.x), y = screens * (shown.max.y - shown.min.y);
    return {{shown.min.x - x, shown.min.y - y}, {shown.max.x + x, shown.max.y + y}};
}

// The parts of a box that another one doesn't cover.
std::vector<Box2> outside(const Box2& box, const Box2& other) {
    if (!box.overlaps(other)) return {box};
    std::vector<Box2> out;
    const double left = std::max(box.min.x, other.min.x), right = std::min(box.max.x, other.max.x);
    if (box.min.x < left) out.push_back({box.min, {left, box.max.y}});
    if (right < box.max.x) out.push_back({{right, box.min.y}, box.max});
    if (box.min.y < other.min.y) out.push_back({{left, box.min.y}, {right, other.min.y}});
    if (other.max.y < box.max.y) out.push_back({{left, other.max.y}, {right, box.max.y}});
    return out;
}

std::chrono::steady_clock::time_point halfway(std::chrono::steady_clock::time_point until) {
    using Time = std::chrono::steady_clock::time_point;
    return Time(Time::duration(std::midpoint(std::chrono::steady_clock::now().time_since_epoch().count(), until.time_since_epoch().count())));
}

} // namespace

// After the key of any entity.
constexpr DrawKey kOverAll{std::numeric_limits<int32_t>::max(), std::numeric_limits<uint64_t>::max(), Id(~uint64_t(0))};

// At most so many entities, and items of several, share a block of the order; one that is laid out begins with half of them, and has an eighth more places than items unless the board only grows at the end.
constexpr size_t kBlockEntities = 256;
constexpr uint32_t kBlockItems = 1024, kSpare = 8;
// Where more than one entity in so many gets another place, one pass over the whole order is quicker than a place for each.
constexpr size_t kOneInSoMany = 32;
// Off any board.
constexpr double kNowhere = 1e30;
// The most GPU memory for outlines: iPadOS ends an app at about 5 GB, and the entities and bytes of a million strokes take about 3.
constexpr uint64_t kMostOutlines = uint64_t(3) << 29;
// An update looks at one in so many of what the scene holds for whether it goes, and lets at most so many go; without room, those go that are so many times farther away than what waits for some.
constexpr size_t kLooks = 64, kMostGoing = 256;

struct GpuScene::Pools {
    Ranges items, slots;
    Dirty items_written, elements_written, order_written;
    Later later;
};

uint64_t GpuScene::queue_scans() const { return pools_->later.scans(); }

bool GpuScene::pending_work() const { return !pools_->later.empty() || !next_.empty() || !came_.empty() || !in_view_.empty() || !to_make_.empty() || !to_refresh_.empty() || !moved_.empty() || !waiting_.empty(); }

void ItemBuilder::outline(Vec4 rect, Vec4 shape, const Lookup& blob, Vec4 color) {
    if (blob.found != Found::Ready || !(rect.z > rect.x) || !(rect.w > rect.y)) return;
    items.push_back({rect, shape, color, uint32_t(ItemKind::Outline), blob.blob->at, 0, 0});
    held.push_back(blob.key);
}

Lookup ItemBuilder::encoded(std::vector<Vec2> points) {
    const Hash128 version = content_hash(points.data(), points.size() * sizeof(Vec2));
    const Lookup out = beside_ ? atlas_.outline_beside(*beside_, version, std::move(points), entity_) : atlas_.outline(version, points, at_once_);
    if (out.found == Found::Waiting) wait();
    return out;
}

void ItemBuilder::image(Vec4 rect, Vec4 color) {
    if (!(rect.z > rect.x) || !(rect.w > rect.y)) return;
    items.push_back({rect, {0, 0, 1, 1}, color, uint32_t(ItemKind::Image), 0, 0, 0});
    has_image = true;
}

void ItemBuilder::area(const Bounds& box) {
    static constexpr std::array<Vec2, 4> kSquare{Vec2{0, 0}, Vec2{1, 0}, Vec2{1, 1}, Vec2{0, 1}};
    static const Hash128 version = content_hash(kSquare.data(), sizeof(kSquare));
    static const Vec4 color = working_colour(kPlainLook);
    const Lookup square = atlas_.outline(version, kSquare);
    if (square.found != Found::Ready) return;
    outline({box.min.x, box.min.y, box.max.x, box.max.y}, square.blob->box, square, color);
    has_area = true;
}

GpuScene::GpuScene(World& w, const order::Index& order, const input::Picking* places)
    : w_(w), order_index_(order), places_(places), pools_(std::make_unique<Pools>()) {
    if (places_) {
        atlas_.at_most(kMostOutlines);
        w_.payloads().image_scene(this, true);
    }
    atlas_.encoded = [this](Id id) { make_next(id); };
    auto follow = [this, missed = MissedSteps(w_)](World& w) mutable {
        if (missed(w)) started_ = false;
        observe(w.step_changes(), w.step_ops());
    };
    const bool first = !w_.in_library(system_);
    for (int n = 2; w_.in_library(system_); ++n) system_ = "dv.scene." + std::to_string(n);
    if (first) library_system(w_, system_, follow);
    else w_.system(World::Phase::Publish, system_, follow);
}

GpuScene::~GpuScene() {
    w_.payloads().remove_image_scene(this);
    w_.remove_system(system_);
}

void GpuScene::add_maker(std::string type, ItemMaker maker, std::vector<std::string> also) {
    makers_[std::move(type)] = {std::move(maker), std::move(also)};
    started_ = false;
}

std::vector<std::string> GpuScene::kinds() const {
    std::vector<std::string> out;
    for (const auto& [type, maker] : makers_) out.push_back(type);
    return out;
}

// Maker inputs rebuild items; placement moves refresh subtree records, bounds changes refresh records.
void GpuScene::observe(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    // The first update takes in the whole board.
    if (!started_) return;
    const Store& s = w_.store();
    watched_ = {w_.type<RenderDescription>(), w_.type<RenderOn>(), w_.type<model::Model>(), w_.type<video::Video>()};
    for (const auto& [type, maker] : makers_) {
        watched_.insert(s.find_type(type));
        for (const std::string& also : maker.also) watched_.insert(s.find_type(also));
    }
    watched_.erase(kNoType);
    TypeId place = w_.type<Placement>(), placed = w_.type<WorldPlacement>(), bounds = w_.type<Bounds>();
    const auto changed = [&](Id id, const Author& by) {
        if (by.agent == sync::kSyncAgent) make_in_time(id);
        else to_make_.insert(id.v);
    };
    // One without a look of its own may show the area, which is as large as its box.
    const auto makes_items = [&](Id id, TypeId type) { return watched_.count(type) || (type == bounds && plain_.count(id.v)); };
    for (const Change& c : changes) {
        if (makes_items(c.id, c.type)) changed(c.id, c.author);
        else if (c.type == place) moved_.insert(c.id.v);
        else if (c.type == placed || c.type == bounds) to_refresh_.insert(c.id.v);
        if (c.author.agent != sync::kSyncAgent && w_.has<RenderDescription>(c.id)) changed_here_.insert({c.id.v, c.type});
    }
    for (const LoggedOp& o : ops) {
        Op op = o.op.op;
        uint64_t v = o.op.id.v;
        bool structure = op == Op::Create || op == Op::Destroy;
        bool component = (op == Op::Add || op == Op::Remove) && makes_items(o.op.id, o.op.type);
        if (op == Op::Parent) moved_.insert(v);
        else if (op == Op::Add && o.op.type == placed && members_.contains(v)) to_refresh_.insert(v);
        else if (structure || component) changed(o.op.id, o.author);
        else if ((op == Op::Add || op == Op::Remove) && o.op.type == placed) make_in_time(o.op.id);
    }
    for (Id id : w_.payloads().reached()) make_in_time(id);
}

// When there is time for it, unless there is nothing to be made; what is far waits for nothing.
void GpuScene::make_in_time(Id id) {
    const bool alive = w_.alive(id);
    if (alive && screen_owner(w_, id)) {
        to_make_.insert(id.v);
        return;
    }
    if (alive && is_far(id) && !members_.contains(id.v)) return;
    const WorldPlacement* at = alive && drawn_here(id) ? w_.get<WorldPlacement>(id) : nullptr;
    if (at) view_dirty_ |= pools_->later.add(id, at->pos);
    else to_make_.insert(id.v);
}

GpuScene::Near GpuScene::near_boxes(const Box2& shown) const {
    const Id board = machines::own_board(w_);
    const NearView* set = board ? w_.get<NearView>(machines::machine_of(w_, board)) : nullptr;
    const NearView n = set ? *set : NearView{};
    return {wider(shown, n.comes), wider(shown, std::max(n.comes, n.goes))};
}

void GpuScene::file_view(const Box2& shown) {
    if (!places_ || !near_) return;
    const Near boxes = near_boxes(shown);
    std::vector<std::pair<Id, Hash128>> wanted;
    bool visible_missing = false;
    places_->within(boxes.goes, [&](Handle h) {
        const image::Image* image = w_.get<image::Image>(h.id);
        const WorldPlacement* at = image ? w_.get<WorldPlacement>(h.id) : nullptr;
        if (!at) return;
        const Box2 bounds{{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}};
        if (!boxes.goes.overlaps(bounds) || w_.payloads().touch(image->encoded, w_.step_number())) return;
        if (shown.overlaps(bounds)) {
            visible_missing = true;
            const Payloads::For for_entity(w_.payloads(), h.id);
            w_.payloads().fetch(image->encoded, w_.step_number());
        } else if (boxes.comes.overlaps(bounds)) {
            wanted.emplace_back(h.id, image->encoded);
        }
    });
    w_.payloads().near_images(this, wanted, !visible_missing, w_.step_number());
}

// Finds what came near the view since the last time; after a jump, first what is in view.
void GpuScene::follow(const Box2& shown) {
    const Near now = near_boxes(shown);
    if (near_ == now) return;
    const std::optional<Near> before = std::exchange(near_, now);
    if (!before) w_.payloads().image_scene(this, false);
    to_look_at_ = elements_.size();
    if (!before || !started_) return;
    const Vec2d size{(shown.max.x - shown.min.x) / 8, (shown.max.y - shown.min.y) / 8};
    const Box2 bounds = places_->bounds();
    for (const Box2& box : {shown, now.comes})
        for (const Box2& part : outside(box, before->comes)) {
            const Box2 clipped{{std::max(part.min.x, bounds.min.x), std::max(part.min.y, bounds.min.y)}, {std::min(part.max.x, bounds.max.x), std::min(part.max.y, bounds.max.y)}};
            if (!clipped.empty()) came_.push_back({clipped, size});
        }
}

// Has what came near made one tile at a time, while there is time for it.
void GpuScene::line_up(std::chrono::steady_clock::time_point until) {
    while (!came_.empty()) {
        NearTiles next = came_.front();
        came_.pop_front();
        if (near_ && next.box.overlaps(near_->comes)) {
            Box2 tile = next.box;
            const double x = tile.min.x + next.size.x;
            if (x > tile.min.x && x < tile.max.x) {
                next.box.min.x = x;
                came_.push_front(next);
                tile.max.x = x;
            }
            const double y = tile.min.y + next.size.y;
            if (y > tile.min.y && y < tile.max.y) {
                next.box = tile;
                next.box.min.y = y;
                came_.push_front(next);
                tile.max.y = y;
            }
            if (tile.overlaps(near_->comes)) places_->within(tile, [&](Handle h) { if (!members_.contains(h.id.v)) make_in_time(h.id); });
        }
        if (std::chrono::steady_clock::now() >= until) return;
    }
}

// Whether an entity is too far from the view for the scene to hold it; one that it holds may be farther away, and one without bounds is never far.
bool GpuScene::is_far(Id id) const {
    if (screen_owner(w_, id)) return false;
    const WorldPlacement* at = near_ && w_.has<Bounds>(id) ? w_.get<WorldPlacement>(id) : nullptr;
    if (!at) return false;
    const bool held = members_.contains(id.v);
    if (held && !atlas_.pressure()) return false;
    const Box2& near = held ? near_->goes : near_->comes;
    return !near.overlaps({{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}});
}

bool GpuScene::in_shown(Id id) const {
    const WorldPlacement* at = shown_ ? w_.get<WorldPlacement>(id) : nullptr;
    return at && shown_->overlaps({{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}});
}

// Goes on round what the scene holds: what is far goes, and without room also an outline that is clearly farther away than the nearest that waits for some.
void GpuScene::let_go(const MakingTime& time, const std::unordered_set<uint64_t>& made, const std::unordered_set<uint64_t>& moved) {
    if (!near_ || !to_look_at_) return;
    const bool reserve = atlas_.reserve_used(), pressure = atlas_.pressure();
    const bool urgent = atlas_.full() && (!in_view_.empty() || reserve);
    if (!pressure && !urgent) return;
    const bool all = reserve || time.until == std::chrono::steady_clock::time_point::max();
    size_t looks = all ? to_look_at_ : std::min(to_look_at_, elements_.size() / kLooks + 1);
    struct Candidate { Id id; double distance; int priority; bool far; };
    std::vector<Candidate> candidates;
    const auto active = [&](Id id) {
        for (Id p = id; p; p = w_.parent(p))
            if (made.contains(p.v) || moved.contains(p.v) || w_.has<ink::Input>(p) || w_.has<input::Held>(p)) return true;
        return false;
    };
    for (; looks; --looks, --to_look_at_) {
        looked_at_ = (looked_at_ + 1) % elements_.size();
        const ElementData& record = elements_[looked_at_];
        const Id id(uint64_t(record.id[0]) | uint64_t(record.id[1]) << 32);
        const Member* m = member(id);
        if (!m || m->held.empty() || m->area || active(id) || screen_entity(id)) continue;
        const WorldPlacement* at = w_.get<WorldPlacement>(id);
        if (!at) continue;
        const bool beyond = w_.has<Bounds>(id) && !near_->goes.overlaps({{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}});
        if (beyond && !pressure) continue;
        const bool far = beyond && pressure, offscreen = !in_shown(id);
        const int priority = far ? 2 : urgent && offscreen ? 1 : reserve ? 0 : -1;
        if (priority < 0) continue;
        candidates.push_back({id, std::hypot(at->pos.x - time.around.x, at->pos.y - time.around.y), priority, far});
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.priority != b.priority ? a.priority > b.priority : a.distance > b.distance; });
    const size_t most = reserve ? 16 : kMostGoing;
    if (reserve && !candidates.empty()) to_look_at_ = elements_.size();
    for (size_t i = 0; i < std::min(most, candidates.size()); ++i) {
        const Candidate& c = candidates[i];
        remove(c.id);
        if (!c.far) make_in_time(c.id);
    }
}

bool GpuScene::changed_here(Id id, std::string_view component) const { return !changed_here_.empty() && changed_here_.contains({id.v, w_.store().find_type(component)}); }

GpuScene::Member* GpuScene::member(Id id) const {
    const std::unique_ptr<Member>* m = members_.find(id.v);
    return m ? m->get() : nullptr;
}

const ItemMaker* GpuScene::maker_for(Id id) const {
    const Store& s = w_.store();
    for (const auto& [type, maker] : makers_)
        if (TypeId t = s.find_type(type); t != kNoType && s.has(id, t)) return &maker.make;
    return nullptr;
}

void GpuScene::set_plain(Id id, bool on) {
    if (on ? plain_.insert(id.v).second : plain_.erase(id.v) != 0) to_make_.insert(id.v);
}

// An entity with a description of its own, or a model with the library's, is drawn by it, and here only while it shows its plain look.
bool GpuScene::drawn_here(Id id) const {
    if ((w_.has<RenderDescription>(id) || w_.has<model::Model>(id)) && !plain_.count(id.v)) return false;
    return !w_.has<Root>(id) && draws(id, methods_);
}

bool GpuScene::has_own_look(Id id) const { return w_.has<RenderDescription>(id) || w_.has<model::Model>(id) || w_.has<video::Video>(id); }

bool GpuScene::belongs_here(Id id, uint32_t methods) const { return (methods & (1u << uint32_t(method_of(id)))) != 0; }

bool GpuScene::draws(Id id, uint32_t methods) const {
    const Id owner = screen_owner(w_, id);
    if (owner && owner != view_) return false;
    if (belongs_here(id, methods)) return true;
    const auto from_node = pictures_.find(id.v);
    const bool stays = from_node != pictures_.end() && !from_node->second.leaving;
    return on_ipad(methods) && method_of(id) != RenderMethod::None && !stays;
}

RenderMethod GpuScene::method_of(Id id) const {
    const RenderOn* on = w_.get<RenderOn>(id);
    return on ? on->method : RenderMethod::IPadNative;
}

void GpuScene::show_picture(Id id, const NodePicture& picture) {
    pictures_[id.v] = {picture};
    to_make_.insert(id.v);
}

const NodePicture* GpuScene::picture(Id id) const {
    const auto it = pictures_.find(id.v);
    return it == pictures_.end() ? nullptr : &it->second.picture;
}

void GpuScene::drop_picture(Id id) {
    if (pictures_.erase(id.v)) to_make_.insert(id.v);
}

void GpuScene::let_picture_go(Id id) {
    const auto it = pictures_.find(id.v);
    if (it != pictures_.end() && !std::exchange(it->second.leaving, true)) to_make_.insert(id.v);
}

void GpuScene::show_at(double seconds) {
    if (!smoothing_) smoothing_ = std::make_unique<Smoothing>(w_, system_ + ".smooth");
    w_.shown_at(seconds);
    smoothing_->show_at(seconds);
}

void GpuScene::select_view(Id view) {
    if (view_ == view) return;
    view_ = view;
    started_ = false;
}

bool GpuScene::screen_entity(Id id) const { return view_ && screen_owner(w_, id) == view_; }

const WorldPlacement* GpuScene::drawn_at(Id id) const {
    const Id owner = screen_owner(w_, id);
    if (owner) {
        if (owner != view_) return nullptr;
        screen_at_ = hud::screen_placement(w_, owner, id);
        return screen_at_ ? &*screen_at_ : nullptr;
    }
    return smoothing_ ? smoothing_->drawn(id) : w_.get<WorldPlacement>(id);
}

uint64_t GpuScene::shown_step() const { return smoothing_ ? smoothing_->step() : w_.board_step(); }

double GpuScene::shown_time() const { return smoothing_ ? smoothing_->time() : double(w_.board_step()); }

void GpuScene::update(uint32_t methods, const MakingTime& time) {
    std::erase_if(plain_, [&](uint64_t v) { return !w_.alive(Id(v)); });
    if (places_ && time.shown && (near_ || atlas_.ordinary_full())) {
        if (!shown_ || std::memcmp(&*shown_, &*time.shown, sizeof(Box2)) != 0) {
            shown_ = time.shown;
            in_view_.clear();
            view_dirty_ = true;
        }
        follow(*time.shown);
    }
    const bool wake = room_seen_ != atlas_.room_revision() || view_dirty_ || pools_->later.something_new() || !to_make_.empty() || !to_refresh_.empty() || !moved_.empty() || !next_.empty();
    room_seen_ = atlas_.room_revision();
    const bool all_now = time.until == std::chrono::steady_clock::time_point::max();
    if (all_now) line_up(time.until);
    // The other half is for lining up what came near.
    const std::chrono::steady_clock::time_point until = came_.empty() ? time.until : halfway(time.until);
    if (!started_ || methods != methods_) {
        methods_ = methods;
        started_ = true;
        w_.query<const WorldPlacement>().each([&](Id id, const WorldPlacement&) { make_in_time(id); });
        members_.for_each([&](uint64_t v, const auto&) { make_in_time(Id(v)); });
    }
    const auto made = std::exchange(to_make_, {});
    for (uint64_t v : made) {
        pools_->later.remove(Id(v));
        remake(Id(v), true, nullptr);
    }
    place();
    Loader* const loader = all_now ? nullptr : w_.payloads().loader.get();
    const auto in_time = [&](Id id, bool left_over) {
        remake(id, false, left_over ? loader : nullptr);
        place();
        return std::chrono::steady_clock::now() < until && !atlas_.full();
    };
    const auto more = [&] { return next_.empty() && atlas_.takes_more(); };
    const auto make_told = [&](std::chrono::steady_clock::time_point end) {
        for (bool time_left = true; time_left && !next_.empty(); time_left = std::chrono::steady_clock::now() < end) {
            const Id id = next_.front();
            next_.pop_front();
            pools_->later.remove(id);
            remake(id, false, loader);
            place();
        }
    };
    // What was told leaves half of the time to what just came, and takes what that doesn't need.
    make_told(pools_->later.something_new() ? halfway(until) : until);
    if (shown_ && in_view_.empty() && view_dirty_ && (!pools_->later.empty() || !waiting_.empty())) {
        view_dirty_ = false;
        places_->within(*shown_, [&](Handle h) {
            if (waiting_.contains(h.id.v) && w_.has<image::Image>(h.id) && in_shown(h.id)) next_.push_back(h.id);
            if (pools_->later.contains(h.id) && in_shown(h.id)) in_view_.push_back(h.id);
            if (in_view_.size() < 1024) return true;
            view_dirty_ = true;
            return false;
        });
        const auto distance = [&](Id id) {
            const WorldPlacement* at = w_.get<WorldPlacement>(id);
            if (!at) return std::numeric_limits<double>::infinity();
            const double x = std::max({at->bmin.x - time.around.x, time.around.x - at->bmax.x, 0.0});
            const double y = std::max({at->bmin.y - time.around.y, time.around.y - at->bmax.y, 0.0});
            return x * x + y * y;
        };
        std::stable_sort(in_view_.begin(), in_view_.end(), [&](Id a, Id b) { return distance(a) < distance(b); });
        if (!in_view_.empty()) to_look_at_ = elements_.size();
    }
    while (!in_view_.empty() && (!pools_->later.contains(in_view_.front()) || !in_shown(in_view_.front()))) in_view_.pop_front();
    while (!atlas_.full() && !in_view_.empty()) {
        const Id id = in_view_.front();
        in_view_.pop_front();
        if (pools_->later.take(id) && !in_time(id, false)) {
            if (pools_->later.contains(id)) in_view_.push_front(id);
            break;
        }
    }
    if (!atlas_.full() && in_view_.empty() && (wake || room_seen_ != atlas_.room_revision())) pools_->later.take(time.around, !atlas_.nearly_full(), more, in_time);
    else if (pools_->later.something_new()) to_look_at_ = elements_.size();
    if (std::chrono::steady_clock::now() < until) make_told(until);
    changed_here_.clear();
    const Store& s = w_.store();
    const auto moves = [&](uint64_t v) { return smoothing_ && smoothing_->moves(Id(v)); };
    const auto moved = std::exchange(moved_, {});
    for (uint64_t v : moved) {
        if (!w_.alive(Id(v)) || moves(v)) continue;
        std::vector<Handle> subtree{Id(v)};
        while (!subtree.empty()) {
            Handle h = subtree.back();
            subtree.pop_back();
            to_refresh_.insert(h.id.v);
            for (Handle kid : s.kids(h)) subtree.push_back(kid);
        }
    }
    const auto reranked = [&](Id id) {
        if (members_.contains(id.v)) to_refresh_.insert(id.v);
    };
    if (!order_index_.follow_ranks(ranks_seen_, reranked))
        members_.for_each([&](uint64_t v, const auto&) { reranked(Id(v)); });
    for (uint64_t v : std::exchange(to_refresh_, {}))
        if (Member* m = member(Id(v)); !m) {
            pools_->later.remove(Id(v));
            make_in_time(Id(v));
        } else if (!moves(v)) {
            const Id id(v);
            const Id owner = screen_owner(w_, id);
            if ((owner && owner != view_) || m->placed.key.screen != screen_entity(id)) remake(id, true, nullptr);
            else refresh(id, *m);
        }
    if (smoothing_)
        for (const Smoothing::Moving& m : smoothing_->moving())
            if (Member* moved = member(m.id)) write(m.id, *moved, m.drawn);
    let_go(time, made, moved);
    line_up(time.until);
    pools_->later.all_left_over();
    if (std::chrono::steady_clock::now() < time.until) make_told(time.until);
    place();
}

// An entity's own items, or a node's picture of it until they can be drawn, or on an iPad the area while there is neither; false when the scene draws nothing of it.
bool GpuScene::make(Id id, bool first, ItemBuilder& out) {
    const Id owner = w_.alive(id) ? screen_owner(w_, id) : Id{};
    if (owner && owner != view_) return false;
    if (!w_.alive(id) || method_of(id) == RenderMethod::None) pictures_.erase(id.v);
    if (!w_.alive(id) || !w_.get<WorldPlacement>(id) || (is_far(id) && !members_.contains(id.v))) return false;
    const Payloads::For look(w_.payloads(), id);
    const bool here = drawn_here(id);
    const ItemMaker* maker = here ? maker_for(id) : nullptr;
    if (maker) (*maker)(w_, id, out);
    const OnDevice image = out.has_image && image_here ? image_here(id, first) : OnDevice::All;
    if (image == OnDevice::Coming) out.wait();
    const auto shown = pictures_.find(id.v);
    if (shown != pictures_.end() && here && (maker ? !out.waiting() : shown->second.leaving)) pictures_.erase(shown);
    const NodePicture* from_node = picture(id);
    if (!from_node) {
        const bool lacks_look = maker ? image != OnDevice::All : here && has_own_look(id);
        if (const Bounds* box = lacks_look && on_ipad(methods_) ? w_.get<Bounds>(id) : nullptr) out.area(*box);
        return maker || out.has_area;
    }
    out.items.clear();
    out.held.clear();
    const surface::Surface& s = from_node->surface;
    out.image({s.min.x, s.min.y, s.max.x, s.max.y}, {1, 1, 1, 1});
    return true;
}

// With a loader, an entity's first outline is encoded beside the frame; later ones at once, as one that always changes would else come late.
void GpuScene::remake(Id id, bool first, Loader* beside) {
    const Member* known = member(id);
    const bool shown = known && known->count;
    ItemBuilder out(atlas_, id, shown ? nullptr : beside, first || shown);
    if (!make(id, first, out)) {
        remove(id);
        return;
    }
    // What finds no room has its turn again once there is some; until then nothing is held for it, unless it is shown as it was.
    if (out.no_room()) {
        const bool shows_nothing = !shown && !picture(id);
        if (shows_nothing) remove(id);
        make_in_time(id);
        if (shows_nothing) return;
    }
    waiting_.erase(id.v);
    if (out.waiting()) waiting_.insert(id.v);
    else atlas_.forget_beside(id);
    if (out.waiting() && !picture(id)) {
        if (Member* m = member(id); m && m->count && !m->area) return refresh(id, *m);
        std::erase_if(out.items, [](const Item& i) { return i.kind == uint32_t(ItemKind::Image); });
        out.has_image = false;
    }
    for (const AtlasKey& k : out.held) atlas_.hold(k);
    const auto [held, fresh] = members_.try_emplace(id.v);
    if (fresh) {
        *held = std::make_unique<Member>();
        (*held)->slot = pools_->slots.take(1);
        if (pools_->slots.end() > elements_.size()) elements_.resize(pools_->slots.end());
    }
    Member& m = **held;
    for (const AtlasKey& k : m.held) atlas_.release(k);
    m.held = std::move(out.held);
    uint32_t n = uint32_t(out.items.size());
    if (n != m.count) {
        pools_->items.give(m.first, m.count);
        m.first = n ? pools_->items.take(n) : 0;
        m.count = n;
        if (pools_->items.end() > items_.size()) items_.resize(pools_->items.end());
    }
    for (uint32_t i = 0; i < n; ++i) {
        items_[m.first + i] = out.items[i];
        items_[m.first + i].element = m.slot;
    }
    pools_->items_written.mark(m.first, n);
    m.image = out.has_image;
    m.area = out.has_area;
    refresh(id, m);
}

void GpuScene::refresh(Id id, Member& m) {
    if (const WorldPlacement* at = drawn_at(id)) write(id, m, *at);
}

// An entity's record from where it is drawn and its bounds, and its place in draw order; a node's picture turns only by what the entity turned since.
void GpuScene::write(Id id, Member& m, const WorldPlacement& at) {
    to_look_at_ = elements_.size();
    const Bounds* b = w_.get<Bounds>(id);
    WorldPlacement shown = at;
    if (const NodePicture* p = picture(id)) {
        const Quat& turn = p->surface.turn;
        shown.rot = multiply(at.rot, {-turn.x, -turn.y, -turn.z, turn.w});
    }
    elements_[m.slot] = element_data(id, shown, b ? *b : Bounds{});
    elements_[m.slot].id[2] = screen_entity(id) ? 1u : 0u;
    pools_->elements_written.mark(m.slot, 1);
    DrawKey key = draw_key(at, id, order_index_);
    key.screen = screen_entity(id);
    const Placed now{key, m.slot, m.first, m.count, m.image};
    if (now != m.placed) moves_.push_back({std::exchange(m.placed, now), now});
}

void GpuScene::remove(Id id) {
    atlas_.forget_beside(id);
    const Member* known = member(id);
    if (!known) return;
    const Member& m = *known;
    for (const AtlasKey& k : m.held) atlas_.release(k);
    moves_.push_back({m.placed, {}});
    pools_->items.give(m.first, m.count);
    pools_->slots.give(m.slot, 1);
    members_.erase(id.v);
    waiting_.erase(id.v);
}

// Brings the order up to date with what moved.
void GpuScene::place() {
    if (moves_.size() * kOneInSoMany <= members_.size()) {
        for (const Move& m : moves_) {
            take_from_order(m.from);
            if (m.to.key.id) put_in_order(m.to);
        }
        moves_.clear();
        return;
    }
    std::vector<bool> leaves(elements_.size());
    std::vector<Placed> come, stay, all;
    for (const Move& m : std::exchange(moves_, {})) {
        if (m.from.key.id) leaves[m.from.slot] = true;
        if (m.to.key.id) come.push_back(m.to);
        items_placed_ += m.to.count - m.from.count;
    }
    blocks_.resize(std::max<size_t>(blocks_.size(), 1));
    for (Block& b : blocks_)
        for (const Placed& p : std::exchange(b.placed, {}))
            if (!leaves[p.slot]) stay.push_back(p);
    const auto before = [](const Placed& a, const Placed& b) { return drawn_before(a.key, b.key); };
    std::sort(come.begin(), come.end(), before);
    std::merge(stay.begin(), stay.end(), come.begin(), come.end(), std::back_inserter(all), before);
    blocks_.front().placed = std::move(all);
    lay_out(0, blocks_.size());
}

// The last block that begins before the key, or the first.
size_t GpuScene::block_of(const DrawKey& key) const {
    const auto after = std::partition_point(blocks_.begin(), blocks_.end(), [&](const Block& b) { return !drawn_before(key, b.placed.front().key); });
    return after == blocks_.begin() ? 0 : size_t(after - blocks_.begin()) - 1;
}

void GpuScene::put_in_order(const Placed& p) {
    if (blocks_.empty()) blocks_.emplace_back();
    const size_t i = blocks_.front().placed.empty() ? 0 : block_of(p.key);
    Block& b = blocks_[i];
    b.placed.insert(std::partition_point(b.placed.begin(), b.placed.end(), [&](const Placed& o) { return drawn_before(o.key, p.key); }), p);
    b.items += p.count;
    items_placed_ += p.count;
    const bool full = b.placed.size() > kBlockEntities || (b.items > kBlockItems && b.placed.size() > 1);
    if (full || (b.items > b.room && i + 1 < blocks_.size())) make_room(i);
    else write_block(i);
}

void GpuScene::take_from_order(const Placed& p) {
    if (blocks_.empty()) return;
    const size_t i = block_of(p.key);
    Block& b = blocks_[i];
    const auto at = std::find(b.placed.begin(), b.placed.end(), p);
    if (at == b.placed.end()) return;
    b.placed.erase(at);
    b.items -= p.count;
    items_placed_ -= p.count;
    if (b.placed.empty()) lay_out(i ? i - 1 : 0, std::min(i + (i ? 1 : 2), blocks_.size()));
    else if (board_items_ > 2 * items_placed_ + kBlockItems) lay_out(0, blocks_.size());
    else write_block(i);
}

// Lays a block out anew with as many beside it as have some places to spare between them; at the end of the order there always are.
void GpuScene::make_room(size_t block) {
    size_t first = block, end = block + 1;
    uint32_t items = blocks_[block].items, room = blocks_[block].room;
    const auto add = [&](const Block& b) {
        items += b.items;
        room += b.room;
    };
    while (end < blocks_.size() && room < items + items / (2 * kSpare)) {
        add(blocks_[end++]);
        if (first) add(blocks_[--first]);
    }
    lay_out(first, end);
}

// Cuts what some blocks hold into new ones, which share their free places; those at the end of the order get as many as they need.
void GpuScene::lay_out(size_t first, size_t end) {
    const bool last = end == blocks_.size();
    const uint32_t from = blocks_[first].begin, to = blocks_[end - 1].begin + blocks_[end - 1].room;
    std::vector<Block> fresh;
    uint32_t items = 0;
    for (size_t i = first; i < end; ++i)
        for (const Placed& p : blocks_[i].placed) {
            if (fresh.empty() || fresh.back().placed.size() == kBlockEntities / 2 || fresh.back().items + p.count > kBlockItems / 2) fresh.emplace_back();
            fresh.back().placed.push_back(p);
            fresh.back().items += p.count;
            items += p.count;
        }
    const uint32_t spare = !last ? to - from - items : end - first > 1 ? items / kSpare : 0;
    uint32_t at = from;
    for (Block& b : fresh) {
        b.begin = at;
        b.room = b.items + uint32_t(uint64_t(spare) * b.items / std::max(items, 1u));
        at += b.room;
    }
    if (last) order_.resize(std::max<size_t>(order_.size(), at));
    else fresh.back().room += to - at;
    const auto place = blocks_.erase(blocks_.begin() + std::ptrdiff_t(first), blocks_.begin() + std::ptrdiff_t(end));
    blocks_.insert(place, std::make_move_iterator(fresh.begin()), std::make_move_iterator(fresh.end()));
    for (size_t i = 0; i < fresh.size(); ++i) write_block(first + i);
    if (blocks_.empty()) {
        board_items_ = 0;
        order_over();
    }
}

// The items of a block's entities, then its free places; the last block has none.
void GpuScene::write_block(size_t block) {
    Block& b = blocks_[block];
    if (block + 1 == blocks_.size()) {
        b.room = b.items;
        board_items_ = b.begin + b.items;
        order_over();
    }
    b.images = std::any_of(b.placed.begin(), b.placed.end(), [](const Placed& p) { return p.image; });
    uint32_t at = b.begin;
    for (const Placed& p : b.placed)
        for (uint32_t k = 0; k < p.count; ++k) order_[at++] = p.first + k;
    for (; at < b.begin + b.room; ++at) order_[at] = unseen_item();
    pools_->order_written.mark(b.begin, b.room);
}

// An item so far away that no view shows it.
uint32_t GpuScene::unseen_item() {
    if (unseen_) return *unseen_;
    WorldPlacement off;
    off.pos = {kNowhere, kNowhere, 0};
    const uint32_t slot = pools_->slots.take(1);
    unseen_ = pools_->items.take(1);
    elements_.resize(std::max<size_t>(elements_.size(), pools_->slots.end()));
    items_.resize(std::max<size_t>(items_.size(), pools_->items.end()));
    elements_[slot] = element_data(Id{}, off, {});
    items_[*unseen_] = {};
    items_[*unseen_].element = slot;
    pools_->elements_written.mark(slot, 1);
    pools_->items_written.mark(*unseen_, 1);
    return *unseen_;
}

void GpuScene::order_over() {
    order_.resize(board_items_);
    for (uint32_t i = 0; i < over_.count; ++i) order_.push_back(over_.first + i);
    pools_->order_written.mark(board_items_, over_.count);
}

void GpuScene::draw_over(const ItemBuilder& made, std::span<const ElementData> records) {
    const uint32_t n = uint32_t(records.size());
    const auto same = [](const ElementData& a, const ElementData& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; };
    // All that an item says before the slot of its record.
    const auto alike = [](const Item& a, const Item& b) { return std::memcmp(&a, &b, offsetof(Item, element)) == 0; };
    if (n == over_.count && std::equal(records.begin(), records.end(), elements_.begin() + over_.slot, same) &&
        std::equal(made.items.begin(), made.items.end(), items_.begin() + over_.first, alike))
        return;
    for (const AtlasKey& k : made.held) atlas_.hold(k);
    for (const AtlasKey& k : over_.held) atlas_.release(k);
    pools_->items.give(over_.first, over_.count);
    pools_->slots.give(over_.slot, over_.count);
    over_ = {};
    over_.held = made.held;
    over_.count = n;
    if (n) {
        over_.first = pools_->items.take(n);
        over_.slot = pools_->slots.take(n);
        items_.resize(std::max<size_t>(items_.size(), pools_->items.end()));
        elements_.resize(std::max<size_t>(elements_.size(), pools_->slots.end()));
    }
    for (uint32_t i = 0; i < n; ++i) {
        elements_[over_.slot + i] = records[i];
        items_[over_.first + i] = made.items[i];
        items_[over_.first + i].element = over_.slot + i;
    }
    pools_->items_written.mark(over_.first, n);
    pools_->elements_written.mark(over_.slot, n);
    order_over();
}

std::vector<Segment> GpuScene::segments(std::span<const DrawKey> others) const {
    std::vector<Segment> out;
    size_t next = 0;
    bool open = false;
    Segment run;
    auto close = [&](uint32_t end) {
        if (open && end > run.begin) out.push_back({run.begin, end, run.first, {}});
        open = false;
    };
    for (const Block& b : blocks_) {
        if (open && !b.images && (next == others.size() || !drawn_before(others[next], b.placed.back().key))) continue;
        uint32_t end = b.begin;
        for (const Placed& p : b.placed) {
            if (p.count == 0) continue;
            const uint32_t begin = std::exchange(end, end + p.count);
            bool cut = false;
            while (next < others.size() && drawn_before(others[next], p.key)) {
                cut = true;
                ++next;
            }
            if (cut || p.image) close(begin);
            if (p.image) {
                out.push_back({begin, end, p.key, p.key.id});
                continue;
            }
            if (!open) {
                run = {begin, 0, p.key, {}};
                open = true;
            }
        }
    }
    close(board_items_);
    if (over_.count) out.push_back({board_items_, uint32_t(order_.size()), kOverAll, {}});
    return out;
}

std::vector<Segment> GpuScene::segments_of(Id only) const {
    const Member* m = member(only);
    if (!m || !m->placed.count) return {};
    const Placed& own = m->placed;
    const Block& b = blocks_[block_of(own.key)];
    uint32_t begin = b.begin;
    for (auto p = b.placed.begin(); *p != own; ++p) begin += p->count;
    return {{begin, begin + own.count, own.key, own.image ? only : Id{}}};
}

std::vector<std::pair<uint32_t, uint32_t>> GpuScene::take_items_written() { return pools_->items_written.take(); }

std::vector<std::pair<uint32_t, uint32_t>> GpuScene::take_elements_written() { return pools_->elements_written.take(); }

std::vector<std::pair<uint32_t, uint32_t>> GpuScene::take_order_written() {
    std::vector<std::pair<uint32_t, uint32_t>> out = pools_->order_written.take();
    // The order may have become shorter since.
    for (auto& [first, end] : out) end = std::min(end, uint32_t(order_.size()));
    std::erase_if(out, [](const auto& range) { return range.first >= range.second; });
    return out;
}

} // namespace dv::render
