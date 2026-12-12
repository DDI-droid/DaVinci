#include "davinci/lib/routing.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::input {

namespace {

// Pointers whose settled values may still arrive after they lifted.
constexpr size_t kSettleMemory = 64;
constexpr double kNanosPerSecond = 1e9;

bool ends(const Input& in) { return in.kind == Kind::Pointer && (in.phase == Phase::Up || in.phase == Phase::Cancel); }
bool hovers(const Input& in) { return in.kind == Kind::Pointer && (in.phase == Phase::Hover || in.phase == Phase::HoverEnd); }
bool contact(const Input& in) { return in.kind == Kind::Pointer && !hovers(in); }
std::pair<uint64_t, uint32_t> key_of(const Input& in) { return {in.source.v, in.code}; }

// A copy of a record with another phase.
Input with_phase(Input in, Phase phase) {
    in.phase = phase;
    return in;
}

template <class T> void erase_value(std::vector<T>& v, const T& x) { v.erase(std::remove(v.begin(), v.end(), x), v.end()); }

} // namespace

const Screen* screen_for_view(World& w, Id view) {
    Id device = w.parent(view);
    if (!device) return nullptr;
    for (Id part : w.kids(device)) {
        const ScreenView* link = w.get<ScreenView>(part);
        if (link && link->view == view) return w.get<Screen>(part);
    }
    return nullptr;
}

Vec2d board_point(const ViewState& view, const Screen& screen, Vec2 point) {
    double zoom = view.zoom > 0 ? view.zoom : 1;
    return {view.camera.x + (point.x - screen.size.x / 2) / zoom, view.camera.y + (point.y - screen.size.y / 2) / zoom};
}

// The deepest element under the point that takes this source raw, inside the element the iPad named if it named one.
Id NodeResolver::find(World& w, const Input& in) {
    std::optional<Source> category = source_category(w, in.source);
    if (!category) return {};
    for (const Hit& h : picking_.at(in.at, in.step, *category, radius_, Absent::Skip, may_change)) {
        bool inside = !in.target;
        for (Id e = h.element.id; e && !inside; e = w.parent(e)) inside = e == in.target;
        if (!inside) continue;
        for (Id e = h.element.id; e; e = w.parent(e)) {
            const InputRules* r = w.get<InputRules>(e);
            if (r && (r->raw & bit(*category))) return e;
            if (e == in.target) return e;
        }
    }
    return in.target;
}

bool NodeResolver::resolve(World& w, Input& in) {
    if (!(in.flags & kResolve)) return in.target && w.alive(in.target) && (!may_change || may_change(w, in.target));
    bool pointer = in.kind == Kind::Pointer && in.phase != Phase::Hover && in.phase != Phase::HoverEnd;
    Id to;
    if (pointer && in.phase != Phase::Down && captured_.count(in.pointer)) to = captured_[in.pointer];
    else to = find(w, in);
    if (pointer && in.phase == Phase::Down) captured_[in.pointer] = to;
    if (pointer && (in.phase == Phase::Up || in.phase == Phase::Cancel)) captured_.erase(in.pointer);
    if (!to || !w.alive(to) || (may_change && !may_change(w, to))) return false;
    in.target = to;
    in.flags = uint8_t(in.flags & ~kResolve);
    return true;
}

// Recognizer

void Recognizer::accept(PointerId pointer) { router->arena().accept(pointer, this); }
void Recognizer::reject(PointerId pointer) { router->arena().reject(pointer, this); }
void Recognizer::hold(PointerId pointer) { router->arena().hold(pointer); }
void Recognizer::release(PointerId pointer) { router->arena().release(pointer); }

// Arena

void Arena::open(PointerId pointer) { arenas_[pointer] = State{}; }

void Arena::add(PointerId pointer, Recognizer* r) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end() || !it->second.open) return;
    auto& m = it->second.members;
    if (std::find(m.begin(), m.end(), r) == m.end()) m.push_back(r);
}

void Arena::close(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    it->second.open = false;
    try_resolve(pointer);
}

