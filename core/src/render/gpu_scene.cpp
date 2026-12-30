#include "davinci/render/gpu_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/world_data.hpp"
#include "davinci/steady.hpp"
#include "ranges.hpp"
#include "smoothing.hpp"

namespace dv::render {

namespace {

// Entities to be made when there is time, by when they came and by the square of the board they are in.
class Later {
public:
    void add(Id id, const Vec3d& at) {
        if (!numbers_.try_emplace(id, next_).second) return;
        squares_[{std::floor(at.x / kSquare), std::floor(at.y / kSquare)}].push_back({id, next_});
        by_age_.push_back({id, next_++});
    }
    void remove(Id id) { numbers_.erase(id); }
    // Takes them out for `make`, first the one that has waited longest and then the nearest squares, until that says it is enough; it hears which were left over before.
    template <class F> void take(const Vec2d& around, F&& make) {
        const uint64_t new_from = std::exchange(new_from_, next_);
        const auto make_one = [&](const Entry& e) { return make(e.id, e.number < new_from); };
        for (bool found = false; !found && !by_age_.empty();) {
            const Entry oldest = by_age_.front();
            by_age_.pop_front();
            found = take(oldest);
            if (found && !make_one(oldest)) return;
        }
        take_nearest(around, make_one);
        if (numbers_.empty()) by_age_.clear();
    }

private:
    using Square = std::pair<double, double>;
    // Over once its entity has another number or none.
    struct Entry {
        Id id;
        uint64_t number;
    };
    bool take(const Entry& e) {
        const uint64_t* now = numbers_.find(e.id);
        return now && *now == e.number && numbers_.erase(e.id);
    }
    // A square's side on the board.
    static constexpr double kSquare = 512;
    static double distance(const Square& s, const Vec2d& from) { return std::hypot((s.first + 0.5) * kSquare - from.x, (s.second + 0.5) * kSquare - from.y); }
    template <class F> void take_nearest(const Vec2d& around, F&& make) {
        std::vector<std::pair<double, Square>> next;
        next.reserve(squares_.size());
        for (const auto& [square, entries] : squares_) next.push_back({distance(square, around), square});
        const auto farther = [](const auto& a, const auto& b) { return a.first > b.first; };
        std::make_heap(next.begin(), next.end(), farther);
        for (; !next.empty(); next.pop_back()) {
            std::pop_heap(next.begin(), next.end(), farther);
            const auto square = squares_.find(next.back().second);
            for (std::vector<Entry>& entries = square->second; !entries.empty();) {
                const Entry last = entries.back();
                entries.pop_back();
                if (take(last) && !make(last)) return;
            }
            squares_.erase(square);
        }
    }

