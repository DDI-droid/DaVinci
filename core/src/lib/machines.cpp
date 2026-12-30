#include "davinci/lib/machines.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cstring>

#include "davinci/lib/interact.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/sync.hpp"

namespace dv::machines {

namespace {

bool same(const NetAddress& a, const NetAddress& b) { return std::memcmp(a.ip, b.ip, sizeof(a.ip)) == 0 && a.port == b.port; }

void add_address(std::vector<NetAddress>& list, const NetAddress& address) {
    if (address.port == 0 || list.size() >= kMaxAddresses) return;
    if (std::none_of(list.begin(), list.end(), [&](const NetAddress& known) { return same(known, address); })) list.push_back(address);
}

bool same_key(const uint8_t* a, const uint8_t* b) { return std::memcmp(a, b, 32) == 0; }

// Where a machine can be reached, for an end that leads to it: where the main node sees it from, then the addresses it writes itself.
std::vector<NetAddress> reachable_at(World& w, Id peer) {
    std::vector<NetAddress> list;
    if (peer != kMainMachine)
        if (Id seen = end_to(w, kMainMachine, peer))
            if (const ConnectionState* state = w.get<ConnectionState>(seen)) add_address(list, state->peer);
    if (const Addresses* own = w.get<Addresses>(peer))
        for (uint8_t i = 0; i < std::min<uint8_t>(own->count, kMaxAddresses); ++i) add_address(list, own->list[i]);
    return list;
}

// The end this machine needs to reach the peer, from what the main node knows of the peer now.
Connection end_value(World& w, Id peer, bool dials) {
    Connection end;
    end.peer = peer;
    if (const MachineKey* key = w.get<MachineKey>(peer)) std::memcpy(end.key, key->sha256, sizeof(end.key));
    const std::vector<NetAddress> list = reachable_at(w, peer);
    std::copy(list.begin(), list.end(), end.addresses);
    end.address_count = uint8_t(list.size());
    end.dials = dials;
    return end;
}

bool same_end(const Connection& a, const Connection& b) {
    if (a.peer != b.peer || a.dials != b.dials || a.address_count != b.address_count || !same_key(a.key, b.key)) return false;
    for (uint8_t i = 0; i < a.address_count; ++i)
        if (!same(a.addresses[i], b.addresses[i])) return false;
    return true;
}

Id make_end(World& w, Id machine, Id peer, bool dials) { return w.create(machine, end_value(w, peer, dials)); }

void set_kind(World& w, Id machine, MachineKind kind) {
    if (kind == MachineKind::IPad) {
        w.remove<Node>(machine);
        if (!w.has<IPad>(machine)) w.set(machine, IPad{});
    } else {
        w.remove<IPad>(machine);
        if (!w.has<Node>(machine)) w.add<Node>(machine);
    }
}

// An iPad's board says how often the main node steps it, as the root does here.
void say_rate(World& w, Id board) {
    const float hz = steps_per_second(w);
    const StepRate* said = w.get<StepRate>(board);
    if (!said || said->hz != hz) w.set(board, StepRate{hz});
}

void say_new_rate(World& w, Id id, const StepRate&) {
    if (!w.has<Root>(id)) return;
    std::vector<Id> boards;
    w.query<const Board>().each([&](Id board, const Board&) { boards.push_back(board); });
    for (Id board : boards) say_rate(w, board);
}

// An iPad draws on its board element, which is found again by its tag whatever code does to its other components.
void keep_board(World& w, Id machine) {
    if (const Id board = board_of(w, machine)) say_rate(w, board);
    else w.create(machine, Board{}, input::Inkable{}, Placement{}, StepRate{steps_per_second(w)});
}

// Every end keeps its partner and what the main node knows of its peer; an end whose partner or machine is gone goes too.
void keep_ends(World& w) {
    std::vector<std::pair<Id, Connection>> ends;
    w.query<const Connection>().each([&](Id id, const Connection& c) { ends.emplace_back(id, c); });
    for (const auto& [end, value] : ends) {
        if (!w.alive(end)) continue;
        if (!partner(w, end)) {
            w.destroy(end);
            continue;
        }
        const Connection now = end_value(w, value.peer, value.dials);
        if (!same_end(now, value)) w.set(end, now);
    }
}

// A machine that has lost its connection to the main node holds nothing, and where its Pencil is isn't known.
void let_go(World& w, Id machine) {
    w.query<const input::Held>().each([&](Id entity, const input::Held& held) {
        if (machine_of(w, held.viewer) == machine) w.remove<input::Held>(entity);
    });
    w.query<const PencilPosition>().each([&](Id pencil, const PencilPosition&) {
        if (machine_of(w, pencil) == machine) w.remove<PencilPosition>(pencil);
    });
}

void link_changed(World& w, Id end, const ConnectionState& link) {
    const Connection* c = w.get<Connection>(end);
    if (c && link.status != ConnectionStatus::Up && w.parent(end) == kMainMachine) let_go(w, c->peer);
}

// Its last connection may have ended since the step before, which its link's state then never showed.
void machine_arrived(World& w, Id, const MachineArrived& arrival) {
    if (const Id machine = pair(w, arrival)) let_go(w, machine);
}

// The main node's copy of a Pencil's position goes once nothing asks its iPad for it.
void unask(World& w, Id pencil, const LiveSync&) {
    if (!in_own_tree(w, pencil)) w.remove<PencilPosition>(pencil);
}

// LiveSync whose list doesn't name the position asks for something else.
void ask_anew(World& w, Id pencil, const LiveSync& live) {
    if (!w.has<PencilPosition>(pencil) || in_own_tree(w, pencil)) return;
    sync::ListCache lists;
    if (!sync::live_type(w.store(), lists.get(w, live.types), w.type<PencilPosition>())) w.remove<PencilPosition>(pencil);
}

} // namespace

void install(World& w) {
    // As the library registers it: a machine may arrive before a board is open.
    w.component<input::Held>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    if (!w.has_observer("dv.pairing")) w.on<MachineArrived>("dv.pairing", machine_arrived);
    if (!w.in_library("dv.connection_ends")) w.system("dv.connection_ends", keep_ends);
    if (!w.has_observer("dv.step_rate")) w.on_set<StepRate>("dv.step_rate", say_new_rate);
    if (!w.has_observer("dv.let_go")) w.on_set<ConnectionState>("dv.let_go", link_changed);
    if (!w.has_observer("dv.ask_anew")) w.on_set<LiveSync>("dv.ask_anew", ask_anew);
    if (!w.has_observer("dv.unask")) w.on_remove<LiveSync>("dv.unask", unask);
    tree_systems::install(w);
}

Id pair(World& w, const MachineArrived& arrival) {
    if (arrival.kind != MachineKind::IPad && arrival.kind != MachineKind::Node) {
        w.report("pairing: a machine that says it is neither an iPad nor a node is not paired");
        return {};
    }
    if (!w.alive(kMainMachine)) {
        w.report("pairing: the main node's machine element is missing");
        return {};
    }
    Id machine = find(w, std::span<const uint8_t, 32>(arrival.key, 32));
    Version version;
    std::memcpy(version.commit, arrival.commit, sizeof(version.commit));
    if (!machine) {
        Store& s = w.store();
        uint32_t number = std::max<uint32_t>(s.next_device, 1);
        while (number < kLocalDevice && w.alive(Id(uint16_t(number), 1))) ++number;
        MachineKey key;
        std::memcpy(key.sha256, arrival.key, sizeof(key.sha256));
        const TypeId kind = arrival.kind == MachineKind::IPad ? w.type<IPad>() : w.type<Node>();
        const ComponentValue values[] = {{w.type<MachineKey>(), &key}, {kind, nullptr}, {w.type<Version>(), &version}, {w.type<TreeSystems>(), nullptr}};
        if (number >= kLocalDevice || !w.create_with_id(Id(uint16_t(number), 1), {}, values)) {
            w.report("pairing: no device number is free");
            return {};
        }
        s.next_device = number + 1;
        machine = Id(uint16_t(number), 1);
    }
    set_kind(w, machine, arrival.kind);
    const Version* had = w.get<Version>(machine);
    if (!had || std::memcmp(had->commit, version.commit, sizeof(version.commit)) != 0) w.set(machine, version);
    if (!end_to(w, kMainMachine, machine)) make_end(w, kMainMachine, machine, false);
    if (!end_to(w, machine, kMainMachine)) make_end(w, machine, kMainMachine, true);
    if (arrival.kind == MachineKind::IPad) keep_board(w, machine);
    return machine;
}

Id connect(World& w, Id x, Id y) {
    if (x == y || x == kMainMachine || y == kMainMachine || !w.has<MachineKey>(x) || !w.has<MachineKey>(y)) {
        w.report("connect: a direct connection is between two machines other than the main node");
        return {};
    }
    if (Id end = end_to(w, x, y)) {
        if (!end_to(w, y, x)) make_end(w, y, x, false);
        return end;
    }
    const Id end = make_end(w, x, y, true);
    if (end && !end_to(w, y, x)) make_end(w, y, x, false);
    return end;
}

void disconnect(World& w, Id x, Id y) {
    if (Id end = end_to(w, x, y)) w.destroy(end);
    if (Id end = end_to(w, y, x)) w.destroy(end);
}

void disconnect(World& w, Id x) {
    std::vector<Id> peers;
    for (Handle kid : w.kids(x))
        if (const Connection* c = w.get<Connection>(kid); c && c->peer != kMainMachine) peers.push_back(c->peer);
    for (const Id y : peers) disconnect(w, x, y);
}

Id end_to(World& w, Id machine, Id peer) {
    if (!w.alive(machine)) return {};
    for (Handle kid : w.kids(machine)) {
        const Connection* c = w.get<Connection>(kid);
        if (c && c->peer == peer) return kid.id;
    }
    return {};
}

Id partner(World& w, Id end) {
    const Connection* c = w.get<Connection>(end);
    const Id machine = w.parent(end);
    if (!c || !machine) return {};
    return end_to(w, c->peer, machine);
}

Id route(World& w, Id machine, Id to) {
    if (machine == kMainMachine || to == kMainMachine) return end_to(w, machine, to);
    if (Id direct = end_to(w, machine, to)) {
        const ConnectionState* state = w.get<ConnectionState>(direct);
        if (state && state->status == ConnectionStatus::Up) return direct;
    }
    return end_to(w, machine, kMainMachine);
}

Id find(World& w, std::span<const uint8_t, 32> key) {
    Id found;
    w.query<const MachineKey>().each([&](Id id, const MachineKey& k) {
        if (!found && same_key(k.sha256, key.data())) found = id;
    });
    return found;
}

Id board_of(World& w, Id machine) {
    if (!w.alive(machine)) return {};
    for (Handle kid : w.kids(machine))
        if (w.has<Board>(kid)) return kid.id;
    return {};
}

Id own_board(World& w) { return w.follows_registry() ? board_of(w, Id(w.device(), 1)) : root(w); }

TypeId own_board_type(World& w) { return w.follows_registry() ? w.type<Board>() : w.type<Root>(); }

bool in_own_tree(World& w, Id element) {
    const Id root = machine_of(w, element);
    return root == Id(w.device(), 1) || !w.has<MachineKey>(root);
}

Id machine_of(const World& w, Id element) {
    Id at = element;
    for (Id up = w.parent(at); up; up = w.parent(at)) at = up;
    return at;
}

std::string format(const NetAddress& address) {
    if (address.port == 0) return {};
    static constexpr uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    char text[INET6_ADDRSTRLEN] = {};
    if (std::memcmp(address.ip, kMapped, sizeof(kMapped)) == 0) {
        inet_ntop(AF_INET, address.ip + 12, text, sizeof(text));
        return std::string(text) + ":" + std::to_string(address.port);
    }
    inet_ntop(AF_INET6, address.ip, text, sizeof(text));
    return "[" + std::string(text) + "]:" + std::to_string(address.port);
}

std::optional<NetAddress> parse(const std::string& text) {
    NetAddress address;
    std::string host;
    std::string port;
    if (!text.empty() && text.front() == '[') {
        const size_t close = text.find("]:");
        if (close == std::string::npos) return std::nullopt;
        host = text.substr(1, close - 1);
        port = text.substr(close + 2);
        if (inet_pton(AF_INET6, host.c_str(), address.ip) != 1) return std::nullopt;
    } else {
        const size_t colon = text.rfind(':');
        if (colon == std::string::npos) return std::nullopt;
        host = text.substr(0, colon);
        port = text.substr(colon + 1);
        address.ip[10] = 0xff;
        address.ip[11] = 0xff;
        if (inet_pton(AF_INET, host.c_str(), address.ip + 12) != 1) return std::nullopt;
    }
    if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
    const unsigned long value = std::stoul(port);
    if (value == 0 || value > 65535) return std::nullopt;
    address.port = uint16_t(value);
    return address;
}

std::vector<std::string> endpoints(const Connection& end) {
    std::vector<std::string> list;
    for (uint8_t i = 0; i < std::min<uint8_t>(end.address_count, kMaxAddresses); ++i) {
        std::string text = format(end.addresses[i]);
        if (!text.empty()) list.push_back(std::move(text));
    }
    return list;
}

} // namespace dv::machines
