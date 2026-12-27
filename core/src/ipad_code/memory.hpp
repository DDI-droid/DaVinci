#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "wasmi.hpp"

namespace dv::ipad_code {

// Thrown by one of DaVinci's calls: ends the run that made it.
struct Stop {
    std::string why;
};

// The memory compiled code runs in; an address there counts from its start.
class Memory {
public:
    explicit Memory(dv_wasm* module) : start_(dv_wasm_memory(module, &size_)) {}
    explicit Memory(dv_wasm_caller* caller) : start_(dv_wasm_caller_memory(caller, &size_)) {}

    template <class T> T* at(uint32_t address, size_t n = 1) const {
        if (address % alignof(T) || address > size_ || n > (size_ - address) / sizeof(T)) throw Stop{"it gave an address outside its memory"};
        return reinterpret_cast<T*>(start_ + address);
    }

private:
    size_t size_ = 0;
    std::byte* start_;
};

// Memory a turn is given there, beside what the code allocates itself; the next turn starts over in it.
class Room {
public:
    // Before each of DaVinci's calls, the only time when the memory can grow.
    void enter(dv_wasm_caller* caller) { caller_ = caller; }
    Memory memory() const { return Memory(caller_); }
    // Moves the memory when it has to grow, so what memory() gave before is no longer good.
    uint32_t take(size_t bytes);
    void start_over() { used_ = 0; }

private:
    dv_wasm_caller* caller_ = nullptr;
    uint32_t start_ = 0;
    size_t size_ = 0, used_ = 0;
};

} // namespace dv::ipad_code
