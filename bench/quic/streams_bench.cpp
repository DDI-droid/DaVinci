// Streams from the main node's world to an iPad's over loopback: how long a record takes from put to take while no world steps, and what taps and steps pay beside pictures.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/input.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/streams.hpp"

namespace {

using dv::Id;
using dv::World;
using dv::input::Tap;
using dv::streams::Consumer;
using dv::streams::Producer;
using dv::streams::Record;
using Clock = std::chrono::steady_clock;

constexpr int kRecords = 300;
constexpr int kTaps = 300;
constexpr size_t kFrameBytes = 1000000;
constexpr std::chrono::microseconds kFrameEvery{16667};
constexpr uint16_t kPadDevice = 900;
constexpr std::chrono::seconds kPatience{20};

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()); }

std::unique_ptr<World> new_world(uint16_t device) {
    std::unique_ptr<World> w = World::create(device);
    dv::register_framework(*w);
    return w;
}

dv::net::QuicConfig stack_config(bool main, const std::string& certificate, const std::string& key) {
    dv::net::QuicConfig c;
    c.limits = dv::net::default_limits();
    c.identity.certificate_file = certificate;
    c.identity.key_file = key;
    c.accept_peer = dv::net::Network::peer_hook(main);
    c.listen = {"127.0.0.1:0"};
    return c;
}

dv::net::NetworkConfig network_config(const std::string& main_endpoint) {
    dv::net::NetworkConfig c;
    c.main = main_endpoint.empty();
    c.kind = dv::MachineKind::IPad;
    c.main_endpoint = main_endpoint;
    return c;
}

dv::sync::SyncConfig sync_config(bool main) {
    dv::sync::SyncConfig c;
    c.main = main;
    return c;
}

// The main node, or an iPad that dials it.
struct Machine {
    Machine(const std::string& certificate, const std::string& key, const std::string& main_endpoint)
        : world(new_world(main_endpoint.empty() ? dv::kNodeDevice : kPadDevice)), stack(stack_config(main_endpoint.empty(), certificate, key)),
          network(*world, stack, network_config(main_endpoint)), tree_sync(*world, network, sync_config(main_endpoint.empty())), library(*world), event_wires(*world, network),
          streams(*world, network) {
        library.open();
    }
    std::unique_ptr<World> world;
    dv::net::QuicStack stack;
    dv::net::Network network;
    dv::sync::TreeSync tree_sync;
    dv::board::Library library;
    dv::wires::Wires event_wires;
    dv::streams::Streams streams;
};

bool step_until(World& a, World& b, const std::function<bool()>& done) {
    const auto end = Clock::now() + kPatience;
    while (Clock::now() < end) {
        a.step();
        b.step();
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return false;
}

dv::net::BufferHandle bytes_of(size_t size) {
    auto bytes = std::make_shared<std::vector<std::byte>>(size, std::byte{7});
    const std::span<const std::byte> view(*bytes);
    return std::make_shared<const dv::net::Buffer>(std::move(bytes), view);
}

double at(std::vector<double> values, double q) {
    if (values.empty()) return -1;
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, size_t(q * double(values.size())))];
}

void print(const std::string& name, const std::vector<double>& took) {
    std::printf("\"%s\":{\"count\":%zu,\"p50\":%.4f,\"p99\":%.4f},", name.c_str(), took.size(), at(took, 0.5), at(took, 0.99));
}

// One record at a time, so nothing queues.
std::vector<double> records_ms(Producer& producer, Consumer& consumer, size_t size) {
    const dv::net::BufferHandle bytes = bytes_of(size);
    std::vector<double> ms;
    for (int i = 0; i < kRecords; ++i) {
        if (!producer.put({bytes, now_ns()})) break;
        const std::optional<Record> got = consumer.next(kPatience);
        if (!got || got->bytes->size() != size) break;
        ms.push_back(double(now_ns() - got->time) / 1e6);
    }
    return ms;
}

struct Beside {
    std::vector<double> tap_ms, step_us;
};