void Arena::accept(PointerId pointer, Recognizer* r) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end() || it->second.winner) return;
    State& s = it->second;
    if (std::find(s.members.begin(), s.members.end(), r) == s.members.end()) return;
    if (std::find(s.accepted.begin(), s.accepted.end(), r) == s.accepted.end()) s.accepted.push_back(r);
    try_resolve(pointer);
}

void Arena::reject(PointerId pointer, Recognizer* r) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    State& s = it->second;
    if (std::find(s.members.begin(), s.members.end(), r) == s.members.end()) return;
    erase_value(s.members, r);
    erase_value(s.accepted, r);
    if (s.winner == r) {
        s.winner = nullptr;
        s.done = true;
    }
    r->lost(pointer);
    try_resolve(pointer);
}

void Arena::hold(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it != arenas_.end()) it->second.held = true;
}

void Arena::release(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    it->second.held = false;
    try_resolve(pointer);
}

void Arena::sweep(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    it->second.swept = true;
    try_resolve(pointer);
}

void Arena::cancel(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    std::vector<Recognizer*> members = it->second.members;
    arenas_.erase(it);
    for (Recognizer* r : members) r->lost(pointer);
}

Recognizer* Arena::winner(PointerId pointer) const {
    auto it = arenas_.find(pointer);
    return it == arenas_.end() ? nullptr : it->second.winner;
}

std::vector<Recognizer*> Arena::members(PointerId pointer) const {
    auto it = arenas_.find(pointer);
    return it == arenas_.end() ? std::vector<Recognizer*>{} : it->second.members;
}

bool Arena::resolved(PointerId pointer) const {
    auto it = arenas_.find(pointer);
    return it == arenas_.end() || it->second.winner || it->second.done || it->second.members.empty();
}

bool Arena::references(const Recognizer* r) const {
    for (auto& [p, s] : arenas_)
        if (std::find(s.members.begin(), s.members.end(), r) != s.members.end()) return true;
    return false;
}

// A member that waits for others to fail is blocked while any of them is still in the arena.
bool Arena::blocked(const State& s, const Recognizer* r) const {
    uint32_t waits = r->waits_for();
    if (!waits) return false;
    for (const Recognizer* m : s.members)
        if (m != r && (waits & gesture_bit(m->kind()))) return true;
    return false;
}

void Arena::try_resolve(PointerId pointer) {
    auto it = arenas_.find(pointer);
    if (it == arenas_.end()) return;
    State& s = it->second;
    if (s.open || s.winner || s.done || s.members.empty()) return;
    for (Recognizer* r : s.accepted)
        if (!blocked(s, r)) return resolve(pointer, r);
    if (s.members.size() == 1 && !blocked(s, s.members[0])) return resolve(pointer, s.members[0]);
    if (!s.swept || s.held) return;
    for (Recognizer* r : s.members)
        if (!blocked(s, r)) return resolve(pointer, r);
    resolve(pointer, s.members[0]);
}

void Arena::resolve(PointerId pointer, Recognizer* r) {
    State& s = arenas_[pointer];
    std::vector<Recognizer*> losers;
    for (Recognizer* m : s.members)
        if (m != r) losers.push_back(m);
    s.members = {r};
    s.accepted.clear();
    s.winner = r;
    r->won(pointer);
    for (Recognizer* l : losers) l->lost(pointer);
}

// Router

Router::Router(World& w, Picking& picking, Id viewer, Settings settings) : w_(w), picking_(picking), viewer_(viewer), settings_(settings) {}

Router::~Router() = default;

void Router::on_screen(uint64_t step, double zoom) {
    screen_step_ = step;
    zoom_ = zoom;
}

void Router::hook(Hook at, std::string name, HookFn fn) { hooks_.push_back({at, {std::move(name), std::move(fn)}}); }

void Router::unhook(const std::string& name) {
    hooks_.erase(std::remove_if(hooks_.begin(), hooks_.end(), [&](const auto& h) { return h.second.first == name; }), hooks_.end());
}

bool Router::run_hooks(Hook at, const Input& in) {
    auto run = hooks_;
    for (auto& [stage, named] : run)
        if (stage == at && named.second(w_, in) == Flow::Stop) return true;
    return false;
}

