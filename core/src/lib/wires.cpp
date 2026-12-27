#include "davinci/lib/wires.hpp"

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

// Delivered on the connection it was sent on or not at all: the network reads an event again only to send it on the next connection.
class SentEvent final : public net::RecordSource {
public:
    SentEvent(net::BufferHandle bytes, std::shared_ptr<std::atomic<bool>> lost) : bytes_(std::move(bytes)), lost_(std::move(lost)) {}

    std::uint64_t size() const noexcept override { return bytes_.size(); }
    std::uint64_t retained_bytes(std::size_t window) const noexcept override { return bytes_.retained_bytes(window); }

    net::BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset < read_) *lost_ = true;
        if (*lost_) return {};
        read_ = offset + max_bytes;
        return bytes_.read_chunk(offset, max_bytes);
    }

private:
    net::ResidentSource bytes_;
    std::shared_ptr<std::atomic<bool>> lost_;
    mutable std::uint64_t read_ = 0;
};

// The type goes by its name, since each machine numbers event types on its own; its length comes first, so this is never the network's first message.
net::Record record_of(const Store& s, const Event& e, std::shared_ptr<std::atomic<bool>> lost) {
    Writer out;
    out.str(s.type(e.type).name.view());
    out.id(e.id);
    out.u64(e.step);
    out.raw(e.bytes.data(), e.bytes.size());
    auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(out.buf()));
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    net::Record record;
    record.traffic = net::TrafficKind::Event;
    record.source = std::make_shared<SentEvent>(std::make_shared<const net::Buffer>(std::move(bytes), view), std::move(lost));
    return record;
}

// What record_of wrote; its type is kNoType when this world has no such event.
RaisedEvent event_in(const Store& s, const std::vector<std::byte>& record) {
    Reader in(record);
    const auto [name, length] = in.bytes();
    RaisedEvent e;
    e.type = s.find_type(std::string_view(reinterpret_cast<const char*>(name), length));
    e.id = in.id();
    e.step = in.u64();
    const size_t size = in.left();
    e.bytes = {in.raw(size), size};
    if (in.failed() || e.type == kNoType || size < s.type(e.type).size) e.type = kNoType;
    return e;
}

} // namespace

void register_types(World& w) {
    using namespace input;
    register_wires<Input, Tap, DoubleTap, LongPress, Drag, Resize, Pinch, Rotate, Escape, Action>(w);
}

Wires::Wires(World& w, net::Links& links) : w_(w), links_(links) {
    w_.keep_step_events();
    links_.handle(net::TrafficKind::Event, [this](net::Arrival&& a) {
        if (arrived_in_ != w_.step_number()) arrived_.clear();
        arrived_in_ = w_.step_number();
        arrived_.push_back(std::move(a));
    });
    library_system(w_, "dv.receive_events", [this](World&) { receive(); });
    library_system(w_, "dv.send_events", [this](World&) { send(); });
}

Wires::~Wires() {
    for (const char* name : {"dv.receive_events", "dv.send_events"}) w_.remove_system(name);
    links_.handle(net::TrafficKind::Event, {});
}

// Where an event goes on from the main node is up to the wire on the main node's own copy of the entity.
void Wires::receive() {
    passing_.clear();
    const std::vector<net::Arrival> arrived = std::exchange(arrived_, {});
    if (arrived_in_ != w_.step_number()) return;
    const Store& s = w_.store();
    const Id here = links_.machine();
    for (const net::Arrival& a : arrived) {
        const RaisedEvent e = event_in(s, a.bytes);
        if (e.type == kNoType) continue;
        const Id to = here == kMainMachine ? named_by(s, e.id, wire_type(s, e.type)) : here;
        if (to == here) w_.emit_raw(e.type, e.id, e.bytes.data(), e.bytes.size(), e.step);
        else if (to) passing_.push_back(event_to(to, e));
    }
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
    for (auto& [link, out] : sending_) flush(link, out);
}

// Once a link has gone down, the events it hasn't delivered are lost.
void Wires::drop_lost() {
    std::erase_if(sending_, [this](const auto& sending) {
        std::atomic<bool>& lost = *sending.second.lost;
        if (!links_.epoch(sending.first)) lost = true;
        return lost.load();
    });
}

// Every event goes over the link to the main node, which has one to each machine.
void Wires::queue(Event e) {
    const net::LinkId main = links_.main_link();
    std::deque<Event>& waiting = sending_[main ? main : links_.link_of(machines::end_to(w_, kMainMachine, e.to))].waiting;
    if (waiting.empty() || !merged(waiting.back(), e)) waiting.push_back(std::move(e));
}

// Hover, stick and mouse positions fold into the event right before them; Pencil and finger points never do.
bool Wires::merged(Event& last, const Event& next) {
    if (last.type != w_.type<input::Input>() || last.type != next.type || last.id != next.id || last.to != next.to) return false;
    input::Input kept, in;
    std::memcpy(&kept, last.bytes.data(), sizeof(kept));
    std::memcpy(&in, next.bytes.data(), sizeof(in));
    if (!input::mergeable(kept, in)) return false;
    input::merge_into(kept, in);
    std::memcpy(last.bytes.data(), &kept, sizeof(kept));
    last.step = next.step;
    return true;
}

// Only a full send queue keeps events for the next step; what a link that is down does not take is lost.
void Wires::flush(net::LinkId link, Sending& out) {
    while (!out.waiting.empty()) {
        const net::Record record = record_of(w_.store(), out.waiting.front(), out.lost);
        if (links_.stack().send(link, std::span<const net::Record>(&record, 1)).code == net::SendCode::Backpressured) return;
        out.waiting.pop_front();
    }
}

} // namespace dv::wires
