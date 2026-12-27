#include "davinci/lib/wires.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/net/sources.hpp"

namespace dv::wires {

namespace {

template <class... Events> void register_wires(World& w) { (w.type<SendTo<Events>>(), ...); }

// The component that wires events of this type, if the board has it.
TypeId wire_type(const Store& s, TypeId event) { return event < s.type_count() ? s.find_type(wire_name(s.type(event).name.view())) : kNoType; }

// The machine the entity's wire names; null without a wire.
Id named_by(const Store& s, Id id, TypeId wire) {
    const void* machine = s.get(id, wire);
    return machine ? *static_cast<const Id*>(machine) : Id{};
}

Event event_to(Id machine, const RaisedEvent& e) {
    return {machine, e.type, e.id, e.step, std::vector<std::byte>(e.bytes.begin(), e.bytes.end())};
}

// What a record holds, in its first byte, which is never that of the network's first message: an event, bytes and their hash, or the hash of bytes asked for.
enum class Kind : uint8_t { Event, Bytes, Ask };

using Lost = std::shared_ptr<std::atomic<bool>>;

// Delivered on the connection it was sent on or not at all: the network reads a record again only to send it on the next connection.
template <class Source> class SentOnce final : public net::RecordSource {
public:
    SentOnce(Source source, Lost lost) : source_(std::move(source)), lost_(std::move(lost)) {}

    std::uint64_t size() const noexcept override { return source_.size(); }
    std::uint64_t retained_bytes(std::size_t window) const noexcept override { return source_.retained_bytes(window); }

    net::BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset < read_) *lost_ = true;
        if (*lost_) return {};
        read_ = offset + max_bytes;
        return source_.read_chunk(offset, max_bytes);
    }

private:
    Source source_;
    Lost lost_;
    mutable std::uint64_t read_ = 0;
};

template <class Source> net::Record sent_once(Source source, Lost lost) {
    net::Record record;
    record.traffic = net::TrafficKind::Event;
    record.source = std::make_shared<SentOnce<Source>>(std::move(source), std::move(lost));
    return record;
}

net::Record record_of(Writer written, Lost lost) {
    auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(written.buf()));
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    return sent_once(net::ResidentSource(std::make_shared<const net::Buffer>(std::move(bytes), view)), std::move(lost));
}

// The type goes by its name, since each machine numbers event types on its own.
net::Record record_of(const Store& s, const Event& e, Lost lost) {
    Writer out;
    out.u8(uint8_t(Kind::Event));
    out.str(s.type(e.type).name.view());
    out.id(e.id);
    out.u64(e.step);
    out.u8(e.shared);
    out.raw(e.bytes.data(), e.bytes.size());
    return record_of(std::move(out), std::move(lost));
}

Writer headed(Kind kind, Hash128 named) {
    Writer out;
    out.u8(uint8_t(kind));
    out.put(named);
    return out;
}

// The bytes stay where they are stored and are copied chunk by chunk, as the network sends them; null says they aren't here.
net::Record record_of(Hash128 named, std::shared_ptr<const PayloadBytes> bytes, Lost lost) {
    const std::vector<std::byte> head = headed(Kind::Bytes, named).buf();
    const std::uint64_t size = head.size() + (bytes ? bytes->size() : 0);
    const auto fill = [head, bytes = std::move(bytes)](std::uint64_t offset, std::span<std::byte> out) {
        const size_t of_head = offset < head.size() ? std::min(out.size(), head.size() - size_t(offset)) : 0;
        if (of_head) std::memcpy(out.data(), head.data() + offset, of_head);
        if (of_head < out.size()) std::memcpy(out.data() + of_head, bytes->data() + (size_t(offset) + of_head - head.size()), out.size() - of_head);
    };
    return sent_once(net::GeneratedSource(size, fill), std::move(lost));
}

// The event a record holds, and whether its entity is shared; its type is kNoType when this world has no such event.
std::pair<RaisedEvent, bool> event_in(const Store& s, const std::vector<std::byte>& record) {
    Reader in(record);
    in.u8();
    const auto [name, length] = in.bytes();
    RaisedEvent e;
    e.type = s.find_type(std::string_view(reinterpret_cast<const char*>(name), length));
    e.id = in.id();
    e.step = in.u64();
    const bool shared = in.u8() != 0;
    const size_t size = in.left();
    e.bytes = {in.raw(size), size};
    if (in.failed() || e.type == kNoType || size < s.type(e.type).size) e.type = kNoType;
    return {e, shared};
}

} // namespace