void Router::recognize(std::string name, TypeGetter component, Factory make) {
    forget(name);
    entries_.push_back({std::move(name), std::move(component), std::move(make)});
}

void Router::forget(const std::string& name) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == name; }), entries_.end());
}

// Code can replace the escape gesture but never remove it.
void Router::reserve_escape(Factory make) {
    std::unique_ptr<Recognizer> r = make ? make(*this, w_.handle(viewer_)) : nullptr;
    if (!r) return;
    r->element = w_.handle(viewer_);
    r->router = this;
    escape_live_ = std::move(r);
}

void Router::feed_escape(const Input& in) {
    if (!escape_live_ || !contact(in) || (in.flags & kPredicted)) return;
    if (in.phase == Phase::Down) escape_live_->admit(in);
    escape_live_->event(in);
}

// Every pointer, waiting, resolved on the node or lingering in a held arena, ends; so do a squeeze and held keys.
void Router::escape() {
    for (auto& [id, p] : pointers_) end_pointer_everywhere(id, p);
    for (PointerId id : lingering_) arena_.cancel(id);
    lingering_.clear();
    if (squeeze_) {
        Input cancel;
        cancel.kind = Kind::PencilSqueeze;
        cancel.source = squeeze_->source;
        play(squeeze_->releases, with_phase(cancel, Phase::Cancel));
        if (squeeze_->raw_to) deliver_to(squeeze_->raw_to, with_phase(cancel, Phase::Cancel));
        squeeze_.reset();
    }
    release_held_keys();
    Gesture g;
    g.kind = GestureKind::Escape;
    g.stage = Stage::Ended;
    g.step = screen_step_;
    g.viewer = viewer_;
    raise(viewer_, g);
    retire_recognizers();
}

void Router::end_pointer_everywhere(PointerId id, Pointer& p) {
    arena_.cancel(id);
    for (Recognizer* r : p.alongside) r->lost(id);
    p.alongside.clear();
    Input cancel = with_phase(p.last, Phase::Cancel);
    if (p.node_resolves && !p.escaped) {
        cancel.flags |= kResolve;
        out_.push(cancel);
    }
    if (!p.waiting) cancel_raw(p);
    play(p.releases, cancel);
    p.queued.clear();
    p.waiting = false;
    p.escaped = true;
}

void Router::capture(PointerId pointer, Id element) {
    auto it = pointers_.find(pointer);
    if (it == pointers_.end()) return;
    it->second.capture = element;
    it->second.raw_to = element;
}

void Router::release(PointerId pointer) {
    auto it = pointers_.find(pointer);
    if (it == pointers_.end()) return;
    it->second.capture = {};
    std::optional<Source> category = source_category(w_, it->second.down.source);
    it->second.raw_to = category ? raw_consumer(it->second.path, *category) : Id{};
}

Id Router::captured(PointerId pointer) const {
    auto it = pointers_.find(pointer);
    return it == pointers_.end() ? Id{} : it->second.capture;
}

std::vector<Id> Router::targets(PointerId pointer) const {
    std::vector<Id> out;
    auto it = pointers_.find(pointer);
    if (it != pointers_.end())
        for (const Hit& h : it->second.hits) out.push_back(h.element.id);
    return out;
}

// Keys held down are released where they went before focus moves, as control changing hands releases them.
void Router::focus(Id element) {
    if (focused() == element) return;
    release_held_keys();
    w_.set(viewer_, Focus{element});
}

Id Router::focused() const {
    const Focus* f = w_.get<Focus>(viewer_);
    return f && w_.alive(f->element) ? f->element : Id{};
}

bool Router::owned_here(Id element) { return w_.owner(element) == w_.device(); }

void Router::raise_raw(Id element, TypeId t, const void* data, size_t size) {
    if (!w_.alive(element) || (may_change && !may_change(w_, element))) return;
    if (owned_here(element) || !send_event) w_.emit_raw(t, element, data, size);
    else send_event(element, t, data, size);
}

