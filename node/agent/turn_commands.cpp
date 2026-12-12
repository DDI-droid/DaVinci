#include "agent/turn_commands.hpp"

#include <algorithm>
#include <bit>
#include <unordered_map>

#include "agent/commands.hpp"
#include "agent/protocol.hpp"
#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::board_process {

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
    case ReqOp::Move:
        add(cb, Command::Move, [&](Writer& w) {
            w.u16(q.device);
            w.bytes(q.value.data(), q.value.size());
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
        on(Command::Move, [this](Reader& r) {
            uint16_t device = r.u16();
            std::span<const std::byte> v = bytes_of(r);
            bool valid = v.size() >= kMoveHeader && uint8_t(v[0]) <= uint8_t(Handover::Now);
            Handover mode = valid ? Handover(v[0]) : Handover::LastChanges;
            uint32_t wait_ms = 0;
            if (valid) std::memcpy(&wait_ms, v.data() + 1, sizeof(wait_ms));
            std::vector<Id> ids;
            for (size_t at = kMoveHeader; valid && at + sizeof(uint64_t) <= v.size(); at += sizeof(uint64_t)) {
                uint64_t id;
                std::memcpy(&id, v.data() + at, sizeof(id));
                ids.push_back(Id(id));
            }
            float wait = float(wait_ms) / 1000.0f;
            return [this, ids = std::move(ids), device, mode, wait] { done(w_.move(ids, device, mode, wait)); };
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
    // An id the board process reserved from the board's own counter.
    bool reserved(Id id) const {
        uint16_t me = w_.device();
        return id.device() == me && id.counter() && id.counter() < w_.store().next_counter(me);
    }
    TypeId register_type(const TypeDesc& d) {
        TypeId t = register_agent_type(w_, d);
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

// The board's own types keep the layout they were built with; agent code's types carry their source.
TypeId register_agent_type(World& board, const TypeDesc& d) {
    if (!sound(d)) return kNoType;
    const Store& s = board.store();
    TypeId t = s.find_type(d.name);
    if (t != kNoType && s.type(t).layout_hash == layout_hash(d)) return t;
    if (t != kNoType && s.type(t).source.view().empty()) return kNoType;
    return board.component(d);
}

CommandsApplied apply_commands(World& board, std::span<const std::byte> commands) {
    CommandsApplied out;
    Applier(board, out).apply(commands);
    return out;
}

} // namespace dv::board_process
