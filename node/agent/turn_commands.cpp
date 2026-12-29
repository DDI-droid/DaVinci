#include "agent/turn_commands.hpp"

#include <algorithm>
#include <unordered_map>
#include <utility>

#include "agent/agent_components.hpp"
#include "agent/behaviors.hpp"
#include "agent/commands.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

template <class F> void add(CommandBuffer& cb, Command kind, F&& body) { cb.add(uint16_t(kind), std::forward<F>(body)); }

std::span<const std::byte> bytes_of(Reader& r) {
    std::pair<const std::byte*, size_t> b = r.bytes();
    return {b.first, b.second};
}

void put_set(Writer& w, Id id, TypeId t, bool has_value, std::span<const std::byte> value) {
    w.id(id);
    w.u32(t);
    w.u8(has_value);
    w.bytes(value.data(), value.size());
}

Registered registered(World::SystemAsk& a) {
    using Kind = World::SystemAsk::Kind;
    Registered r;
    const uint64_t behavior = Behaviors::get().behavior(a.code.at), queries = Behaviors::get().behavior(reinterpret_cast<void*>(a.code.queries));
    if (a.kind == Kind::Observe || a.kind == Kind::RemoveObserver)
        r.observers.push_back({std::move(a.name), behavior, std::move(a.type), a.hears, a.entity, a.existing, a.kind == Kind::RemoveObserver, a.machine});
    else r.systems.push_back({std::move(a.name), behavior, a.kind, a.how_often, a.agent, a.on, a.entity, std::move(a.place), a.asynchronous, a.machine, queries});
    return r;
}

void put_change(CommandBuffer& cb, const StructChange& c, std::vector<World::SystemAsk>::iterator& next_ask) {
    using K = StructChange::Kind;
    switch (c.kind) {
    case K::Ask: add(cb, Command::Asked, [&](Writer& w) { put_registered(w, registered(*next_ask++)); }); return;
    case K::Register:
        add(cb, Command::Register, [&](Writer& w) {
            w.u32(c.type);
            put_desc(w, c.desc);
        });
        return;
    case K::Create:
        add(cb, Command::Create, [&](Writer& w) {
            w.id(c.id);
            w.id(c.parent);
            w.raw(c.value.data(), c.value.size());
        });
        return;
    case K::Destroy: add(cb, Command::Destroy, [&](Writer& w) { w.id(c.id); }); return;
    case K::Set: add(cb, Command::Set, [&](Writer& w) { put_set(w, c.id, c.type, c.has_value, c.value); }); return;
    case K::Remove:
        add(cb, Command::Remove, [&](Writer& w) {
            w.id(c.id);
            w.u32(c.type);
        });
        return;
    case K::Parent:
        add(cb, Command::Parent, [&](Writer& w) {
            w.id(c.id);
            w.id(c.parent);
        });
        return;
    case K::Copy:
        add(cb, Command::Copy, [&](Writer& w) {
            w.id(c.id);
            w.id(c.parent);
            w.id(c.source);
        });
        return;
    case K::Twin:
    case K::ToFront:
    case K::PlaceAbove:
        add(cb, c.kind == K::Twin ? Command::Twin : c.kind == K::ToFront ? Command::ToFront : Command::PlaceAbove, [&](Writer& w) {
            w.id(c.id);
            w.id(c.source);
        });
        return;
    case K::Event:
        add(cb, Command::Event, [&](Writer& w) {
            w.id(c.id);
            w.u32(c.type);
            w.bytes(c.value.data(), c.value.size());
        });
        return;
    }
}

// Applies one turn's commands, holding what the turn's registrations bound its placeholders to.
class Applier {
public:
    Applier(World& board, CommandsApplied& out, const std::function<void(const Registered&)>& ask) : w_(board), out_(out) {
        on(Command::Payload, [this](Reader& r) {
            std::span<const std::byte> v = bytes_of(r);
            return [this, v] { w_.payloads().put(v.data(), v.size(), w_.board_step()); };
        });
        on(Command::Fetch, [this](Reader& r) {
            Hash128 h = r.get<Hash128>();
            bool ask = r.u8() != 0;
            return [this, h, ask] { ask ? w_.payloads().fetch(h, w_.board_step()) : w_.payloads().held(h, w_.board_step()); };
        });
        on(Command::Register, [this](Reader& r) {
            TypeId placeholder = r.u32();
            TypeDesc d = get_desc(r);
            return [this, placeholder, d = std::move(d)] { bound_[placeholder] = register_type(d); };
        });
        on(Command::Create, [this](Reader& r) {
            Id id = r.id(), parent = r.id();
            Given values;
            while (!r.done()) {
                const TypeId t = r.u32();
                values.emplace_back(t, bytes_of(r));
            }
            return [this, id, parent, values = std::move(values)] { create(id, parent, values); };
        });
        on(Command::Destroy, [this](Reader& r) {
            Id id = r.id();
            return [this, id] { done(w_.destroy(id)); };
        });
        on(Command::Set, [this](Reader& r) {
            Id id = r.id();
            TypeId t = r.u32();
            bool has = r.u8() != 0;
            std::span<const std::byte> v = bytes_of(r);
            return [this, id, t, has, v] { set(id, type(t), has, v); };
        });
        on(Command::Remove, [this](Reader& r) {
            Id id = r.id();
            TypeId t = r.u32();
            return [this, id, t] { done(known(type(t)) && w_.remove_raw(id, type(t))); };
        });
        on(Command::Parent, [this](Reader& r) {
            Id id = r.id(), parent = r.id();
            return [this, id, parent] { done(w_.set_parent(id, parent)); };
        });
        on(Command::Copy, [this](Reader& r) {
            Id root = r.id(), parent = r.id(), source = r.id();
            return [this, root, parent, source] { done(reserved(root) && w_.copy_as(source, parent, root)); };
        });
        on(Command::Twin, [this](Reader& r) {
            Id root = r.id(), source = r.id();
            return [this, root, source] { done(reserved(root) && w_.copy_as(source, w_.parent(source), root)); };
        });
        on(Command::ToFront, [this](Reader& r) {
            Id id = r.id();
            r.id();
            return [this, id] { done(order::to_front(w_, id)); };
        });
        on(Command::PlaceAbove, [this](Reader& r) {
            Id id = r.id(), below = r.id();
            return [this, id, below] { done(order::place_above(w_, id, below)); };
        });
        on(Command::Asked, [&ask](Reader& r) {
            return [&ask, asked = get_registered(r)] { ask(asked); };
        });
        on(Command::Event, [this](Reader& r) {
            Id id = r.id();
            TypeId t = r.u32();
            std::span<const std::byte> v = bytes_of(r);
            return [this, id, t, v] { done(known(type(t)) && w_.send_raw(id, type(t), v.data(), v.size())); };
        });
    }

