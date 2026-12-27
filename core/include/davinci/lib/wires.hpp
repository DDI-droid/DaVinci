#pragma once
#include <string>
#include <string_view>

#include "davinci/net/links.hpp"
#include "davinci/world.hpp"

// Events between machines: one stays on the machine where it was raised, unless its entity carries the wire for its type.
namespace dv {

// On an entity: an event of type E raised on it also goes to this machine.
template <class E> struct SendTo {
    Id machine;
};

namespace wires {

// The name of the component that wires events of the type with this name.
inline std::string wire_name(std::string_view event) { return "dv::SendTo<" + std::string(event) + ">"; }

// Registers the wires of the library's own events, so every machine can add one.
void register_types(World& w);

// Takes wired events across: dv.send_events sends this step's, dv.receive_events raises those that arrived, right after dv.sync.
class Wires {
public:
    Wires(World& w, net::Links& links);
    ~Wires();
    Wires(const Wires&) = delete;
    Wires& operator=(const Wires&) = delete;

    // What the two systems run, for code that replaces one of them and puts it back.
    void receive();
    void send();

private:
    World& w_;
    net::Links& links_;
};

} // namespace wires

// Named after its event's type, which agent code's types have only once their snippet is loaded.
template <class E> struct Reflect<SendTo<E>> {
    struct Name {
        operator std::string() const { return wires::wire_name(describe<E>().name); }
    };
    static constexpr Name name{};
    static constexpr bool tag = false;
    static void fields(FieldSink& s, const std::string& prefix, uint32_t base) { detail::emit<Id>(s, prefix, "machine", base); }
};

template <class E> struct ComponentTraits<SendTo<E>> {
    static constexpr Storage storage = Storage::Sparse;
    static constexpr uint32_t flags = 0;
};

} // namespace dv
