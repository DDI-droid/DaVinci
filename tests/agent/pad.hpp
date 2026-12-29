#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/ipad_code/ipad_code.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/net/limits.hpp"
#include "node_support.hpp"
#include "quic/forest.hpp"

// An iPad of the tests, which joins the davinci-node they start.
namespace node_run {

inline const std::vector<std::string> kForIPads = {"--all-interfaces"};

// What an iPad reads from the pairing link.
struct Pairing {
    std::string address, key, code;
};

inline Pairing read_link(const std::string& link) { return {part_of(link, "address"), part_of(link, "key"), part_of(link, "code")}; }

// Where a paired iPad finds the node, as its log says.
inline Pairing found_in(const std::string& log) { return read_link(said(log, "find it at ")); }

// The same with a new code, for an iPad that may not be paired yet.
inline Pairing pairing_in(const std::string& log) {
    found_in(log);
    return read_link(new_link());
}

// The iPad: its own world and library, or a world kept from before and its board, joined to the node the link names, with the same key each time.
struct Pad {
    quic_test::Machine machine;
    std::unique_ptr<dv::board::Library> library;

    explicit Pad(const Pairing& pairing, std::unique_ptr<dv::World> world = {}, uint64_t board = 0, const std::string& name = "n7-app-pad",
                 decltype(&dv::ipad_code::add) run_code = nullptr) {
        dv::net::NetworkConfig network;
        network.kind = dv::MachineKind::IPad;
        network.commit = "n7-pad";
        network.main_endpoint = pairing.address + "#" + pairing.key;
        network.code = pairing.code;
        quic_test::Start options;
        options.listen = "0.0.0.0:0";
        options.tune = [](dv::net::QuicConfig& config) { config.limits = dv::net::default_limits(); };
        options.world = std::move(world);
        options.sync.board = board;
        options.sync.run_code = run_code;
        machine = quic_test::start(name, network, std::move(options));
        library = std::make_unique<dv::board::Library>(w());
        library->open();
    }
    dv::World& w() { return *machine.world; }
    dv::Id board() { return dv::machines::own_board(w()); }
    template <class Predicate> bool until(Predicate&& done) {
        const int patience = int(std::chrono::duration_cast<std::chrono::milliseconds>(kPatience).count());
        return quic_test::wait_until(
            [&] {
                w().step();
                return done();
            },
            patience);
    }
    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            w().step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    // Draws a line with the Pencil, a sample a step.
    dv::Id draw() {
        const dv::Id stroke = dv::ink::begin(w(), dv::ink::Brush{}, dv::ink::Pen{}, dv::Placement{}, board());
        for (int i = 0; i < 60; ++i) {
            const dv::ink::Sample s{float(i) * 4, float(i % 20), 0.5f, float(i) * 4};
            dv::ink::add(w(), stroke, std::span<const dv::ink::Sample>(&s, 1));
            run(1);
        }
        dv::ink::end(w(), stroke);
        return stroke;
    }
    // The entities under the board with the component.
    template <class T> std::vector<dv::Id> on_board() {
        std::vector<dv::Id> out;
        const dv::Id under = board();
        w().query<const T>().each([&](dv::Id id, const T&) {
            if (w().parent(id) == under) out.push_back(id);
        });
        return out;
    }
};

} // namespace node_run
