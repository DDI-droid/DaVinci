#include "davinci/net/streams.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/surface_stream.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "stream_flows.hpp"

namespace dv::streams {

namespace {

constexpr auto kStatesEvery = std::chrono::milliseconds(500);

// The machine whose tree the entity is in.
Id home(World& w, Id id) {
    const Id root = machines::machine_of(w, id);
    return w.has<MachineKey>(root) ? root : kMainMachine;
}

// Whether the step changed who makes a stream, who shows one, or whose tree they are in: an entity that moves changes no component.
bool wiring_changed(World& w) {
    const auto wires = [types = std::array{w.type<StreamSource>(), w.type<StreamSink>(), w.type<StreamEnd>()}](TypeId t) { return std::ranges::find(types, t) != types.end(); };
    const auto structure = [&](const LoggedOp& done) { return done.op.op == Op::Parent || ((done.op.op == Op::Add || done.op.op == Op::Remove) && wires(done.op.type)); };
    return std::ranges::any_of(w.step_ops(), structure) || std::ranges::any_of(w.step_changes(), wires, &Change::type);
}

} // namespace

bool Producer::put(Record record) { return !flows_ || flows_->put(stream_, std::move(record)); }
bool Producer::ready() const { return flows_ && flows_->ready(stream_); }
bool Producer::beginning_wanted() const { return flows_ && flows_->beginning_wanted(stream_); }

std::optional<Record> Consumer::next(std::chrono::microseconds wait) { return inbox_ ? flows_->take(*inbox_, wait, false) : std::nullopt; }
std::optional<Record> Consumer::newest(std::chrono::microseconds wait) { return inbox_ ? flows_->take(*inbox_, wait, true) : std::nullopt; }
void Consumer::begin_again() {
    if (inbox_) flows_->begin_again(*inbox_);
}

void register_types(World& w) {
    w.type<StreamSource>();
    w.type<StreamSink>();
    w.type<StreamEnd>();
    w.type<StreamState>();
    w.type<PictureState>();
}

Streams::Streams(World& w, net::Links& links)
    : w_(w), links_(links), flows_(std::make_shared<Flows>(links)), states_at_(std::chrono::steady_clock::now()) {
    register_types(w_);
    links_.carry_streams(flows_.get());
    w_.system_after("dv.connection_ends", "dv.streams", [this](World&) { step(); });
    w_.system(World::Phase::Publish, "dv.streams.changed", [this, missed = MissedSteps(w_)](World& w) mutable {
        if (missed(w) || wiring_changed(w)) changed_ = true;
    });
}

Streams::~Streams() {
    for (const char* name : {"dv.streams", "dv.streams.changed"}) w_.remove_system(name);
    links_.carry_streams(nullptr);
    flows_->close();
}

Producer Streams::producer(Id stream) { return {flows_, stream}; }
Consumer Streams::consumer(Id sink) { return {flows_, flows_->open(sink)}; }
uint64_t Streams::copied_bytes() const { return flows_->copied_bytes(); }

// The wiring is looked at only after it changed, or a link of this machine came or went; no record passes here.
void Streams::step() {
    if (const Id here = links_.machine()) {
        std::vector<net::LinkId> open;
        for (Handle kid : w_.kids(here))
            if (const net::LinkId link = w_.has<Connection>(kid) ? links_.link_of(kid.id) : 0) open.push_back(link);
        if (std::exchange(changed_, false) || open != open_) {
            open_ = std::move(open);
            if (here == kMainMachine) match();
            wire(here);
        }
    }
    write_states();
}

// Every sink whose stream is in another machine's tree says which, and the stream has a child for each machine that shows it; what no sink needs any more goes.
void Streams::match() {
    std::vector<std::pair<Id, Id>> sinks;
    w_.query<const StreamSink>().each([&](Id id, const StreamSink& sink) { sinks.emplace_back(id, sink.stream); });
    std::map<Id, Id> receiving;
    std::set<std::pair<Id, Id>> sending;
    for (const auto& [sink, stream] : sinks) {
        if (!w_.alive(stream) || !w_.has<StreamSource>(stream)) continue;
        const Id from = home(w_, stream), to = home(w_, sink);
        if (from == to) continue;
        receiving[sink] = from;
        sending.insert({stream, to});
    }
    std::vector<std::pair<Id, StreamEnd>> ends;
    w_.query<const StreamEnd>().each([&](Id id, const StreamEnd& end) { ends.emplace_back(id, end); });
    for (const auto& [id, end] : ends) {
        if (!end.receives) {
            if (!sending.erase({w_.parent(id), end.machine})) w_.destroy(id);
        } else if (const auto wanted = receiving.find(id); wanted == receiving.end()) {
            w_.remove<StreamEnd>(id);
        } else if (wanted->second == end.machine) {
            receiving.erase(wanted);
        }
    }
    for (const auto& [sink, from] : receiving) w_.set(sink, StreamEnd{from, 1});
    for (const auto& [stream, to] : sending) {
        const Id end = w_.create(stream);
        w_.set(end, StreamEnd{to});
        share::keep_own(w_, end);
    }
}

// Tells the network thread what this machine's own tree says of its streams.
void Streams::wire(Id here) {
    const auto link_to = [&](Id machine) { return machine == kMainMachine ? links_.main_link() : links_.link_of(machines::end_to(w_, here, machine)); };
    Wiring wiring;
    wiring.links = open_;
    w_.query<const StreamSource>().each([&](Id id, const StreamSource& stream) {
        if (!machines::in_own_tree(w_, id)) return;
        Wiring::Source source{id, stream.delivery == net::DeliveryRule::LatestOnly, {}, {}};
        for (Handle kid : w_.kids(id))
            if (const StreamEnd* end = w_.get<StreamEnd>(kid); end && !end->receives) source.ends.push_back({kid.id, link_to(end->machine)});
        if (const StreamSink* sink = stream.passes_on ? w_.get<StreamSink>(id) : nullptr) {
            const StreamSource* far = w_.get<StreamSource>(sink->stream);
            if (far && far->passes_on && machines::in_own_tree(w_, sink->stream)) w_.report("streams: %llx passes on nothing, because it names a relay of this machine instead of the stream that one names", (unsigned long long)id.v);
            else source.passes_on = sink->stream;
        }
        wiring.sources.push_back(std::move(source));
    });
    w_.query<const StreamSink>().each([&](Id id, const StreamSink& shows) {
        if (!shows.stream || !machines::in_own_tree(w_, id)) return;
        const StreamEnd* end = w_.get<StreamEnd>(id);
        wiring.sinks.push_back({id, shows.stream, end ? link_to(end->machine) : 0});
    });
    flows_->wire(wiring);

    std::vector<Id> stale;
    w_.query<const StreamState>().each([&](Id id, const StreamState&) {
        if (machines::in_own_tree(w_, id) && !w_.has<StreamSink>(id) && !w_.has<StreamEnd>(id)) stale.push_back(id);
    });
    for (Id id : stale) w_.remove<StreamState>(id);
}

void Streams::write_states() {
    const auto now = std::chrono::steady_clock::now();
    if (now - states_at_ < kStatesEvery) return;
    const double seconds = std::chrono::duration<double>(now - states_at_).count();
    states_at_ = now;
    for (const auto& [id, state] : flows_->states(seconds)) {
        const StreamState* had = w_.get<StreamState>(id);
        if (w_.alive(id) && (!had || std::memcmp(had, &state, sizeof(state)) != 0)) w_.set(id, state);
    }
}

} // namespace dv::streams
