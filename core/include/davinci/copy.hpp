#pragma once
#include <functional>
#include <limits>
#include <memory>
#include <string>

#include "davinci/world.hpp"

// An asynchronous system runs beside the steps on a copy of the ECS, and trades only changes with the board.
namespace dv {

constexpr double kForever = std::numeric_limits<double>::infinity();

// What such a system calls on its copy, beside the calls every system uses. Each is for the copy's own thread, outside its loops.

// Brings the copy up to date; false once the system should stop. Observers of events on the copy hear what came meanwhile.
bool pull(World& w);
// Hands in what the system changed since its last push; the board writes it at the end of a step.
void push(World& w);
// Sleeps until something changes on the entity or an event comes for it, at most so many seconds, then pulls.
bool wait(World& w, Id entity, double seconds = kForever);
// The same for anything on the copy.
bool wait(World& w, double seconds = kForever);

// Adds a system that runs beside the steps on a thread of its own until it returns. One by this name ends first, and then this is its code.
void async_system(World& w, const std::string& name, World::SystemFn fn, Author author = {});

// The memory one asynchronous system shares with its board.
struct CopyBlock;
struct StepList;

// What a system's copy starts from.
struct CopyStart {
    const Store* board = nullptr;
    const StepList* steps = nullptr;
    // The first of the ids the board gives it, and which of its asynchronous systems it is.
    uint64_t first_id = 0;
    uint16_t number = 0;
};

// One asynchronous system as it runs, wherever that is; destroying it ends it.
class AsyncRun {
public:
    virtual ~AsyncRun() = default;
    virtual CopyBlock& block() = 0;
    // Whether it is gone; `why` says how, for one that didn't return.
    virtual bool gone(std::string& why) = 0;
    // Ends it now, without its help; false where that can't be done.
    virtual bool end() = 0;
    // The board's type for one the system made; none if the board can't have it.
    virtual TypeId type_for(World& board, const TypeDesc& d) { return board.component(d); }
};

// The same as above, run by whatever `start` makes, such as a process.
void async_system(World& w, const std::string& name, AsyncStart start, Author author = {});

size_t copy_block_bytes();
CopyBlock& make_copy_block(void* memory, const CopyStart& start);
// Runs fn on a copy that meets its board through the block, and hands in the rest when it returns.
void run_on_copy(CopyBlock& block, const World::SystemFn& fn);

// Who hears that an asynchronous system crashed, and why; without this the board reports it.
using AsyncCrashFn = std::function<void(const std::string& system, Author author, const std::string& why)>;
void on_async_crash(World& w, AsyncCrashFn tell);

} // namespace dv
