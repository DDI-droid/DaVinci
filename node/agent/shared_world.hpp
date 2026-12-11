#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "davinci/world.hpp"

namespace dv::agent {

// Where a board's world is mapped: the same address in the main process and in the board's agent process.
struct WorldPlace {
    // Above the executable and its heap, far below the libraries and stack the kernel places top down.
    static constexpr uintptr_t kDefaultAddress = uintptr_t(0x200000000000);
    // Huge pages need it, and ranges are carved at this grain.
    static constexpr uintptr_t kAlign = uintptr_t(1) << 21;
    uintptr_t address = kDefaultAddress;
    size_t reserve = World::kDefaultReserve;
};

// The end of the user address range the kernel hands out by default: the main thread's stack sits just under it.
uintptr_t user_address_end();

// Why the place cannot be mapped: this CPU's and kernel's address bits, or something in the process already there.
// Empty when it can.
std::string check_place(const WorldPlace& p);

// A board's world on a shared arena: created by the main process, mapped again by the board's agent process.
class SharedWorld {
public:
    // Null, with the reason in `error`, when the place does not fit this machine.
    static std::unique_ptr<SharedWorld> create(uint16_t device, const WorldPlace& p, std::string* error);
    // The world the main process shares through fd, mapped at the same place.
    static std::unique_ptr<SharedWorld> map(int fd, const WorldPlace& p, std::string* error);
    ~SharedWorld();
    SharedWorld(const SharedWorld&) = delete;
    SharedWorld& operator=(const SharedWorld&) = delete;

    // This process's one World over the shared store, which must go before the SharedWorld; null after the first.
    std::unique_ptr<World> make_world();
    Arena& arena() { return *arena_; }
    int fd() const { return fd_; }
    const WorldPlace& place() const { return place_; }

private:
    SharedWorld(Arena* a, int fd, const WorldPlace& p) : arena_(a), fd_(fd), place_(p) {}
    Arena* arena_;
    int fd_;
    WorldPlace place_;
    bool made_ = false;
};

} // namespace dv::agent