bool Router::deliver_to(Id element, Input in) {
    if (!w_.alive(element) || (may_change && !may_change(w_, element))) return false;
    in.target = element;
    if (owned_here(element)) w_.emit(element, in);
    else out_.push(in);
    return true;
}

std::vector<Id> Router::ancestry(Id from) {
    std::vector<Id> out;
    for (Id e = from; e; e = w_.parent(e)) out.push_back(e);
    return out;
}

std::vector<Id> Router::focus_path() {
    Id f = focused();
    if (f) return ancestry(f);
    Id r = root(w_);
    return r ? std::vector<Id>{r} : std::vector<Id>{};
}

// The first element on the path that takes this source raw and that this iPad may change.
Id Router::raw_consumer(const std::vector<Id>& path, Source source) {
    for (Id e : path) {
        const InputRules* r = w_.get<InputRules>(e);
        if (r && (r->raw & bit(source)) && (!may_change || may_change(w_, e))) return e;
    }
    return {};
}

// Every element hit, front to back, then their ancestors deepest first, so no ancestor comes before a hit below it.
std::vector<Id> Router::path_of(const std::vector<Hit>& hits) {
    std::vector<Id> path;
    std::vector<std::pair<size_t, Id>> above;
    for (const Hit& h : hits) path.push_back(h.element.id);
    for (const Hit& h : hits) {
        std::vector<Id> chain = ancestry(h.element.id);
        for (size_t i = 1; i < chain.size(); ++i) above.push_back({chain.size() - i, chain[i]});
    }
    std::stable_sort(above.begin(), above.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& [depth, e] : above)
        if (std::find(path.begin(), path.end(), e) == path.end()) path.push_back(e);
    if (path.empty())
        if (Id r = root(w_)) path.push_back(r);
    return path;
}

std::vector<Id> Router::path_at(const Input& in) {
    std::optional<Source> category = source_category(w_, in.source);
    if (!category) return {};
    return path_of(picking_.at(in.at, in.step, *category, board_units(settings_.hit_radius), Absent::Skip, may_change));
}

bool Router::loaded_at(const Input& in) { return !loaded || loaded(Box2::around(in.at, board_units(settings_.hit_radius))); }

void Router::feed(Input in) {
    if (!source_category(w_, in.source)) return;
    if (!in.step) in.step = screen_step_;
    if (in.kind == Kind::Pointer || in.kind == Kind::Settle) return route_pointer(in);
    if (in.flags & kPredicted) return;
    if (run_hooks(Hook::Intercept, in)) return;
    switch (in.kind) {
    case Kind::Scroll: {
        std::optional<Source> category = source_category(w_, in.source);
        Id to = category ? raw_consumer(path_at(in), *category) : Id{};
        if (!to || !deliver_to(to, in)) run_hooks(Hook::Unhandled, in);
        break;
    }
    case Kind::PencilTap:
    case Kind::PencilSqueeze:
        route_pencil_gesture(in);
        break;
    case Kind::Key:
        route_key(in);
        break;
    default:
        route_focused(in);
        break;
    }
}

void Router::route_pointer(const Input& in) {
    feed_escape(in);
    if (hovers(in)) {
        if (!(in.flags & kPredicted) && !run_hooks(Hook::Intercept, in)) route_hover(in);
        return;
    }
    auto it = pointers_.find(in.pointer);
    if (in.flags & kPredicted) {
        if (it != pointers_.end() && !it->second.escaped)
            for (Recognizer* r : arena_.members(in.pointer)) r->event(in);
        return;
    }
    if (run_hooks(Hook::Intercept, in)) return;
    if (in.kind == Kind::Pointer && in.phase == Phase::Down) return pointer_down(in);
    if (it == pointers_.end()) return late_record(in);
    Pointer& p = it->second;
    if (p.escaped || p.waiting || p.node_resolves) return outside_arena(it, in);
    if (in.kind == Kind::Pointer) p.last = in;
    if (p.consumed && ends(in)) play(p.releases, in);
    if (!p.consumed) pointer_record(p, in);
    if (ends(in)) pointer_end(in.pointer, in.phase == Phase::Cancel);
}

