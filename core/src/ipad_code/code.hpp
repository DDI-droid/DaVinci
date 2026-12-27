#pragma once
#include <memory>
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
        // An observer's event, and the address where the code reads it.
        TypeId heard = kNoType;
        uint32_t event = 0;
    };

    Code(World& w, std::string name) : name(std::move(name)), world(w) {}
    ~Code() {
        if (module_) dv_wasm_free(module_);
    }
    Code(const Code&) = delete;
    Code& operator=(const Code&) = delete;

    // Reads the module and runs its top level; when it can't, why says so.
    bool load(std::span<const std::byte> wasm);
    // One turn each; the last when it doesn't finish.
    void run(const Entry& system);
    void hear(const Entry& observer, Id id, const void* event);

    TypeId type(uint32_t number) const;

    const std::string name;
    std::string why;

    // For the calls.
    World& world;
    Room room;
    Copies copies{world.store(), room};
    // The components the code uses by the numbers it knows them by, and the one it is describing.
    std::vector<TypeId> types;
    TypeDesc described;
    std::vector<Entry> entries;
    // Its top level has run, so entries no longer changes.
    bool loaded = false;
    std::vector<Loop> loops;
    struct Grid {
        bulk::Grid grid;
        std::vector<float> sides[4];
    };
    std::vector<std::unique_ptr<Grid>> grids;
    std::vector<int32_t> pairs[2];

private:
    bool turn(const char* function, std::initializer_list<uint64_t> args);

    dv_wasm* module_ = nullptr;
    // An observer that ended this way; the world keeps this for systems.
    bool crashed_ = false;
};

// Every call that code on an iPad can make.
std::span<const dv_wasm_call> calls();

// The number of the world's component for this one, or a Stop when it is laid out differently or the board has none.
TypeId bind(World& w, const TypeDesc& d);

} // namespace dv::ipad_code
