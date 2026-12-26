#pragma once
#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace dv::compiler {

// Runs work in a forked child of this process, one at a time, so that an error or a crash stays there.
class Child {
public:
    Child() = default;
    ~Child();
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    // Sends the child's answer and ends the child.
    using Answer = std::function<void(std::span<const std::byte>)>;
    // What `work` answered; nothing, with the reason in `problem`, if it crashed or took longer than `deadline`.
    std::vector<std::byte> run(std::chrono::milliseconds deadline, const std::function<void(const Answer&)>& work, std::string* problem);

private:
    int wait();

    pid_t pid_ = 0;
};

} // namespace dv::compiler
