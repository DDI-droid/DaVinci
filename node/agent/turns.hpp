#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace dv::code_process {

// How each side waits: awake first, spinning, then asleep. Measured at 60 steps a second (bench/agent/handoff.cpp).
struct WaitSettings {
    // The code process, after a turn: so short that a board whose systems are done keeps no core busy.
    uint32_t spin_ns = 20000;
    // The board process, while a turn is out and the step can do nothing else.
    uint32_t turn_spin_ns = 200000;
    // The code process, woken at the start of a step, until the step's first turn; 0: it is not woken early.
    uint32_t awake_ns = 1000000;
    // How often the sleeping board process checks that the code process is still alive.
    uint32_t check_ns = 1000000;
    // How long one turn may take before the board process gives up on the code process, a node setting.
    uint64_t deadline_ns = 1000000000;
};

// Answered; Gone (the code process died or faulted); Overdue (past the deadline); Broken (its answer breaks the protocol).
enum class Waited : uint8_t { Answered, Gone, Overdue, Broken };

// Which of the code process's threads took a fault, as its fault handler records it.
enum class Faulted : uint32_t { None = 0, Turn = 1, Compile = 2 };

// A board step handed to the code process and back through shared memory, which the board process never trusts.
class Turns {
public:
    // The board process makes the block; its messages hold up to `capacity` bytes, committed as they are written.
    static std::unique_ptr<Turns> create(size_t capacity, WaitSettings wait, std::string* error);
    // The code process maps the block it was handed.
    static std::unique_ptr<Turns> map(int fd, std::string* error);
    ~Turns();
    Turns(const Turns&) = delete;
    Turns& operator=(const Turns&) = delete;

    int fd() const { return fd_; }
    size_t capacity() const { return capacity_; }
    // Where the next call or answer is written.
    std::span<std::byte> message();

    // Board process: sends `bytes` of message() as `kind` and waits for the answer, at most until `until` (clock_ns()).
    Waited call(uint32_t kind, size_t bytes, const std::function<bool()>& alive, uint64_t until);
    // The same, with this block's own turn deadline.
    Waited call(uint32_t kind, size_t bytes, const std::function<bool()>& alive) { return call(kind, bytes, alive, clock_ns() + wait_.deadline_ns); }
    // After an Answered call: the answer as it was checked when it came.
    uint32_t answer_kind() const { return answer_kind_; }
    std::span<const std::byte> answer() const;
    bool answer_continues() const { return answer_continues_; }

    // Board process: wakes a sleeping code process for a turn soon to come.
    void wake();

    // Code process: waits for the next call and returns its kind; its bytes are in request().
    uint32_t next();
    std::span<const std::byte> request() const;
    // Code process: answers the call with `bytes` of message(); `continues` when the rest follows on the next call.
    void reply(uint32_t kind, size_t bytes, bool continues = false);

    // What each code process thread runs now, so a crash names it; 0 when nothing.
    void set_running(uint64_t behavior);
    uint64_t running() const;
    // How many events of an observers' turn have begun; the board process starts it at 0.
    void set_begun(uint32_t events);
    uint32_t begun() const;
    void set_compiling(uint64_t what);
    uint64_t compiling() const;
    // The code process's fault handler records which thread faulted, so the board process need not wait for a core dump.
    void set_faulted(Faulted f);
    Faulted faulted() const;
    // The code process's resident memory as it last measured it; the board process cannot read a non-dumpable process.
    void set_resident(uint64_t bytes);
    uint64_t resident() const;

    static uint64_t clock_ns();

    struct Block;

private:
    Turns(Block* b, size_t mapped, int fd, size_t capacity, WaitSettings wait);
    Block* b_;
    size_t mapped_;
    int fd_;
    size_t capacity_;
    WaitSettings wait_;
    uint32_t seen_ = 0;
    uint32_t answer_kind_ = 0;
    size_t answer_bytes_ = 0;
    bool answer_continues_ = false;
};

} // namespace dv::code_process