    void apply(std::span<const std::byte> commands) {
        CommandApplier::Result r = applier_.apply(commands);
        out_.applied = r.applied;
        out_.error = std::move(r.error);
    }

private:
    using Given = std::vector<std::pair<TypeId, std::span<const std::byte>>>;
    template <class F> void on(Command kind, F&& read) {
        applier_.on(uint16_t(kind), [read = std::forward<F>(read)](Reader& r) -> CommandApplier::Action { return read(r); });
    }
    void done(bool ok) { out_.refused += !ok; }
    TypeId type(TypeId t) const {
        auto it = bound_.find(t);
        return it == bound_.end() ? t : it->second;
    }
    bool known(TypeId t) const { return t < w_.store().type_count(); }
    // An id the code process reserved from the board's own counter.
    bool reserved(Id id) const {
        uint16_t me = w_.device();
        return id.device() == me && id.counter() && id.counter() < w_.store().next_counter(me);
    }
    TypeId register_type(const TypeDesc& d) {
        TypeId t = bring_type(w_, d);
        done(t != kNoType);
        return t;
    }
    bool fits(TypeId t, size_t n) const { return known(t) && n == w_.store().type(t).size; }
    // Without `over` the value is only what a new component starts with.
    void set(Id id, TypeId t, bool over, std::span<const std::byte> value) {
        const bool defaults = known(t) && value.empty() && !over;
        const void* v = value.empty() ? nullptr : value.data();
        done((defaults || fits(t, value.size())) && (over ? w_.set_raw(id, t, v) : w_.add_raw(id, t, v)));
    }
    void create(Id id, Id parent, const Given& given) {
        std::vector<ComponentValue> values;
        for (const auto& [t, v] : given) {
            if (fits(type(t), v.size())) values.push_back({type(t), v.data()});
            else done(false);
        }
        done(reserved(id) && w_.create_with_id(id, parent, values));
    }

    World& w_;
    CommandsApplied& out_;
    CommandApplier applier_;
    std::unordered_map<TypeId, TypeId> bound_;
};

} // namespace

std::vector<std::byte> put_ask(World::SystemAsk& a) {
    Writer w;
    put_registered(w, registered(a));
    return std::move(w.buf());
}

TurnCommands::TurnCommands(World& w) : w_(w) {
    w_.set_deferred(true);
    Payloads& p = w_.payloads();
    p.on_put = [this](Hash128, const void* data, size_t n) { puts_.emplace_back(static_cast<const std::byte*>(data), n); };
    p.on_miss = [this](Hash128 h, bool ask) { missed_[h] |= ask; };
}

std::vector<std::byte> TurnCommands::take() {
    CommandBuffer cb;
    for (std::span<const std::byte> p : puts_) add(cb, Command::Payload, [&](Writer& w) { w.bytes(p.data(), p.size()); });
    for (const std::pair<const Hash128, bool>& m : missed_)
        add(cb, Command::Fetch, [&](Writer& w) {
            w.raw(&m.first, sizeof(Hash128));
            w.u8(m.second);
        });
    puts_.clear();
    missed_.clear();
    // From here on they are the board's.
    w_.payloads().sweep(~uint64_t(0), 0);
    std::vector<World::SystemAsk> asks = w_.take_asks();
    auto next_ask = asks.begin();
    for (const StructChange& c : w_.take_structure()) put_change(cb, c, next_ask);
    return cb.take();
}

CommandsApplied apply_commands(World& board, std::span<const std::byte> commands, const std::function<void(const Registered&)>& ask) {
    CommandsApplied out;
    const ProblemsTo reported(board, [&out](const std::string& why) { out.reported += why + "\n"; });
    Applier(board, out, ask).apply(commands);
    return out;
}

} // namespace dv::code_process
