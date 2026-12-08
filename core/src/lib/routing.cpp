#include "davinci/lib/routing.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::input {

namespace {

// Pointers whose settled values may still arrive after they lifted.
constexpr size_t kSettleMemory = 64;

bool ends(const Input& in) { return in.kind == Kind::Pointer && (in.phase == Phase::Up || in.phase == Phase::Cancel); }

template <class T> void erase_value(std::vector<T>& v, const T& x) { v.erase(std::remove(v.begin(), v.end(), x), v.end()); }

} // namespace

Vec2d board_point(const Viewer& v, Vec2 screen) {
    double zoom = v.zoom > 0 ? v.zoom : 1;
    return {v.camera.x + (screen.x - v.screen.x / 2) / zoom, v.camera.y + (screen.y - v.screen.y / 2) / zoom};
}

// The deepest element under the point that takes this source raw, inside the element the iPad named if it named one.
Id NodeResolver::find(World& w, const Input& in) {
    for (const Hit& h : picking_.at(in.at, in.step, in.source, radius_)) {
        bool inside = !in.target;
        for (Id e = h.element.id; e && !inside; e = w.parent(e)) inside = e == in.target;
        if (!inside) continue;
        for (Id e = h.element.id; e; e = w.parent(e)) {
            const InputRules* r = w.get<InputRules>(e);
            if (r && (r->raw & bit(in.source))) return e;
            if (e == in.target) return e;
        }
    }
    return in.target;
}

