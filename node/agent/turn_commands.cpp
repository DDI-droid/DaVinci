#include "agent/turn_commands.hpp"

#include <algorithm>
#include <bit>
#include <unordered_map>

#include "agent/commands.hpp"
#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::agent {

namespace {

// What agent code may ask of a type it registers: everything but marks only the store sets.
constexpr uint32_t kAgentTypeFlags = kTypeTag | kTypeNoSync | kTypeNoSave | kTypeNoCopy;
constexpr uint32_t kMostAlign = 4096;
constexpr size_t kMostNameChars = 256;

template <class F> void add(CommandBuffer& cb, Command kind, F&& body) { cb.add(uint16_t(kind), std::forward<F>(body)); }

std::span<const std::byte> bytes_of(Reader& r) {
    std::pair<const std::byte*, size_t> b = r.bytes();
    return {b.first, b.second};
}

void put_desc(Writer& w, const TypeDesc& d) {
    w.str(d.name);
    w.u32(d.version);
    w.u32(d.size);
    w.u32(d.align);
    w.u32(d.flags);
    w.u8(uint8_t(d.storage));
    w.var(d.fields.size());
    for (const FieldDesc& f : d.fields) {
        w.str(f.name);
        w.u32(f.offset);
        w.u32(f.size);
        w.u32(f.count);
        w.u8(uint8_t(f.kind));
        w.u8(uint8_t(f.delivery));
    }
    w.str(d.source);
    w.bytes(d.defaults.data(), d.defaults.size());
}

TypeDesc get_desc(Reader& r) {
    TypeDesc d;
    d.name = r.str();
    d.version = r.u32();
    d.size = r.u32();
    d.align = r.u32();
    d.flags = r.u32();
    d.storage = Storage(r.u8());
    d.fields.resize(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (FieldDesc& f : d.fields) {
        f.name = r.str();
        f.offset = r.u32();
        f.size = r.u32();
        f.count = r.u32();
        f.kind = Scalar(r.u8());
        f.delivery = Delivery(r.u8());
    }
    d.source = r.str();
    std::span<const std::byte> defaults = bytes_of(r);
    d.defaults.assign(defaults.begin(), defaults.end());
    return d;
}

void put_set(Writer& w, Id id, TypeId t, bool has_value, std::span<const std::byte> value) {
    w.id(id);
    w.u32(t);
    w.u8(has_value);
    w.bytes(value.data(), value.size());
}

void put_change(CommandBuffer& cb, const StructChange& c) {
    using K = StructChange::Kind;
    switch (c.kind) {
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
    }
}

void put_request(CommandBuffer& cb, const Request& q) {
    switch (q.op) {
    case ReqOp::Set: add(cb, Command::Set, [&](Writer& w) { put_set(w, q.target, q.type, true, q.value); }); return;
    case ReqOp::Remove:
        add(cb, Command::Remove, [&](Writer& w) {
            w.id(q.target);
            w.u32(q.type);
        });
        return;
    case ReqOp::Destroy: add(cb, Command::Destroy, [&](Writer& w) { w.id(q.target); }); return;
    case ReqOp::Parent:
        add(cb, Command::Parent, [&](Writer& w) {
            w.id(q.target);
            w.id(q.parent);
        });
        return;
    case ReqOp::TakeAuthority: add(cb, Command::Take, [&](Writer& w) { w.id(q.target); }); return;
    case ReqOp::Move:
        add(cb, Command::Move, [&](Writer& w) {
            w.id(q.target);
            w.u16(q.device);
        });
        return;
    case ReqOp::Event:
        add(cb, Command::Event, [&](Writer& w) {
            w.id(q.target);
            w.u32(q.type);
            w.bytes(q.value.data(), q.value.size());
        });
        return;
    // Only Access checks name it; a world never queues one.
    case ReqOp::Create: return;
    }
}

// A layout the store can hold: named, aligned, every field inside it, marked only as agent code may mark it.
bool sound(const TypeDesc& d) {
    if (d.name.empty() || d.name.size() > kMostNameChars) return false;
    if (!std::has_single_bit(d.align) || d.align > kMostAlign || d.size % d.align) return false;
    if ((d.flags & ~kAgentTypeFlags) || uint8_t(d.storage) > uint8_t(Storage::Sparse)) return false;
    if (!d.defaults.empty() && d.defaults.size() != d.size) return false;
    for (const FieldDesc& f : d.fields) {
        if (uint8_t(f.kind) > uint8_t(Scalar::Hash128) || uint8_t(f.delivery) > uint8_t(Delivery::OnRequest)) return false;
        if (uint64_t(f.offset) + uint64_t(f.size) * f.count > d.size) return false;
    }
    return true;
}

// The board's own types keep the layout they were built with; agent code's types carry their source.
bool built_in(const Store& s, const std::string& name) {
    TypeId t = s.find_type(name);
    return t != kNoType && s.type(t).source.view().empty();
}

// Applies one turn's commands, holding what the turn's registrations bound its placeholders to.
class Applier {
public:
    Applier(World& board, CommandsApplied& out) : w_(board), out_(out) {
        on(Command::Payload, [this](Reader& r) {
            std::span<const std::byte> v = bytes_of(r);
            return [this, v] { w_.payloads().put(v.data(), v.size(), w_.board_step()); };
        });
        on(Command::Register, [this](Reader& r) {
            TypeId placeholder = r.u32();
            TypeDesc d = get_desc(r);
            return [this, placeholder, d = std::move(d)] { bound_[placeholder] = register_type(d); };
        });
        on(Command::Create, [this](Reader& r) {
            Id id = r.id(), parent = r.id();
            return [this, id, parent] { done(reserved(id) && w_.create_with_id(id, parent)); };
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
            return [this, id, t, has, v] { set(id, type(t), has ? v.data() : nullptr, v.size()); };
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
        on(Command::Take, [this](Reader& r) {
            Id id = r.id();
            return [this, id] { w_.take(id); };
        });
        on(Command::Move, [this](Reader& r) {
            Id id = r.id();
            uint16_t device = r.u16();
            return [this, id, device] { w_.move_to(id, device); };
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
    template <class F> void on(Command kind, F&& read) {
        applier_.on(uint16_t(kind), [read = std::forward<F>(read)](Reader& r) -> CommandApplier::Action { return read(r); });
    }
    void done(bool ok) { out_.refused += !ok; }
    TypeId type(TypeId t) const {
        auto it = bound_.find(t);
        return it == bound_.end() ? t : it->second;
    }
    bool known(TypeId t) const { return t < w_.store().type_count(); }
    // An id the agent process reserved from the board's own counter.
    bool reserved(Id id) const {
        uint16_t me = w_.device();
        return id.device() == me && id.counter() && id.counter() < w_.store().next_counter(me);
    }
    TypeId register_type(const TypeDesc& d) {
        TypeId t = sound(d) && !built_in(w_.store(), d.name) ? w_.component(d) : kNoType;
        done(t != kNoType);
        return t;
    }
    void set(Id id, TypeId t, const void* value, size_t n) {
        bool fits = known(t) && (!value || n == w_.store().type(t).size);
        done(fits && w_.set_raw(id, t, value));
    }

    World& w_;
    CommandsApplied& out_;
    CommandApplier applier_;
    std::unordered_map<TypeId, TypeId> bound_;
};

} // namespace

TurnCommands::TurnCommands(World& w) : w_(w) {
    w_.set_deferred(true);
    w_.payloads().on_put = [this](Hash128, const void* data, size_t n) {
        auto* p = static_cast<const std::byte*>(data);
        payloads_.emplace_back(p, p + n);
    };
}

std::vector<std::byte> TurnCommands::take() {
    CommandBuffer cb;
    for (const std::vector<std::byte>& p : payloads_) add(cb, Command::Payload, [&](Writer& w) { w.bytes(p.data(), p.size()); });
    payloads_.clear();
    for (const StructChange& c : w_.take_structure()) put_change(cb, c);
    for (const Request& q : w_.take_requests()) put_request(cb, q);
    return cb.take();
}

CommandsApplied apply_commands(World& board, std::span<const std::byte> commands) {
    CommandsApplied out;
    Applier(board, out).apply(commands);
    return out;
}

} // namespace dv::agent