    // The next one's number, and the first that came since the last were taken.
    uint64_t next_ = 0, new_from_ = 0;
    SteadyMap<Id, uint64_t, IdHash> numbers_;
    std::map<Square, std::vector<Entry>> squares_;
    std::deque<Entry> by_age_;
};

} // namespace

// After the key of any entity.
constexpr DrawKey kOverAll{std::numeric_limits<int32_t>::max(), std::numeric_limits<uint32_t>::max(), Id(~uint64_t(0))};

struct GpuScene::Pools {
    Ranges items, slots;
    Dirty items_written, elements_written;
    Later later;
};

void ItemBuilder::outline(Vec4 rect, Vec4 shape, const Lookup& blob, Vec4 color) {
    if (blob.found != Found::Ready || !(rect.z > rect.x) || !(rect.w > rect.y)) return;
    items.push_back({rect, shape, color, uint32_t(ItemKind::Outline), blob.blob->at, 0, 0});
    held.push_back(blob.key);
}

Lookup ItemBuilder::encoded(std::vector<Vec2> points) {
    const Hash128 version = content_hash(points.data(), points.size() * sizeof(Vec2));
    const Lookup out = beside_ ? atlas_.outline_beside(*beside_, version, std::move(points), entity_) : atlas_.outline(version, points);
    if (out.found == Found::Waiting) wait();
    return out;
}

void ItemBuilder::image(Vec4 rect, Vec4 color) {
    if (!(rect.z > rect.x) || !(rect.w > rect.y)) return;
    items.push_back({rect, {0, 0, 1, 1}, color, uint32_t(ItemKind::Image), 0, 0, 0});
    has_image = true;
}

GpuScene::GpuScene(World& w, const order::Index& order) : w_(w), order_index_(order), pools_(std::make_unique<Pools>()) {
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

GpuScene::~GpuScene() { w_.remove_system(system_); }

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
    watched_ = {w_.type<RenderDescription>(), w_.type<RenderOn>()};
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
    for (const Change& c : changes) {
        if (watched_.count(c.type)) changed(c.id, c.author);
        else if (c.type == place) moved_.insert(c.id.v);
        else if (c.type == placed || c.type == bounds) to_refresh_.insert(c.id.v);
        if (c.author.agent != sync::kSyncAgent && w_.has<RenderDescription>(c.id)) changed_here_.insert({c.id.v, c.type});
    }
    for (const LoggedOp& o : ops) {
        Op op = o.op.op;
        uint64_t v = o.op.id.v;
        bool structure = op == Op::Create || op == Op::Destroy;
        bool component = (op == Op::Add || op == Op::Remove) && watched_.count(o.op.type);
        if (op == Op::Parent) moved_.insert(v);
        else if (op == Op::Add && o.op.type == placed && members_.count(v)) to_refresh_.insert(v);
        else if (structure || component) changed(o.op.id, o.author);
        else if ((op == Op::Add || op == Op::Remove) && o.op.type == placed) make_in_time(o.op.id);
    }
    for (Id id : w_.payloads().reached()) make_in_time(id);
}

// When there is time for it, unless there is nothing to be made.
void GpuScene::make_in_time(Id id) {
    const WorldPlacement* at = w_.alive(id) && drawn_here(id) ? w_.get<WorldPlacement>(id) : nullptr;
    if (at) pools_->later.add(id, at->pos);
    else to_make_.insert(id.v);
}

bool GpuScene::changed_here(Id id, std::string_view component) const { return !changed_here_.empty() && changed_here_.contains({id.v, w_.store().find_type(component)}); }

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

bool GpuScene::belongs_here(Id id, uint32_t methods) const { return (methods & (1u << uint32_t(method_of(id)))) != 0; }

bool GpuScene::draws(Id id, uint32_t methods) const {
    if (belongs_here(id, methods)) return true;
    const auto from_node = pictures_.find(id.v);
    const bool stays = from_node != pictures_.end() && !from_node->second.leaving;
    return (methods & (1u << uint32_t(RenderMethod::IPadNative))) != 0 && method_of(id) != RenderMethod::None && !stays;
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

const WorldPlacement* GpuScene::drawn_at(Id id) const { return smoothing_ ? smoothing_->drawn(id) : w_.get<WorldPlacement>(id); }

uint64_t GpuScene::shown_step() const { return smoothing_ ? smoothing_->step() : w_.board_step(); }

void GpuScene::update(uint32_t methods, const MakingTime& time) {
    std::erase_if(plain_, [&](uint64_t v) { return !w_.alive(Id(v)); });
    if (!started_ || methods != methods_) {
        methods_ = methods;
        started_ = true;
        w_.query<const WorldPlacement>().each([&](Id id, const WorldPlacement&) { make_in_time(id); });
        for (const auto& [v, m] : members_) make_in_time(Id(v));
    }
    for (uint64_t v : std::exchange(to_make_, {})) {
        pools_->later.remove(Id(v));
        remake(Id(v), true, nullptr);
    }
    Loader* const loader = time.until == std::chrono::steady_clock::time_point::max() ? nullptr : w_.payloads().loader.get();
    const auto in_time = [&](Id id, bool left_over) {
        remake(id, false, left_over ? loader : nullptr);
        return std::chrono::steady_clock::now() < time.until;
    };
    for (bool time_left = true; time_left && !next_.empty();) {
        const Id id = next_.front();
        next_.pop_front();
        pools_->later.remove(id);
        time_left = in_time(id, true);
    }
    pools_->later.take(time.around, in_time);
    changed_here_.clear();
    const Store& s = w_.store();
    const auto moves = [&](uint64_t v) { return smoothing_ && smoothing_->moves(Id(v)); };
    for (uint64_t v : std::exchange(moved_, {})) {
        if (!w_.alive(Id(v)) || moves(v)) continue;
        std::vector<Handle> subtree{Id(v)};
        while (!subtree.empty()) {
            Handle h = subtree.back();
            subtree.pop_back();
            to_refresh_.insert(h.id.v);
            for (Handle kid : s.kids(h)) subtree.push_back(kid);
        }
    }
    for (uint64_t v : std::exchange(to_refresh_, {}))
        if (members_.count(v) && !moves(v)) refresh(Id(v));
    if (smoothing_)
        for (const Smoothing::Moving& m : smoothing_->moving())
            if (const auto member = members_.find(m.id.v); member != members_.end()) write(m.id, member->second, m.drawn);
    if (order_dirty_ || order_index_.version() != indexed_) rebuild_order();
}

// An entity's own items, or a node's picture of it until they can be drawn; false when the scene draws nothing of it.
bool GpuScene::make(Id id, bool first, ItemBuilder& out) {
    if (!w_.alive(id) || method_of(id) == RenderMethod::None) pictures_.erase(id.v);
    if (!w_.alive(id) || !w_.get<WorldPlacement>(id)) return false;
    const Payloads::For look(w_.payloads(), id);
    const bool here = drawn_here(id);
    const ItemMaker* maker = here ? maker_for(id) : nullptr;
    if (maker) (*maker)(w_, id, out);
    if (out.has_image && image_here && !image_here(id, first)) out.wait();
    const auto shown = pictures_.find(id.v);
    if (shown != pictures_.end() && here && (maker ? !out.waiting() : shown->second.leaving)) pictures_.erase(shown);
    const NodePicture* from_node = picture(id);
    if (!from_node) return maker != nullptr;
    out.items.clear();
    out.held.clear();
    const surface::Surface& s = from_node->surface;
    out.image({s.min.x, s.min.y, s.max.x, s.max.y}, {1, 1, 1, 1});
    return true;
}

// With a loader, an entity's first outline is encoded beside the frame; later ones at once, as one that always changes would else come late.
void GpuScene::remake(Id id, bool first, Loader* beside) {
    const auto known = members_.find(id.v);
    const bool shown = known != members_.end() && known->second.count;
    ItemBuilder out(atlas_, id, shown ? nullptr : beside);
    if (!make(id, first, out)) {
        remove(id);
        return;
    }
    waiting_.erase(id.v);
    if (out.waiting()) waiting_.insert(id.v);
    else atlas_.forget_beside(id);
    if (out.waiting() && !picture(id)) {
        if (const auto m = members_.find(id.v); m != members_.end() && m->second.count) return refresh(id);
        if (out.has_image) out.items.clear();
        out.has_image = false;
    }
    for (const AtlasKey& k : out.held) atlas_.hold(k);
    auto [it, fresh] = members_.try_emplace(id.v);
    Member& m = it->second;
    if (fresh) {
        m.slot = pools_->slots.take(1);
        if (pools_->slots.end() > elements_.size()) elements_.resize(pools_->slots.end());
        order_dirty_ = true;
    }
    for (const AtlasKey& k : m.held) atlas_.release(k);
    m.held = std::move(out.held);
    uint32_t n = uint32_t(out.items.size());
    if (n != m.count) {
        pools_->items.give(m.first, m.count);
        m.first = n ? pools_->items.take(n) : 0;
        m.count = n;
        if (pools_->items.end() > items_.size()) items_.resize(pools_->items.end());
        order_dirty_ = true;
    }
    for (uint32_t i = 0; i < n; ++i) {
        items_[m.first + i] = out.items[i];
        items_[m.first + i].element = m.slot;
    }
    pools_->items_written.mark(m.first, n);
    if (m.image != out.has_image) order_dirty_ = true;
    m.image = out.has_image;
    refresh(id);
}

void GpuScene::refresh(Id id) {
    if (const WorldPlacement* at = drawn_at(id)) write(id, members_.at(id.v), *at);
}

// An entity's record from where it is drawn and its bounds, and its place in draw order; a node's picture turns only by what the entity turned since.
void GpuScene::write(Id id, Member& m, const WorldPlacement& at) {
    const Bounds* b = w_.get<Bounds>(id);
    WorldPlacement shown = at;
    if (const NodePicture* p = picture(id)) {
        const Quat& turn = p->surface.turn;
        shown.rot = multiply(at.rot, {-turn.x, -turn.y, -turn.z, turn.w});
    }
    elements_[m.slot] = element_data(id, shown, b ? *b : Bounds{});
    pools_->elements_written.mark(m.slot, 1);
    DrawKey k = draw_key(at, id, order_index_);
    if (k.layer != m.key.layer || k.rank != m.key.rank || k.id.v != m.key.id.v) order_dirty_ = true;
    m.key = k;
}

void GpuScene::remove(Id id) {
    atlas_.forget_beside(id);
    auto it = members_.find(id.v);
    if (it == members_.end()) return;
    Member& m = it->second;
    for (const AtlasKey& k : m.held) atlas_.release(k);
    pools_->items.give(m.first, m.count);
    pools_->slots.give(m.slot, 1);
    members_.erase(it);
    waiting_.erase(id.v);
    order_dirty_ = true;
}

// Members sorted by draw key, each element's items together, so a stable compaction keeps draw order.
void GpuScene::rebuild_order() {
    placed_.clear();
    placed_.reserve(members_.size());
    for (auto& [v, m] : members_) {
        if (const WorldPlacement* at = w_.get<WorldPlacement>(Id(v))) m.key = draw_key(*at, Id(v), order_index_);
        placed_.push_back({m.key, v, 0, m.count, m.image});
    }
    std::sort(placed_.begin(), placed_.end(), [](const Placed& a, const Placed& b) { return drawn_before(a.key, b.key); });
    order_.clear();
    for (Placed& p : placed_) {
        p.begin = uint32_t(order_.size());
        const Member& m = members_.at(p.id);
        for (uint32_t k = 0; k < m.count; ++k) order_.push_back(m.first + k);
    }
    board_items_ = uint32_t(order_.size());
    order_over();
    indexed_ = order_index_.version();
    order_dirty_ = false;
}

void GpuScene::order_over() {
    order_.resize(board_items_);
    for (uint32_t i = 0; i < over_.count; ++i) order_.push_back(over_.first + i);
    order_changed_ = true;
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
    for (const Placed& p : placed_) {
        if (p.count == 0) continue;
        bool cut = false;
        while (next < others.size() && drawn_before(others[next], p.key)) {
            cut = true;
            ++next;
        }
        if (cut || p.image) close(p.begin);
        if (p.image) {
            out.push_back({p.begin, p.begin + p.count, p.key, Id(p.id)});
            continue;
        }
        if (!open) {
            run = {p.begin, 0, p.key, {}};
            open = true;
        }
    }
    close(board_items_);
    if (over_.count) out.push_back({board_items_, uint32_t(order_.size()), kOverAll, {}});
    return out;
}

std::vector<Segment> GpuScene::segments_of(Id only) const {
    for (const Placed& p : placed_)
        if (p.id == only.v && p.count) return {{p.begin, p.begin + p.count, p.key, p.image ? only : Id{}}};
    return {};
}

std::vector<std::pair<uint32_t, uint32_t>> GpuScene::take_items_written() { return pools_->items_written.take(); }

std::vector<std::pair<uint32_t, uint32_t>> GpuScene::take_elements_written() { return pools_->elements_written.take(); }

bool GpuScene::take_order_changed() { return std::exchange(order_changed_, false); }

} // namespace dv::render
