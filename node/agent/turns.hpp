#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace dv::agent {

// How a waiting side waits: spin first, then sleep.
struct WaitSettings {
    // Measured (doc, Q13): a round trip takes 0.15 us when the waiter spins up to 20 us, 18 us when it sleeps at once.
    uint32_t spin_ns = 20000;
    // How often the sleeping main process checks that the agent process is still alive.
    uint32_t check_ns = 1000000;
    // How long one turn may take before the main process gives up on the agent process, a node setting.
    uint64_t deadline_ns = 1000000000;
};

enum class Waited : uint8_t { Answered, Gone, Overdue };

// A board step handed to the agent process and back through memory both map: a kind and a message each way.
class Turns {
public:
    // The main process makes the block; its messages hold up to `capacity` bytes, committed as they are written.
    static std::unique_ptr<Turns> create(size_t capacity, WaitSettings wait, std::string* error);
    // The agent process maps the block it was handed.
    static std::unique_ptr<Turns> map(int fd, std::string* error);
    ~Turns();
    Turns(const Turns&) = delete;
    Turns& operator=(const Turns&) = delete;

    int fd() const { return fd_; }
    size_t capacity() const;
    // Where the next call or answer is written.
    std::span<std::byte> message();

    // Main: sends `bytes` of message() as `kind`; waits for the answer unless the agent dies or the deadline passes.
    Waited call(uint32_t kind, size_t bytes, const std::function<bool()>& alive);
    // After a call: the answer's kind and bytes, and whether more of the answer follows.
    uint32_t answer_kind() const;
    std::span<const std::byte> answer() const;
    bool answer_continues() const;

    // Agent: waits for the next call and returns its kind; its bytes are in request().
    uint32_t next();
    std::span<const std::byte> request() const;
    // Agent: answers the call with `bytes` of message(); `continues` when the rest follows on the next call.
    void reply(uint32_t kind, size_t bytes, bool continues = false);

    // What the agent runs now, so a crash names it; 0 between behaviors.
    void set_running(uint64_t behavior);
    uint64_t running() const;

    struct Block;

private:
    Turns(Block* b, size_t mapped, int fd);
    Block* b_;
    size_t mapped_;
    int fd_;
    uint32_t seen_ = 0;
};

} // namespace dv::agent