// Taps that go the way the pictures go, one at a time, and the main node's step that sends each.
Beside taps(World& w, World& pw, Id button) {
    Beside took;
    int heard = 0;
    pw.on<Tap>("bench", [&](World&, Id, const Tap& tap) {
        took.tap_ms.push_back(double(now_ns() - tap.step) / 1e6);
        ++heard;
    });
    const auto end = Clock::now() + kPatience;
    for (int i = 1; i <= kTaps && Clock::now() < end; ++i) {
        const uint64_t began = now_ns();
        w.emit(button, Tap{began, {}, {}});
        w.step();
        took.step_us.push_back(double(now_ns() - began) / 1e3);
        while (heard < i && Clock::now() < end) {
            pw.step();
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    pw.remove_observer("bench");
    return took;
}

int failed(const char* why) {
    std::printf("{\"role\":\"streams\",\"failed\":\"%s\"}\n", why);
    return 1;
}

int run(const std::string& main_certificate, const std::string& main_key, const std::string& pad_certificate, const std::string& pad_key) {
    Machine main(main_certificate, main_key, "");
    Machine pad(pad_certificate, pad_key, main.stack.local_addresses().front() + "#" + main.stack.key());
    World& w = *main.world;
    World& pw = *pad.world;
    if (!step_until(w, pw, [&] { return pad.tree_sync.joined() && dv::machines::own_board(pw); })) return failed("the iPad did not join");
    const Id board = dv::machines::own_board(pw), pad_machine = dv::machines::machine_of(pw, board);
    const Id button = w.create(board), records = w.create(main.library.root()), pictures = w.create(main.library.root());
    const Id records_sink = w.create(board), pictures_sink = w.create(board);
    w.set(button, dv::SendTo<Tap>{pad_machine});
    w.set(records, dv::StreamSource{dv::net::DeliveryRule::Ordered});
    w.set(pictures, dv::StreamSource{dv::net::DeliveryRule::LatestOnly});
    w.set(records_sink, dv::StreamSink{records});
    w.set(pictures_sink, dv::StreamSink{pictures});
    const auto wired = [&] { return pw.has<dv::SendTo<Tap>>(button) && pw.has<dv::StreamEnd>(records_sink) && pw.has<dv::StreamEnd>(pictures_sink); };
    if (!step_until(w, pw, wired)) return failed("the wiring did not reach the iPad");
    for (int i = 0; i < 10; ++i) step_until(w, pw, [] { return true; });

    std::printf("{\"role\":\"streams\",");
    Producer producer = main.streams.producer(records);
    Consumer consumer = pad.streams.consumer(records_sink);
    bool all = true;
    uint64_t put_bytes = 0;
    for (size_t size : {size_t(1000), size_t(50000), size_t(1000000)}) {
        const std::vector<double> ms = records_ms(producer, consumer, size);
        all &= ms.size() == size_t(kRecords);
        put_bytes += ms.size() * size;
        print("put_to_take_ms_" + std::to_string(size), ms);
    }
    std::printf("\"copies_of_each_byte\":%.3f,", double(main.streams.copied_bytes() + pad.streams.copied_bytes()) / double(std::max<uint64_t>(put_bytes, 1)));

    const Beside without = taps(w, pw, button);
    Producer camera = main.streams.producer(pictures);
    Consumer screen = pad.streams.consumer(pictures_sink);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> made{0};
    std::thread making([&] {
        const dv::net::BufferHandle frame = bytes_of(kFrameBytes);
        for (auto next = Clock::now(); !stop; next += kFrameEvery) {
            std::this_thread::sleep_until(next);
            camera.put({frame, now_ns()});
            ++made;
        }
    });
    std::vector<double> frames_ms;
    std::thread showing([&] {
        while (!stop)
            if (const std::optional<Record> frame = screen.next(std::chrono::milliseconds(50))) frames_ms.push_back(double(now_ns() - frame->time) / 1e6);
    });
    const Beside beside = taps(w, pw, button);
    stop = true;
    making.join();
    showing.join();
    print("frames_ms", frames_ms);
    print("tap_ms_without", without.tap_ms);
    print("tap_ms_beside", beside.tap_ms);
    print("step_us_without", without.step_us);
    print("step_us_beside", beside.step_us);
    std::printf("\"frames_made\":%llu}\n", static_cast<unsigned long long>(made.load()));
    return all && without.tap_ms.size() == size_t(kTaps) && beside.tap_ms.size() == size_t(kTaps) && !frames_ms.empty() ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "bench_streams: a certificate and a key file for the main node and for the iPad\n");
        return 2;
    }
    return run(argv[1], argv[2], argv[3], argv[4]);
}
