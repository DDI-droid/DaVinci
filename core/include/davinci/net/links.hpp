#pragma once
#include <cstddef>
#include <functional>
#include <vector>

#include "davinci/base.hpp"
#include "davinci/net/stack.hpp"

// What a machine's network gives the code above it: its links to other machines and every record that arrives on them.
namespace dv::net {

// One whole record as it arrived on a link.
struct Arrival {
    LinkId link = 0;
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    std::vector<std::byte> bytes;
};

class Links {
public:
    using Handler = std::function<void(Arrival&&)>;

    virtual ~Links() = default;
    virtual Stack& stack() = 0;
    virtual const QueueLimits& limits() const = 0;
    // This machine's element; null until its tree holds it.
    virtual Id machine() const = 0;
    // The link reaching an end's peer; zero if the end is not this machine's, and it can be zero while that link is down.
    virtual LinkId link_of(Id end) const = 0;
    // A machine's link to the main node; zero on the main node.
    virtual LinkId main_link() const = 0;
    // The peer's epoch while the link is up, else zero; a new one means the peer started again.
    virtual LinkEpoch epoch(LinkId link) const = 0;
    // Names the connection the link is on, zero while it is down; another one means it went down since, even between two steps.
    virtual std::uint64_t connection(LinkId link) const = 0;
    // Records of one traffic kind go to the handler in arrival order; those that came before it was set go first.
    virtual void handle(TrafficKind traffic, Handler handler) = 0;
};

} // namespace dv::net
