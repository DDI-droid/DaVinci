#pragma once
#include <utility>

// A step never reads a file, since the whole board would wait for the disk.
namespace dv {

// While one stands, this thread runs a step, or draws one.
class InStep {
public:
    InStep() : outer_(std::exchange(now(), true)) {}
    ~InStep() { now() = outer_; }
    InStep(const InStep&) = delete;
    InStep& operator=(const InStep&) = delete;
    static bool& now() {
        static thread_local bool in = false;
        return in;
    }

private:
    bool outer_;
};

// Set by tests: called when a step reads a file, with what it read.
inline void (*on_step_read)(const char* what) = nullptr;

// Called wherever a file is read.
inline void reads_file(const char* what) {
    if (on_step_read && InStep::now()) on_step_read(what);
}

} // namespace dv