void Router::pointer_down(const Input& in) {
    if (pointers_.count(in.pointer)) pointer_end(in.pointer, true);
    hover_.erase(in.pointer);
    Pointer& p = pointers_[in.pointer];
    p.down = p.last = in;
    if (loaded_at(in)) return start(p, in, Absent::Skip);
    p.waiting = true;
    p.waited_since = screen_step_;
    p.queued.push_back(in);
}

// A pointer that escaped, waits for content or is resolved on the node takes no part in the arena.
void Router::outside_arena(std::map<PointerId, Pointer>::iterator it, const Input& in) {
    Pointer& p = it->second;
    if (p.waiting) return p.queued.push_back(in);
    if (p.node_resolves && !p.escaped) {
        Input r = in;
        r.flags |= kResolve;
        out_.push(r);
    }
    if (ends(in)) pointers_.erase(it);
}

// A settled value can come after its pointer lifted; it goes where the pointer's records went.
void Router::late_record(const Input& in) {
    auto late = std::find_if(ended_.rbegin(), ended_.rend(), [&](const auto& e) { return e.first == in.pointer; });
    if (in.kind == Kind::Settle && late != ended_.rend() && deliver_to(late->second, in)) return;
    run_hooks(Hook::Unhandled, in);
}

// One hit test: the path, a node-tested element, pointer bindings, the raw consumer and the arena all come from it.
void Router::start(Pointer& p, const Input& down, Absent absent) {
    std::optional<Source> category = source_category(w_, down.source);
    if (category) p.hits = picking_.at(down.at, down.step, *category, board_units(settings_.hit_radius), absent, may_change);
    else p.hits.clear();
    p.path = path_of(p.hits);
    if (!p.hits.empty() && p.hits.front().mode == HitMode::Node) {
        Id inner = id_image ? id_image(p.hits.front().element.id, p.hits.front().local) : Id{};
        if (inner && w_.alive(inner)) p.path.insert(p.path.begin(), inner);
        else p.node_hit = true;
    }
    if (apply_actions(down, p.path, p.releases)) {
        p.consumed = true;
        return;
    }
    p.raw_to = category ? raw_consumer(p.path, *category) : Id{};
    join_arena(p, down);
    pointer_record(p, down);
}

Recognizer* Router::recognizer_for(const Entry& e, Handle element) {
    auto key = std::make_pair(element.id.v, e.name);
    auto it = by_element_.find(key);
    if (it != by_element_.end()) return it->second;
    std::unique_ptr<Recognizer> r = e.make(*this, element);
    if (!r) return nullptr;
    r->element = element;
    r->router = this;
    Recognizer* raw = r.get();
    live_.push_back(std::move(r));
    by_element_[key] = raw;
    return raw;
}

// Recognizers of the elements on the path join, deepest first; kinds an element handles itself keep later ones out.
void Router::join_arena(Pointer& p, const Input& down) {
    arena_.open(down.pointer);
    uint32_t kept_out = 0;
    for (Id e : p.path) {
        Handle h = w_.handle(e);
        const Store& s = w_.store();
        for (const Entry& entry : entries_) {
            TypeId t = entry.component(w_);
            if (t >= s.meta.n || !s.has(h, t)) continue;
            Recognizer* r = recognizer_for(entry, h);
            if (!r || (kept_out & gesture_bit(r->kind())) || !r->admit(down)) continue;
            if (r->alongside()) p.alongside.push_back(r);
            else arena_.add(down.pointer, r);
        }
        if (const InputRules* rules = w_.get<InputRules>(h)) kept_out |= rules->handles;
    }
    arena_.close(down.pointer);
}

void Router::pointer_record(Pointer& p, const Input& in) {
    for (Recognizer* r : p.alongside) r->event(in);
    for (Recognizer* r : arena_.members(in.pointer)) r->event(in);
    if (!p.escaped) deliver_raw(p, in);
    cancel_raw_for_winners();
}

