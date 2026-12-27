#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "davinci/world.hpp"

namespace dv::code_process {

// What code that runs again and again printed last: its agent is told what is new, at most once a second.
class PrintedBefore {
public:
    bool news(World& w, const std::string& printed);

private:
    std::string last_;
    uint64_t next_step_ = 0;
};

// Which request a thread runs code for: the run-once systems it adds are counted, as its answer waits for them, and print() goes to that answer.
class OnceQueue {
public:
    static OnceQueue& get();

    // While a scope lives on a thread, that thread works for `request` and print() appends to `out`; request 0 replays.
    class Scope {
    public:
        Scope(uint64_t request, std::string* out);
        ~Scope();

    private:
        uint64_t request_;
        std::string* out_;
    };
    static constexpr uint64_t kReplay = 0;

    void add();
    void print(std::string_view text);
    // How many run-once systems `request`, the last to start, added.
    size_t queued(uint64_t request) const { return request == request_ ? calls_ : 0; }

private:
    // Only the load thread's.
    uint64_t request_ = kReplay;
    size_t calls_ = 0;
};

} // namespace dv::code_process
