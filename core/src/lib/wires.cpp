#include "davinci/lib/wires.hpp"

#include "davinci/input.hpp"
#include "davinci/lib/routing.hpp"

namespace dv::wires {

namespace {

template <class... Events> void register_wires(World& w) { (w.type<SendTo<Events>>(), ...); }

} // namespace

void register_types(World& w) {
    using namespace input;
    register_wires<Input, Tap, DoubleTap, LongPress, Drag, Resize, Pinch, Rotate, Escape, Action>(w);
}

Wires::Wires(World& w, net::Links& links) : w_(w), links_(links) {
    links_.handle(net::TrafficKind::Event, [](net::Arrival&&) {});
    library_system(w_, "dv.receive_events", [this](World&) { receive(); });
    library_system(w_, "dv.send_events", [this](World&) { send(); });
}

Wires::~Wires() {
    for (const char* name : {"dv.receive_events", "dv.send_events"}) w_.remove_system(name);
    links_.handle(net::TrafficKind::Event, {});
}

void Wires::receive() {}

void Wires::send() {}

} // namespace dv::wires