// Once a winner took the pointer from its element, the element hears nothing more of it.
void Router::deliver_raw(Pointer& p, const Input& in) {
    if (p.raw_cancelled) return;
    Recognizer* won = arena_.winner(in.pointer);
    if (won && won->cancels_raw()) return cancel_raw(p);
    if (!p.raw_to) {
        if (arena_.members(in.pointer).empty()) run_hooks(Hook::Unhandled, in);
        return;
    }
    Input r = in;
    if (p.node_hit) r.flags |= kResolve;
    deliver_to(p.raw_to, r);
}

void Router::cancel_raw(Pointer& p) {
    if (p.raw_cancelled) return;
    p.raw_cancelled = true;
    if (p.raw_to) deliver_to(p.raw_to, with_phase(p.last, Phase::Cancel));
}

// A recognizer can win between records, e.g. a long press on time; its element hears the cancel then.
void Router::cancel_raw_for_winners() {
    for (auto& [id, p] : pointers_) {
        Recognizer* won = arena_.winner(id);
        if (won && won->cancels_raw() && !p.escaped) cancel_raw(p);
    }
}

void Router::pointer_end(PointerId id, bool cancelled) {
    auto it = pointers_.find(id);
    if (it != pointers_.end() && it->second.raw_to) {
        ended_.push_back({id, it->second.raw_to});
        if (ended_.size() > kSettleMemory) ended_.pop_front();
    }
    if (cancelled) arena_.cancel(id);
    else arena_.sweep(id);
    pointers_.erase(id);
    if (arena_.resolved(id)) arena_.erase(id);
    else lingering_.push_back(id);
    retire_recognizers();
}

void Router::retire_recognizers() {
    lingering_.erase(std::remove_if(lingering_.begin(), lingering_.end(),
                                    [&](PointerId p) {
                                        if (!arena_.resolved(p) || pointers_.count(p)) return false;
                                        arena_.erase(p);
                                        return true;
                                    }),
                     lingering_.end());
    for (auto it = by_element_.begin(); it != by_element_.end();) {
        Recognizer* r = it->second;
        bool beside = std::any_of(pointers_.begin(), pointers_.end(), [&](const auto& p) {
            return std::find(p.second.alongside.begin(), p.second.alongside.end(), r) != p.second.alongside.end();
        });
        if (beside || arena_.references(r)) {
            ++it;
            continue;
        }
        it = by_element_.erase(it);
        live_.erase(std::remove_if(live_.begin(), live_.end(), [&](const auto& u) { return u.get() == r; }), live_.end());
    }
}

// Content that loaded while the touch waited is hit where it arrived.
void Router::replay_waiting(PointerId id) {
    Pointer& p = pointers_[id];
    std::vector<Input> queued;
    queued.swap(p.queued);
    p.waiting = false;
    start(p, queued.front(), Absent::AsArrived);
    for (size_t i = 1; i < queued.size(); ++i) {
        auto it = pointers_.find(id);
        if (it == pointers_.end()) break;
        Pointer& q = it->second;
        if (contact(queued[i])) q.last = queued[i];
        if (q.consumed && ends(queued[i])) play(q.releases, queued[i]);
        if (!q.escaped && !q.consumed) pointer_record(q, queued[i]);
        if (ends(queued[i])) pointer_end(id, queued[i].phase == Phase::Cancel);
    }
}

// A touch waits no longer than the node can look back, in steps or, while steps stall, by the clock.
bool Router::overdue(const Pointer& p, uint64_t now_ns) {
    uint64_t limit = picking_.history_steps();
    double step_ns = kNanosPerSecond / steps_per_second(w_);
    return screen_step_ >= p.waited_since + limit || double(now_ns) >= double(p.down.time_ns) + double(limit) * step_ns;
}

void Router::hand_to_node(PointerId id) {
    Pointer& p = pointers_[id];
    p.waiting = false;
    p.node_resolves = true;
    bool ended = false;
    for (Input in : p.queued) {
        in.flags |= kResolve;
        out_.push(in);
        ended = ended || ends(in);
    }
    p.queued.clear();
    if (ended) pointers_.erase(id);
}

