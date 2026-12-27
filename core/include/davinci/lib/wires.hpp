#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/net/links.hpp"
#include "davinci/payloads.hpp"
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

// An event on its way to the machine its wire names.
struct Event {
    Id to;
    TypeId type = kNoType;
    Id id;
    uint64_t step = 0;
    std::vector<std::byte> bytes;
    // The machine its link goes to has the entity too, or will once the state it was made in is there.
    bool shared = false;
};

// Takes wired events across, after the bytes they name: dv.send_events sends this step's, dv.receive_events raises those that arrived, right after dv.sync.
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
    using Sent = std::variant<Event, Hash128, net::Record>;
    // What goes over one link while its connection lasts.
    struct Link {
        std::uint64_t connection = 0;
        // Set once the connection is gone, and then the network can read none of its records any more.
        std::shared_ptr<std::atomic<bool>> lost = std::make_shared<std::atomic<bool>>(false);
        // What its send queue has not taken yet: events, and between them bytes, those still being read from this machine's files, or a request for some.
        std::deque<Sent> waiting;
        // The bytes that crossed it, whichever way, so the other machine has had them.
        std::unordered_set<Hash128, Hash128Hash> crossed;
        // Events that arrived and wait, the first of them for the state it was raised in or the bytes asked for.
        std::deque<net::Arrival> behind;
        Hash128 asked;
    };

    void drop_lost();
    Link& on(net::LinkId id);
    net::LinkId link_to(Id machine);
    void arrived(net::Arrival&& a);
    void store(Link& link, Reader& in);
    Sent bytes_of(Hash128 named, const Link& link);
    bool raise(Link& link, const net::Arrival& a);
    bool ahead_of_state(const RaisedEvent& e, bool shared) const;
    void queue(Event e);
    bool merged(Link& link, const Event& next);
    void flush(net::LinkId id, Link& link);

    World& w_;
    net::Links& links_;
    // The events that arrived in one step; if dv.receive_events did not run in it, they are lost.
    std::vector<net::Arrival> arrived_;
    uint64_t arrived_in_ = 0;
    // On the main node: what this step's arrivals hold for other machines.
    std::vector<Event> passing_;
    std::unordered_map<net::LinkId, Link> links_in_use_;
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
