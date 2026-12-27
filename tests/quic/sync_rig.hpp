#pragma once
// What the sync tests on real stacks share: their components, a main node that defines them, and the main node with one iPad joined.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "davinci/net/sources.hpp"
#include "davinci/render/description.hpp"
#include "davinci/save.hpp"
#include "davinci/sync.hpp"
#include "forest.hpp"

namespace synctest {
struct Note {
    int32_t value = 0;
};
// An outline the main node pushes with the step that names it.
struct Shape {
    dv::Hash128 outline;
};
// Code a component names, as systems-as-entities will carry it.
struct Script {
    dv::Hash128 code;
};
// A component only a machine's code has.
struct Gadget {
    int32_t size = 0;
};
} // namespace synctest

DV_FIELDS(synctest::Note, value)
DV_FIELDS(synctest::Shape, outline)
DV_DELIVERY(synctest::Shape, ::dv::Delivery::Pushed, outline)
DV_FIELDS(synctest::Script, code)
DV_FIELDS(synctest::Gadget, size)
DV_DELIVERY(synctest::Script, ::dv::Delivery::Pushed, code)

namespace quic_test {

using dv::Id;
using dv::kMainMachine;
using dv::World;
using synctest::Gadget;
using synctest::Note;
using synctest::Script;
using synctest::Shape;
namespace machines = dv::machines;

constexpr int32_t kNone = -1;

// The main node defines every synced type; machines bind them by name when they join.
inline void register_types(World& w) {
    w.type<Note>();
    w.type<Shape>();
    w.type<Script>();
    w.type<dv::RenderDescription>();
}

inline int32_t note_of(World& w, Id id) {
    const Note* n = w.alive(id) ? w.get<Note>(id) : nullptr;
    return n ? n->value : kNone;
}

inline Id make(World& w, Id parent, int32_t value) {
    const Id id = w.create(parent);
    REQUIRE(id);
    w.set(id, Note{value});
    return id;
}

inline std::vector<std::byte> bytes(size_t n, uint8_t seed) {
    std::vector<std::byte> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = std::byte(uint8_t(i * 31 + seed));
    return out;
}

// Elements of the world outside the machine's tree.
inline size_t outside(World& w, Id machine) {
    size_t n = 0;
    dv::sync::each_element(w.store(), [&](Id id) { n += machines::machine_of(w, id) != machine; });
    return n;
}

// A write the world does not send, made as its sync's author, as if it had arrived.
inline void write_unsent(World& w, dv::Author as, Id id, int32_t value) {
    const dv::Author was = w.author();
    w.set_author(as);
    w.set(id, Note{value});
    w.collect(as);
    w.set_author(was);
}

// Sends bytes from a machine's stack on the link as one sync record on the channel, past that machine's own sync.
inline void send_raw(Forest& forest, Machine& from, LinkId link, ChannelId channel, std::vector<std::byte> bytes) {
    auto shared = std::make_shared<const std::vector<std::byte>>(std::move(bytes));
    const std::span<const std::byte> view(shared->data(), shared->size());
    Record record;
    record.traffic = TrafficKind::State;
    record.delivery = DeliveryRule::Ordered;
    record.channel = channel;
    record.weight = 4;
    record.source = std::make_shared<ResidentSource>(std::make_shared<const Buffer>(shared, view));
    REQUIRE(wait_until(
        [&] {
            forest.step();
            return from.stack->send(link, std::span<const Record>(&record, 1)).code == SendCode::Accepted;
        },
        kJoinMs));
}

inline void send_raw(Forest& forest, Machine& from, ChannelId channel, std::vector<std::byte> bytes) {
    send_raw(forest, from, from.network->main_link(), channel, std::move(bytes));
}

inline Machine main_with_types(Start start = {}) {
    Machine m = main_node("n4-main", std::move(start));
    register_types(*m.world);
    return m;
}

// A machine as its app runs it: its world saved in its folder beside its session file, and read again from both each time it opens.
struct App {
    std::string name, folder, endpoint;
    // Reads its payload files; none is the world's own reader.
    std::function<bool(dv::Hash128, std::vector<std::byte>&)> files;
    Machine m;
    std::unique_ptr<dv::save::Saver> saver;

    App() = default;
    App(std::string app_name, std::string app_folder) : name(std::move(app_name)), folder(std::move(app_folder)) {}
    ~App() { close(); }
    std::string world_dir() const { return folder + "/world"; }
    void open(Start options = {}) {
        std::filesystem::create_directories(folder);
        dv::save::Loaded loaded = dv::save::load(world_dir(), [] { return test_world(900); });
        REQUIRE_MESSAGE(loaded.error.empty(), loaded.error);
        REQUIRE_MESSAGE(loaded.warning.empty(), loaded.warning);
        options.world = loaded.world ? std::move(loaded.world) : test_world(900);
        options.world->payloads().backing = files ? files : dv::save::payload_reader(world_dir());
        options.sync.session_file = folder + "/session";
        m = joining(name, dv::MachineKind::IPad, endpoint, std::move(options));
        saver = std::make_unique<dv::save::Saver>(*m.world, world_dir(), 5);
    }
    // The link closes before the saver, as in the iPad's app.
    void close() {
        const std::unique_ptr<World> world = m.leave();
        saver.reset();
    }
};

// The main node and one iPad, joined.
struct Two {
    Machine main;
    Machine x;
    Forest forest;
    Id xe;
    explicit Two(Start main_start = {}, Start x_start = {})
        : main(main_with_types(std::move(main_start))), x(joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start))), forest{main, {&x}} {
        xe = join(forest, x);
    }
    World& w() { return *main.world; }
    World& xw() { return *x.world; }
};

} // namespace quic_test