void Router::tick(uint64_t now_ns) {
    std::vector<PointerId> ready, late;
    for (auto& [id, p] : pointers_) {
        if (!p.waiting) continue;
        if (loaded_at(p.down)) ready.push_back(id);
        else if (overdue(p, now_ns)) late.push_back(id);
    }
    for (PointerId id : ready) replay_waiting(id);
    for (PointerId id : late) hand_to_node(id);
    std::vector<Recognizer*> running;
    for (auto& r : live_) running.push_back(r.get());
    for (Recognizer* r : running)
        if (std::any_of(live_.begin(), live_.end(), [&](const auto& u) { return u.get() == r; })) r->tick(now_ns);
    if (escape_live_) escape_live_->tick(now_ns);
    cancel_raw_for_winners();
    retire_recognizers();
}

// Hover is hit-tested again only when the board changed or the pen moved past the hit radius.
void Router::route_hover(const Input& in) {
    Hover& h = hover_[in.pointer];
    double moved = std::hypot(in.at.x - h.at.x, in.at.y - h.at.y);
    if (in.phase != Phase::HoverEnd && (h.path.empty() || h.step != in.step || moved > board_units(settings_.hit_radius))) {
        h.path = path_at(in);
        h.at = in.at;
        h.step = in.step;
    }
    std::optional<Source> category = source_category(w_, in.source);
    Id to = category ? raw_consumer(h.path, *category) : Id{};
    if (!to || !deliver_to(to, in)) run_hooks(Hook::Unhandled, in);
    if (in.phase == Phase::HoverEnd) hover_.erase(in.pointer);
}

void Router::route_focused(const Input& in) {
    std::optional<Source> category = source_category(w_, in.source);
    Id to = category ? raw_consumer(focus_path(), *category) : Id{};
    if (!to || !deliver_to(to, in)) run_hooks(Hook::Unhandled, in);
}

// A key's release goes where its press went, even if focus moved; a release with no press here is dropped.
void Router::route_key(const Input& in) {
    auto k = key_of(in);
    auto it = held_.find(k);
    if (in.phase == Phase::Up || in.phase == Phase::Cancel) {
        if (it == held_.end()) return;
        play(it->second.releases, in);
        if (it->second.raw_to) deliver_to(it->second.raw_to, in);
        held_.erase(it);
        return;
    }
    if (it != held_.end()) {
        if (it->second.raw_to) deliver_to(it->second.raw_to, in);
        return;
    }
    Held h;
    std::vector<Id> path = focus_path();
    std::optional<Source> category = source_category(w_, in.source);
    if (!apply_actions(in, path, h.releases)) {
        h.raw_to = category ? raw_consumer(path, *category) : Id{};
        if (!h.raw_to || !deliver_to(h.raw_to, in)) run_hooks(Hook::Unhandled, in);
    }
    held_[k] = std::move(h);
}

void Router::release_held_keys() {
    for (auto& [k, h] : held_) {
        Input up;
        up.kind = Kind::Key;
        up.source = Id(k.first);
        up.code = k.second;
        up.phase = Phase::Up;
        up.step = screen_step_;
        play(h.releases, up);
        if (h.raw_to) deliver_to(h.raw_to, up);
    }
    held_.clear();
}

// Positioned: hit-tested like a touch; else to the element holding the Pencil, else focus. A squeeze keeps its target.
void Router::route_pencil_gesture(const Input& in) {
    bool squeeze = in.kind == Kind::PencilSqueeze;
    if (squeeze && in.phase != Phase::Down && squeeze_) {
        if (squeeze_->raw_to) deliver_to(squeeze_->raw_to, in);
        if (in.phase == Phase::Up || in.phase == Phase::Cancel) {
            play(squeeze_->releases, in);
            squeeze_.reset();
        }
        return;
    }
    if (squeeze && in.phase != Phase::Down) return;
    Held h;
    h.source = in.source;
    std::vector<Id> path = (in.flags & kPositioned) ? path_at(in) : focus_path();
    Id holding;
    if (!(in.flags & kPositioned))
        for (auto& [id, p] : pointers_)
            if (p.down.source == in.source && p.raw_to) holding = p.raw_to;
    if (!apply_actions(in, path, h.releases)) {
        std::optional<Source> category = source_category(w_, in.source);
        h.raw_to = holding ? holding : (category ? raw_consumer(path, *category) : Id{});
        if (!h.raw_to || !deliver_to(h.raw_to, in)) run_hooks(Hook::Unhandled, in);
    }
    if (squeeze) squeeze_ = std::move(h);
    else play(h.releases, with_phase(in, Phase::Up));
}

