#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/routing.hpp"

namespace {

using namespace dv;
using namespace dv::input;

constexpr uint16_t kDevice = 1;
constexpr size_t kNestedLevels = 16;
constexpr size_t kSiblingsPerLevel = 6;
constexpr size_t kMovesPerContact = 8;
constexpr size_t kWarmupPointerContacts = 2000;
constexpr size_t kWarmupKeyPairs = 10000;
constexpr size_t kPointerContactsPerSample = 50000;
constexpr size_t kKeyPairsPerSample = 1000000;
constexpr size_t kSamples = 7;

Id source_id(Source source, uint64_t instance = 0) {
    return Id(kDevice, (uint64_t(1) << 40) + instance * 100 + uint8_t(source) + 1);
}

Input pointer(PointerId id, Phase phase, double x, double y) {
    Input in;
    in.kind = Kind::Pointer;
    in.phase = phase;
    in.pointer = id;
    in.source = source_id(Source::Finger);
    in.at = {x, y};
    in.screen = {float(x), float(y)};
    return in;
}

Input key(Id source, Phase phase) {
    Input in;
    in.kind = Kind::Key;
    in.phase = phase;
    in.source = source;
    in.code = 4;
    return in;
}

struct Scene {
    std::unique_ptr<World> world = World::create(kDevice, size_t(1) << 30);
    board::Library library{*world};
    Id root, device, viewer, pointer_target, focus_target, element_target;
    Id finger, focus_keyboard, element_keyboard;
    std::unique_ptr<Router> router;
    uint64_t delivered = 0;
    PointerId next_pointer = 1;

    Scene() {
        root = library.open();
        device = world->create(root);
        if (!device || !world->set(device, IPad{})) throw std::runtime_error("failed to make the benchmark iPad");
        finger = source(Source::Finger);
        focus_keyboard = source(Source::Keyboard);
        element_keyboard = source(Source::Keyboard, 1);
        viewer = world->create(device);
        if (!viewer || !world->set(viewer, ViewState{})) throw std::runtime_error("failed to make the benchmark view");

        pointer_target = box(root);
        Id parent = pointer_target;
        for (size_t level = 0; level < kNestedLevels; ++level) {
            for (size_t sibling = 0; sibling < kSiblingsPerLevel; ++sibling) box(parent);
            parent = box(parent);
        }
        focus_target = box(root, 200);
        element_target = box(root, 400);

#if defined(DV_I4B_BENCH_BASELINE)
        InputRules pointer_rules;
        pointer_rules.raw = bit(Source::Finger);
        if (!world->set(pointer_target, pointer_rules)) throw std::runtime_error("failed to set baseline pointer rules");
        InputRules focus_rules;
        focus_rules.raw = bit(Source::Keyboard);
        if (!world->set(focus_target, focus_rules) || !world->set(element_target, focus_rules))
            throw std::runtime_error("failed to set baseline key rules");
#else
        if (!world->set(pointer_target, HandlesGestures{HandlesGestures::All}) ||
            !world->set(finger, InputBinding{{}, InputBindingTarget::UnderPointer}) ||
            !world->set(focus_keyboard, InputBinding{{}, InputBindingTarget::Focus}) ||
            !world->set(element_keyboard, InputBinding{element_target, InputBindingTarget::Element}))
            throw std::runtime_error("failed to set benchmark bindings");
#endif

        for (size_t i = 0; i < 2; ++i) world->step();
        router = std::make_unique<Router>(*world, library.picking(), viewer);
        router->on_screen(world->board_step() - 1, 1);
        world->on<Input>([this](World&, Id, const Input&) { ++delivered; });
    }

    Id source(Source category, uint64_t instance = 0) {
        Id id = source_id(category, instance);
        if (!world->create_with_id(id, device) || !world->add<InputSource>(id) || !world->set(id, InputCategory{category}))
            throw std::runtime_error("failed to make a benchmark source");
        return id;
    }

    Id box(Id parent, double x = 0) {
        Id id = world->create(parent);
        Placement placement;
        placement.pos = {x, 0, 0};
        if (!id || !world->set(id, placement) || !world->set(id, Bounds{{0, 0, 0}, {128, 128, 0}}))
            throw std::runtime_error("failed to make a benchmark element");
        return id;
    }

    void send(const Input& in) {
        router->feed(in);
        world->dispatch();
    }

    void settle() {
        world->step();
        router->on_screen(world->board_step() - 1, 1);
    }

    void pointer_contact() {
        PointerId id = next_pointer++;
        Input in = pointer(id, Phase::Down, 50, 50);
        send(in);
        for (size_t move = 0; move < kMovesPerContact; ++move) {
            in.phase = Phase::Move;
            in.at = {50 + 0.1 * double(move + 1), 50};
            in.screen = {float(in.at.x), float(in.at.y)};
            send(in);
        }
        in.phase = Phase::Up;
        send(in);
    }

    void key_pair(Id source_part) {
        send(key(source_part, Phase::Down));
        send(key(source_part, Phase::Up));
    }
};

template <class Run> void measure(Scene& scene, std::string_view name, size_t warmup_units, size_t units_per_sample,
                                   size_t records_per_unit, Run run) {
    run(warmup_units);
    scene.settle();
    std::vector<double> ns_per_record;
    ns_per_record.reserve(kSamples);
    for (size_t sample = 0; sample < kSamples; ++sample) {
        uint64_t before = scene.delivered;
        auto start = std::chrono::steady_clock::now();
        run(units_per_sample);
        auto end = std::chrono::steady_clock::now();
        size_t records = units_per_sample * records_per_unit;
        if (scene.delivered - before != records) throw std::runtime_error("benchmark delivered an unexpected number of input records");
        double elapsed = std::chrono::duration<double, std::nano>(end - start).count();
        ns_per_record.push_back(elapsed / double(records));
        scene.settle();
    }
    std::sort(ns_per_record.begin(), ns_per_record.end());
    double median = ns_per_record[ns_per_record.size() / 2];
    std::cout << "scenario=" << name << " records_per_sample=" << units_per_sample * records_per_unit << " samples=" << kSamples
              << " median_ns_per_record=" << std::fixed << std::setprecision(2) << median
              << " records_per_second=" << std::setprecision(0) << (1e9 / median) << '\n';
}

} // namespace

int main() {
    try {
        Scene scene;
#if defined(DV_I4B_BENCH_BASELINE)
        std::cout << "router=origin-main baseline\n";
#else
        std::cout << "router=PR-27 I4b\n";
#endif
        std::cout << "nested_levels=" << kNestedLevels << " siblings_per_level=" << kSiblingsPerLevel
                  << " moves_per_contact=" << kMovesPerContact << '\n';

        measure(scene, "under-pointer hit-test+bubble+capture", kWarmupPointerContacts, kPointerContactsPerSample,
                kMovesPerContact + 2, [&](size_t count) {
                    for (size_t i = 0; i < count; ++i) scene.pointer_contact();
                });

        scene.router->focus(scene.focus_target);
        measure(scene, "keyboard Focus binding", kWarmupKeyPairs, kKeyPairsPerSample, 2, [&](size_t count) {
            for (size_t i = 0; i < count; ++i) scene.key_pair(scene.focus_keyboard);
        });

        scene.router->focus(scene.element_target);
        measure(scene, "keyboard Element binding (main: Focus equivalent)", kWarmupKeyPairs, kKeyPairsPerSample, 2,
                [&](size_t count) {
            for (size_t i = 0; i < count; ++i) scene.key_pair(scene.element_keyboard);
        });
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "input router benchmark failed: " << e.what() << '\n';
        return 1;
    }
}