void register_types(World& w) {
    using namespace input;
    register_wires<Input, Tap, DoubleTap, LongPress, Drag, Resize, Pinch, Rotate, Escape, Action>(w);
}

Wires::Wires(World& w, net::Links& links) : w_(w), links_(links) {
    w_.keep_step_events();
    links_.handle(net::TrafficKind::Event, [this](net::Arrival&& a) { arrived(std::move(a)); });
    library_system(w_, "dv.receive_events", [this](World&) { receive(); });
    library_system(w_, "dv.send_events", [this](World&) { send(); });
}

Wires::~Wires() {
    for (const char* name : {"dv.receive_events", "dv.send_events"}) w_.remove_system(name);
    links_.handle(net::TrafficKind::Event, {});
}

// Bytes are stored as they arrive, and those asked for sent, so an event finds here what was sent before it.
void Wires::arrived(net::Arrival&& a) {
    Reader in(a.bytes);
    const Kind kind = Kind(in.u8());
    if (kind == Kind::Event) {
        if (arrived_in_ != w_.step_number()) arrived_.clear();
        arrived_in_ = w_.step_number();
        arrived_.push_back(std::move(a));
        return;
    }
    drop_lost();
    Link& link = on(a.link);
    if (kind == Kind::Bytes) store(link, in);
    else link.waiting.push_back(bytes_of(in.get<Hash128>(), link));
}

// What was asked for and isn't there any more comes without its bytes, and the event that waits for it is dropped.
void Wires::store(Link& link, Reader& in) {
    const Hash128 named = in.get<Hash128>();
    const size_t size = in.left();
    const Hash128 stored = w_.payloads().put(in.raw(size), size, w_.step_number());
    link.crossed.insert(stored);
    if (link.asked != named) return;
    link.asked = {};
    if (stored != named && !link.behind.empty()) link.behind.pop_front();
}

// Only their name while they are still being read, so what follows them waits too.
Wires::Sent Wires::bytes_of(Hash128 named, const Link& link) {
    Payloads& p = w_.payloads();
    if (!p.held(named, w_.step_number()) && p.being_read(named)) return named;
    return record_of(named, p.share(named), link.lost);
}

void Wires::receive() {
    drop_lost();
    passing_.clear();
    for (auto& [id, link] : links_in_use_)
        while (!link.behind.empty() && raise(link, link.behind.front())) link.behind.pop_front();
    std::vector<net::Arrival> events = std::exchange(arrived_, {});
    if (arrived_in_ != w_.step_number()) return;
    for (net::Arrival& a : events) {
        Link& link = on(a.link);
        if (!link.behind.empty() || !raise(link, a)) link.behind.push_back(std::move(a));
    }
}

// Events go ahead of state, so an event's type or entity may still be on its way: to a machine with the main node's next steps, to the main node with an id it hasn't read, to either one held back until its bytes are there.
bool Wires::ahead_of_state(const RaisedEvent& e, bool shared) const {
    const Store& s = w_.store();
    const bool no_entity = shared && !s.alive(e.id);
    const Id here = links_.machine();
    if (here != kMainMachine && (no_entity || e.type == kNoType) && e.step >= w_.board_step()) return true;
    if (!no_entity) return false;
    if (here == kMainMachine && e.id.counter() >= s.next_counter(e.id.device())) return true;
    const SyncCursor* read = w_.get<SyncCursor>(here == kMainMachine ? Id(e.id.device(), 1) : here);
    return read && sync::is_held(*read, e.id.counter());
}

// False while the event waits for the state it was raised in or for bytes it names, which are asked for once this machine's files turn out not to have them; where it goes on from the main node is up to the wire on the main node's own copy of the entity.
bool Wires::raise(Link& link, const net::Arrival& a) {
    const Store& s = w_.store();
    const auto [e, shared] = event_in(s, a.bytes);
    if (ahead_of_state(e, shared)) {
        link.asked = {}; // An event dropped before this one had asked.
        return false;
    }
    if (e.type == kNoType || (shared && !s.alive(e.id))) return true;
    const Id here = links_.machine();
    const Id to = here == kMainMachine ? named_by(s, e.id, wire_type(s, e.type)) : here;
    if (to != here && !to) return true;
    Hash128 missing;
    for_each_hash_in(s.type(e.type), e.bytes.data(), [&](Hash128 named) {
        Payloads& p = w_.payloads();
        if (!p.touch(named, w_.step_number()) && !p.held(named, w_.step_number())) missing = named;
    });
    if (missing) {
        if (w_.payloads().being_read(missing)) return false;
        if (link.asked != missing) link.waiting.push_back(record_of(headed(Kind::Ask, missing), link.lost));
        link.asked = missing;
        return false;
    }
    if (to == here) w_.emit_raw(e.type, here == kMainMachine ? share::raised_on(w_, e.id) : e.id, e.bytes.data(), e.bytes.size(), e.step);
    else passing_.push_back(event_to(to, e));
    return true;
}

