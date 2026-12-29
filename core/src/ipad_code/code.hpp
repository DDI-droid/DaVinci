#pragma once
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/bulk.hpp"
#include "loops.hpp"
#include "wasmi.hpp"

namespace dv::ipad_code {

// Compiled code, loaded for one world, and what its running turn has asked for so far. DaVinci's calls, in calls.cpp, work on it.
class Code {
public:
    // A system or an observer that the code's top level registered.
    struct Entry {
        std::string name;
        // Addresses of functions in the code.
        uint32_t run = 0, hear = 0;
        HowOften how_often;
        // An observer's event, by the code's number for it, and the address where the code reads it.
        std::optional<uint32_t> heard;
        uint32_t event = 0;
    };

    Code(World& w, std::string name) : name(std::move(name)), world(w) {}
    Code(const Code&) = delete;
    Code& operator=(const Code&) = delete;

    // Reads the module and runs its top level, which leaves the world as it is; when it can't, why says so.
    bool load(std::span<const std::byte> wasm);
    // Gives the code the world's components; when one doesn't fit, why says so.
    bool bind();
    // One turn each; the last when it doesn't finish.
    void run(const Entry& system);
    void hear(const Entry& observer, Id id, const void* event);

    TypeId type(uint32_t number) const;

    const std::string name;
    std::string why;
    // Told why, once a turn was the last.
    std::function<void(const std::string& why)> ended;

    // For the calls.
    World& world;
    Room room;
    Copies copies{world.store(), room};
    // What its top level brings: components, by the numbers it knows them by, with the one it is describing, and systems and observers.
    std::vector<TypeDesc> components;
    TypeDesc described;
    std::vector<Entry> entries;
    // Its top level has run, so those no longer change.
    bool loaded = false;
    std::vector<Loop> loops;
    struct Grid {
        bulk::Grid grid;
        std::vector<float> sides[4];
    };
    std::vector<std::unique_ptr<Grid>> grids;
    std::array<std::vector<int32_t>, 2> pairs;

private:
    void turn(const char* function, std::initializer_list<uint64_t> args);

    struct Free {
        void operator()(dv_wasm* module) const { dv_wasm_free(module); }
    };
    // None once the code is switched off.
    std::unique_ptr<dv_wasm, Free> module_;
    // The world's types for its components.
    std::vector<TypeId> types_;
};

// Every call that code on an iPad can make.
std::span<const dv_wasm_call> calls();

// Why the board has no type for a component of the code.
std::string misfit(const Store& s, const TypeDesc& code);

} // namespace dv::ipad_code