bool NodeResolver::resolve(World& w, Input& in) {
    if (!(in.flags & kResolve)) return in.target && w.alive(in.target);
    bool pointer = in.kind == Kind::Pointer && in.phase != Phase::Hover && in.phase != Phase::HoverEnd;
    Id to;
    if (pointer && in.phase != Phase::Down && captured_.count(in.pointer)) to = captured_[in.pointer];
    else to = find(w, in);
    if (pointer && in.phase == Phase::Down) captured_[in.pointer] = to;
    if (pointer && (in.phase == Phase::Up || in.phase == Phase::Cancel)) captured_.erase(in.pointer);
    if (!to || !w.alive(to)) return false;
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
    if (s.winner == r) s.winner = nullptr;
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
    return it == arenas_.end() || it->second.winner || it->second.members.empty();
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
    if (s.open || s.winner || s.members.empty()) return;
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

void Router::reserve_escape(Factory make) {
    escape_ = std::move(make);
    escape_live_ = escape_ ? escape_(*this, w_.handle(viewer_)) : nullptr;
    if (escape_live_) {
        escape_live_->element = w_.handle(viewer_);
        escape_live_->router = this;
    }
}

void Router::escape() {
    for (auto& [id, p] : pointers_) {
        arena_.cancel(id);
        for (Recognizer* r : p.alongside) r->lost(id);
        p.alongside.clear();
        if (p.raw_to && !p.raw_cancelled) {
            Input c = p.down;
            c.phase = Phase::Cancel;
            deliver_to(p.raw_to, c);
        }
        p.raw_cancelled = p.escaped = true;
    }
    Gesture g;
    g.kind = GestureKind::Escape;
    g.stage = Stage::Ended;
    g.step = screen_step_;
    g.viewer = viewer_;
    raise(viewer_, g);
    retire_recognizers();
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
    it->second.raw_to = raw_consumer(it->second.path, it->second.down.source);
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

void Router::focus(Id element) { w_.set(viewer_, Focus{element}); }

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

void Router::deliver_to(Id element, Input in) {
    if (!w_.alive(element) || (may_change && !may_change(w_, element))) return;
    in.target = element;
    if (owned_here(element)) w_.emit(element, in);
    else out_.push(in);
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

Id Router::raw_consumer(const std::vector<Id>& path, Source source) {
    for (Id e : path) {
        const InputRules* r = w_.get<InputRules>(e);
        if (r && (r->raw & bit(source))) return e;
    }
    return {};
}

void Router::feed(Input in) {
    if (!in.step) in.step = screen_step_;
    if (in.kind == Kind::Pointer || in.kind == Kind::Settle) {
        route_pointer(in);
        return;
    }
    if (in.flags & kPredicted) return;
    if (run_hooks(Hook::Intercept, in)) return;
    switch (in.kind) {
    case Kind::Scroll: {
        Id to = raw_consumer(path_at(in), in.source);
        if (to) deliver_to(to, in);
        else run_hooks(Hook::Unhandled, in);
        break;
    }
    case Kind::PencilTap:
    case Kind::PencilSqueeze:
        route_pencil_gesture(in);
        break;
    default:
        route_focused(in, in.kind == Kind::Key);
        break;
    }
}

std::vector<Id> Router::path_at(const Input& in) {
    std::vector<Id> path;
    for (const Hit& h : picking_.at(in.at, in.step, in.source, board_units(settings_.hit_radius)))
        for (Id e : ancestry(h.element.id))
            if (std::find(path.begin(), path.end(), e) == path.end()) path.push_back(e);
    if (path.empty())
        if (Id r = root(w_)) path.push_back(r);
    return path;
}

void Router::route_pointer(const Input& in) {
    if (escape_live_ && in.kind == Kind::Pointer && in.phase != Phase::Hover && in.phase != Phase::HoverEnd) {
        if (in.phase == Phase::Down) escape_live_->admit(in);
        escape_live_->event(in);
    }
    if (in.kind == Kind::Pointer && (in.phase == Phase::Hover || in.phase == Phase::HoverEnd)) {
        if (!(in.flags & kPredicted) && !run_hooks(Hook::Intercept, in)) route_hover(in);
        return;
    }
    auto it = pointers_.find(in.pointer);
    if (in.flags & kPredicted) {
        if (it != pointers_.end() && !it->second.escaped) {
            for (Recognizer* r : it->second.alongside) r->event(in);
            for (Recognizer* r : arena_.members(in.pointer)) r->event(in);
        }
        return;
    }
    if (run_hooks(Hook::Intercept, in)) return;
    if (in.kind == Kind::Pointer && in.phase == Phase::Down) {
        if (it != pointers_.end()) pointer_end(in.pointer, true);
        Pointer& p = pointers_[in.pointer];
        p.down = in;
        if (loaded && !loaded(Box2::around(in.at, board_units(settings_.hit_radius)))) {
            p.waiting = true;
            p.waited_since = screen_step_;
            p.queued.push_back(in);
            return;
        }
        start(p, in);
        return;
    }
    if (it == pointers_.end()) {
        auto late = std::find_if(ended_.rbegin(), ended_.rend(), [&](const auto& e) { return e.first == in.pointer; });
        if (in.kind == Kind::Settle && late != ended_.rend()) deliver_to(late->second, in);
        else run_hooks(Hook::Unhandled, in);
        return;
    }
    Pointer& p = it->second;
    if (p.waiting) {
        p.queued.push_back(in);
        return;
    }
    if (p.node_resolves) {
        Input r = in;
        r.flags |= kResolve;
        out_.push(r);
        if (ends(in)) pointers_.erase(it);
        return;
    }
    if (!p.escaped && !p.consumed) pointer_record(p, in);
    if (p.consumed && ends(in)) apply_actions(in, p.path);
    if (ends(in)) pointer_end(in.pointer, in.phase == Phase::Cancel);
}

void Router::start(Pointer& p, const Input& down) {
    p.hits = picking_.at(down.at, down.step, down.source, board_units(settings_.hit_radius));
    p.path = path_at(down);
    if (!p.hits.empty() && p.hits.front().mode == HitMode::Node) {
        Id inner = id_image ? id_image(p.hits.front().element.id, p.hits.front().local) : Id{};
        if (inner && w_.alive(inner)) p.path.insert(p.path.begin(), inner);
        else p.node_hit = true;
    }
    if (apply_actions(down, p.path)) {
        p.consumed = true;
        return;
    }
    p.raw_to = raw_consumer(p.path, down.source);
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

// Recognizers of the elements on the path join, deepest first; kinds an element handles itself keep its ancestors' out.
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
}

void Router::deliver_raw(Pointer& p, const Input& in) {
    Recognizer* won = arena_.winner(in.pointer);
    if (won && won->cancels_raw()) {
        if (p.raw_to && !p.raw_cancelled) {
            Input c = in;
            c.kind = Kind::Pointer;
            c.phase = Phase::Cancel;
            deliver_to(p.raw_to, c);
        }
        p.raw_cancelled = true;
        return;
    }
    if (!p.raw_to) {
        if (arena_.members(in.pointer).empty()) run_hooks(Hook::Unhandled, in);
        return;
    }
    Input r = in;
    if (p.node_hit) r.flags |= kResolve;
    deliver_to(p.raw_to, r);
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

void Router::replay_waiting(PointerId id) {
    Pointer& p = pointers_[id];
    std::vector<Input> queued;
    queued.swap(p.queued);
    p.waiting = false;
    start(p, queued.front());
    for (size_t i = 1; i < queued.size(); ++i) {
        auto it = pointers_.find(id);
        if (it == pointers_.end()) break;
        if (!it->second.escaped && !it->second.consumed) pointer_record(it->second, queued[i]);
        if (ends(queued[i])) pointer_end(id, queued[i].phase == Phase::Cancel);
    }
}

void Router::tick(uint64_t now_ns) {
    std::vector<PointerId> ready, overdue;
    for (auto& [id, p] : pointers_) {
        if (!p.waiting) continue;
        if (!loaded || loaded(Box2::around(p.down.at, board_units(settings_.hit_radius)))) ready.push_back(id);
        else if (screen_step_ >= p.waited_since + settings_.load_wait_steps) overdue.push_back(id);
    }
    for (PointerId id : ready) replay_waiting(id);
    for (PointerId id : overdue) {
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
    std::vector<Recognizer*> running;
    for (auto& r : live_) running.push_back(r.get());
    for (Recognizer* r : running)
        if (std::any_of(live_.begin(), live_.end(), [&](const auto& u) { return u.get() == r; })) r->tick(now_ns);
    if (escape_live_) escape_live_->tick(now_ns);
    retire_recognizers();
}

void Router::route_hover(const Input& in) {
    std::vector<Id>& path = hover_[in.pointer];
    if (in.phase != Phase::HoverEnd || path.empty()) path = path_at(in);
    Id to = raw_consumer(path, in.source);
    if (to) deliver_to(to, in);
    else run_hooks(Hook::Unhandled, in);
    if (in.phase == Phase::HoverEnd) hover_.erase(in.pointer);
}

void Router::route_focused(const Input& in, bool actions) {
    std::vector<Id> path = focus_path();
    if (actions && apply_actions(in, path)) return;
    Id to = raw_consumer(path, in.source);
    if (to) deliver_to(to, in);
    else run_hooks(Hook::Unhandled, in);
}

// Pencil gestures with a hover position are hit-tested like a touch, else go to the element holding the Pencil or focus.
void Router::route_pencil_gesture(const Input& in) {
    if (in.flags & kPositioned) {
        std::vector<Id> path = path_at(in);
        if (apply_actions(in, path)) return;
        Id to = raw_consumer(path, Source::Pencil);
        if (to) deliver_to(to, in);
        else run_hooks(Hook::Unhandled, in);
        return;
    }
    if (apply_actions(in, focus_path())) return;
    for (auto& [id, p] : pointers_)
        if (p.down.source == Source::Pencil && p.raw_to) return deliver_to(p.raw_to, in);
    for (auto& [id, path] : hover_) {
        Id to = raw_consumer(path, Source::Pencil);
        if (to) return deliver_to(to, in);
    }
    Id to = raw_consumer(focus_path(), Source::Pencil);
    if (to) deliver_to(to, in);
    else run_hooks(Hook::Unhandled, in);
}

// Contexts in priority order; Focused ones apply while `under` (the focus or the touch's path) includes their element.
bool Router::apply_actions(const Input& in, const std::vector<Id>& under) {
    struct Ctx {
        Id element;
        ActionContext c;
    };
    std::vector<Ctx> contexts;
    bool pointer = in.kind == Kind::Pointer;
    w_.query<const ActionContext>().each([&](Id id, const ActionContext& c) {
        if (!c.enabled) return;
        bool on_path = std::find(under.begin(), under.end(), id) != under.end();
        if ((pointer || c.scope == Scope::Focused) && !on_path) return;
        contexts.push_back({id, c});
    });
    std::stable_sort(contexts.begin(), contexts.end(), [](const Ctx& a, const Ctx& b) { return a.c.priority > b.c.priority; });
    for (const Ctx& ctx : contexts) {
        const std::vector<std::byte>* list = ctx.c.bindings ? w_.payloads().held(ctx.c.bindings, w_.step_number()) : nullptr;
        if (!list) continue;
        size_t n = list->size() / sizeof(Binding);
        bool matched = false;
        for (size_t i = 0; i < n; ++i) {
            Binding b;
            std::memcpy(&b, list->data() + i * sizeof(Binding), sizeof(Binding));
            matched = apply_binding(b, in, ctx.element) || matched;
        }
        if (matched && ctx.c.sink) return true;
    }
    return false;
}

bool Router::apply_binding(const Binding& b, const Input& in, Id context) {
    if (b.kind != in.kind || b.source != in.source || (b.mods & in.mods) != b.mods) return false;
    if (in.kind != Kind::Pointer && b.code != in.code) return false;
    bool pressed = in.phase == Phase::Down;
    bool released = in.phase == Phase::Up || in.phase == Phase::Cancel;
    if (in.kind == Kind::PencilTap) pressed = true;
    if (!pressed && !released) return true;
    if (b.remap_to) {
        Input out = in;
        out.kind = b.remap_kind;
        out.source = b.remap_source;
        out.code = b.remap_code;
        out.phase = pressed ? Phase::Down : Phase::Up;
        deliver_to(b.remap_to, out);
        if (in.kind == Kind::PencilTap) {
            out.phase = Phase::Up;
            deliver_to(b.remap_to, out);
        }
        return true;
    }
    Action a;
    a.action = b.action;
    a.phase = pressed ? ActionPhase::Pressed : ActionPhase::Released;
    a.step = in.step;
    a.viewer = viewer_;
    raise(context, a);
    if (in.kind == Kind::PencilTap) {
        a.phase = ActionPhase::Released;
        raise(context, a);
    }
    return true;
}

} // namespace dv::input
