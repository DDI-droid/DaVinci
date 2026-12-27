#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace dv::code_process {

// Which request a thread runs code for: its once() calls are counted for the board process, and print() goes to its answer.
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
    // How many once() calls `request`, the last to compile, made; none when its snippet failed.
    size_t queued(uint64_t request) const { return request == request_ ? calls_ : 0; }
    void drop(uint64_t request) {
        if (request == request_) calls_ = 0;
    }

private:
    // Only the compile thread's.
    uint64_t request_ = kReplay;
    size_t calls_ = 0;
};

} // namespace dv::code_process
