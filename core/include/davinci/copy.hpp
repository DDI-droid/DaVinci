#pragma once
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// An asynchronous system, as in w.system("train", fn, asynchronous), runs beside the steps on a copy of the ECS and trades only changes with the board.
namespace dv {

constexpr double kForever = std::numeric_limits<double>::infinity();

// Something an agent changed by its own hand, with code that ran once or as an interaction agent sets a value; what its systems change isn't.
struct Edit {
    // The agent's number.
    uint16_t hand = 0;
    Id id;
    // By the copy's number; none: the entity itself came, went or moved.
    TypeId type = kNoType;
    bool had = false, has = false;
    // The value the copy had before the pull that brought this.
    std::vector<std::byte> before;
};

// What such a system calls on its copy, beside the calls every system uses. Each is for the copy's own thread, outside its loops.

// Brings the copy up to date; false once the system should stop. Observers of events on the copy hear what came meanwhile.
bool pull(World& w);
// Hands in what the system changed since its last push, all of it or none; the board writes it at the end of a step. Agents' ones also hand in systems and observers of components, with w.system(), w.on_set() and the like.
void push(World& w);
// Sleeps until something changes on the entity or an event comes for it, at most so many seconds, then pulls. A signal handler that ran wakes it too.
bool wait(World& w, Id entity, double seconds = kForever);
// The same for anything on the copy.
bool wait(World& w, double seconds = kForever);

// From now on each pull keeps what agents changed by their own hand; the first one of a copy, which brings the whole board, none.
void keep_edits(World& w);
// Those the pulls since the last call brought.
std::vector<Edit> take_edits(World& w);

// A payload's bytes come with w.payloads().fetch and stay until the next pull. Those the board doesn't hold it's asked for, and fetch finds them some steps later.

// Tells the author of the system something, with the next push.
void tell_author(World& w, const std::string& text);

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
    // Whether one that is gone runs again from the top, as the process it was in ended without its doing.
    virtual bool again() const { return false; }
    // Ends it now, without its help; false where that can't be done.
    virtual bool end() = 0;
    // The board's type for one the system made; none if the board can't have it.
    virtual TypeId type_for(World& board, const TypeDesc& d) { return board.component(d); }
};

// Adds an agent's, which `start` makes run, such as in a process. For one that is there already this is its new code: the old one ends first, and one of DaVinci's own stays in the library, stopped.
void async_system(World& w, const std::string& name, AsyncStart start, Author author = {});
// Adds one of DaVinci's own, to its library; with an agent's number, what it changes is by that agent's own hand.
void library_async_system(World& w, const std::string& name, AsyncStart start, uint16_t hand = 0);

size_t copy_block_bytes();
CopyBlock& make_copy_block(void* memory, const CopyStart& start);
// Writes what a system asks of the board's systems, for the board's AskedFn: to another process a function's address means nothing.
using PutAskFn = std::function<std::vector<std::byte>(World::SystemAsk&)>;

// Runs fn on a copy that meets its board through the block, and hands in the rest when it returns.
void run_on_copy(CopyBlock& block, const World::SystemFn& fn, const PutAskFn& put_ask = {});
// The same without a function, for a program that connected: its copy, which it pulls first, and pushes and lets go of when it is done.
std::shared_ptr<World> open_copy(CopyBlock& block);
// The end of such a copy, said by either side; it hands in nothing more.
void let_go(CopyBlock& block);
bool was_let_go(const CopyBlock& block);

// Who hears what the author of an asynchronous system should know, such as why it crashed; without this the board reports it.
using AsyncTellFn = std::function<void(const std::string& system, Author author, const std::string& what, bool crashed)>;
// Does what one of the author's asynchronous systems asked of the board's systems.
using AskedFn = std::function<void(Author author, std::span<const std::byte> ask)>;
void on_async_news(World& w, AsyncTellFn tell, AskedFn asked = {});

} // namespace dv