// Contexts this iPad may change and sees: Always ones everywhere, Focused ones and a touch's only on its path.
bool Router::context_applies(Id element, const ActionContext& c, const std::vector<Id>& under, bool pointer) {
    if (!c.enabled || (may_change && !may_change(w_, element))) return false;
    if ((pointer || c.scope == Scope::Focused) && std::find(under.begin(), under.end(), element) == under.end()) return false;
    const Audience* a = w_.get<Audience>(element);
    if (!a || a->mode == AudienceMode::Everyone) return true;
    const std::vector<std::byte>* list = a->viewers ? w_.payloads().held(a->viewers, w_.step_number()) : nullptr;
    std::span<const uint64_t> viewers;
    if (list) viewers = {reinterpret_cast<const uint64_t*>(list->data()), list->size() / sizeof(uint64_t)};
    return listed_allows(a->mode, viewers, viewer_);
}

// Contexts in priority order; returns true when a sink consumed the press. What each press started is in releases.
bool Router::apply_actions(const Input& in, const std::vector<Id>& under, std::vector<Release>& releases) {
    struct Ctx {
        Id element;
        ActionContext c;
    };
    std::vector<Ctx> contexts;
    bool pointer = in.kind == Kind::Pointer;
    w_.query<const ActionContext>().each([&](Id id, const ActionContext& c) {
        if (context_applies(id, c, under, pointer)) contexts.push_back({id, c});
    });
    std::stable_sort(contexts.begin(), contexts.end(), [](const Ctx& a, const Ctx& b) { return a.c.priority > b.c.priority; });
    for (const Ctx& ctx : contexts) {
        const std::vector<std::byte>* list = ctx.c.bindings ? w_.payloads().held(ctx.c.bindings, w_.step_number()) : nullptr;
        if (!list) continue;
        bool matched = false;
        for (size_t i = 0; i + sizeof(Binding) <= list->size(); i += sizeof(Binding)) {
            Binding b;
            std::memcpy(&b, list->data() + i, sizeof(Binding));
            matched = apply_binding(b, in, ctx.element, releases) || matched;
        }
        if (matched && ctx.c.sink) return true;
    }
    return false;
}

// A press raises the action or the remapped input now and leaves its release for when the press ends.
bool Router::apply_binding(const Binding& b, const Input& in, Id context, std::vector<Release>& releases) {
    std::optional<Source> category = source_category(w_, in.source);
    if (!category || b.kind != in.kind || b.source != *category || (b.mods & in.mods) != b.mods) return false;
    if (in.kind != Kind::Pointer && b.code != in.code) return false;
    if (b.remap_to) {
        Input out = in;
        out.kind = b.remap_kind;
        if (b.remap_source) out.source = b.remap_source;
        out.code = b.remap_code;
        out.phase = Phase::Down;
        if (!deliver_to(b.remap_to, out)) return false;
        releases.push_back({b.remap_to, 0, false, out});
        return true;
    }
    Action a;
    a.action = b.action;
    a.phase = ActionPhase::Pressed;
    a.step = in.step;
    a.viewer = viewer_;
    raise(context, a);
    releases.push_back({context, b.action, true, in});
    return true;
}

void Router::play(std::vector<Release>& releases, const Input& in) {
    for (Release& r : releases) {
        if (!r.is_action) {
            deliver_to(r.element, with_phase(r.input, Phase::Up));
            continue;
        }
        Action a;
        a.action = r.action;
        a.phase = ActionPhase::Released;
        a.step = in.step;
        a.viewer = viewer_;
        raise(r.element, a);
    }
    releases.clear();
}

} // namespace dv::input