void Wires::send() {
    drop_lost();
    for (Event& e : passing_) queue(std::move(e));
    passing_.clear();
    const Store& s = w_.store();
    TypeId type = kNoType, wire = kNoType;
    w_.step_events([&](const RaisedEvent& e) {
        if (e.type != type) {
            type = e.type;
            wire = wire_type(s, type);
        }
        const Id to = named_by(s, e.id, wire);
        if (to && to != links_.machine()) queue(event_to(to, e));
    });
    for (auto& [id, link] : links_in_use_) flush(id, link);
}

// Once a link's connection has gone, what it hasn't delivered is lost, and so is what waited for bytes from it.
void Wires::drop_lost() {
    std::erase_if(links_in_use_, [this](const auto& used) {
        const Link& link = used.second;
        const bool gone = *link.lost || links_.connection(used.first) != link.connection;
        if (gone) *link.lost = true;
        return gone;
    });
}

Wires::Link& Wires::on(net::LinkId id) {
    const auto [used, fresh] = links_in_use_.try_emplace(id);
    if (fresh) used->second.connection = links_.connection(id);
    return used->second;
}

// The direct connection between two machines while there is one, else the link to the main node, which has one to each machine.
net::LinkId Wires::link_to(Id machine) {
    return machine == kMainMachine ? links_.main_link() : links_.link_of(machines::route(w_, links_.machine(), machine));
}

// Bytes that crossed the link stay out, and to the main node those a component here names, as sync takes them there; it asks for any it lacks.
void Wires::queue(Event e) {
    const net::LinkId id = link_to(e.to);
    Link& link = on(id);
    const bool synced = id == links_.main_link();
    e.shared = machines::machine_of(w_, e.id) == (synced ? links_.machine() : e.to);
    for_each_hash_in(w_.store().type(e.type), e.bytes.data(), [&](Hash128 named) {
        if (link.crossed.insert(named).second && !(synced && w_.payloads().refs(named))) link.waiting.push_back(bytes_of(named, link));
    });
    if (!merged(link, e)) link.waiting.push_back(std::move(e));
}

// Hover, stick and mouse positions fold into those that still wait; Pencil and finger points never do.
bool Wires::merged(Link& link, const Event& next) {
    if (next.type != w_.type<input::Input>()) return false;
    const auto input_of = [&](auto& waiting) {
        Event* e = std::get_if<Event>(&waiting);
        return e && e->type == next.type ? reinterpret_cast<input::Input*>(e->bytes.data()) : nullptr;
    };
    const auto same_way = [&](const auto& waiting) {
        const Event& e = std::get<Event>(waiting);
        return e.id == next.id && e.to == next.to;
    };
    input::Input in;
    std::memcpy(&in, next.bytes.data(), sizeof(in));
    if (!input::fold(link.waiting, in, input_of, same_way)) return false;
    std::get<Event>(link.waiting.back()).step = next.step;
    return true;
}

// Only a full send queue and bytes still being read keep anything for the next step; what a link that is down does not take is lost.
void Wires::flush(net::LinkId id, Link& link) {
    while (!link.waiting.empty()) {
        Sent& next = link.waiting.front();
        if (const Hash128* read = std::get_if<Hash128>(&next)) next = bytes_of(*read, link);
        if (std::holds_alternative<Hash128>(next)) return;
        const Event* e = std::get_if<Event>(&next);
        const net::Record record = e ? record_of(w_.store(), *e, link.lost) : std::get<net::Record>(next);
        if (links_.stack().send(id, std::span<const net::Record>(&record, 1)).code == net::SendCode::Backpressured) return;
        link.waiting.pop_front();
    }
}

} // namespace dv::wires
