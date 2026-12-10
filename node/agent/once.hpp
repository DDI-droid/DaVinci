#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

namespace dv::agent {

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

    // Runs every queued action in order; the outputs, per request, go into the answer.
    std::vector<std::byte> run_all(World& w, const std::function<void(uint64_t)>& running);

private:
    struct Action {
        uint64_t request;
        std::function<void(World&)> fn;
    };
    std::mutex mu_;
    std::vector<Action> actions_;
};

// The answer of a kRunOnce turn: each request's output, in the order they ran.
struct OnceOutput {
    uint64_t request = 0;
    std::string output;
};
std::vector<OnceOutput> decode_once_outputs(std::span<const std::byte> b, bool* ok);

} // namespace dv::agent
