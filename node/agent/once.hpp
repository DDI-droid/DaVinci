#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

namespace dv::board_process {

// What one request's once-actions printed.
struct OnceOutput {
    uint64_t request = 0;
    std::string output;
};

// Once-actions wait here from the compile that queued them to the turn that runs them; print() goes to the current request.
class OnceQueue {
public:
    static OnceQueue& get();

    // While a scope lives on a thread, once() queues for `request` and print() appends to `out`; request 0 replays.
    class Scope {
    public:
        Scope(uint64_t request, std::string* out);
        ~Scope();

    private:
        uint64_t request_;
        std::string* out_;
    };
    static constexpr uint64_t kReplay = 0;

    void add(std::function<void(World&)> action);
    void print(std::string_view text);
    // How many actions `request` queued; dropped when its snippet failed.
    size_t queued(uint64_t request);
    void drop(uint64_t request);

    // Runs every queued action in order; what each request's actions printed, in the order they ran.
    std::vector<OnceOutput> run_all(World& w, const std::function<void(uint64_t)>& running);

private:
    struct Action {
        uint64_t request;
        std::function<void(World&)> fn;
    };
    std::mutex mu_;
    std::vector<Action> actions_;
};

// The answer of a kRunOnce turn: each request's output, and the commands its actions left for the main process.
struct OnceAnswer {
    std::vector<OnceOutput> outputs;
    std::vector<std::byte> commands;
};
std::vector<std::byte> encode(const OnceAnswer& a);
bool decode(std::span<const std::byte> b, OnceAnswer& a);

} // namespace dv::board_process
