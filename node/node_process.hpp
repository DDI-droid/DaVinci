#pragma once
#include <functional>
#include <string>

// The node process: one per machine, without a world. It starts the board process, and starts it again from its save after a crash.
namespace dv::node_process {

// How the board process tells its node process something, a line of text at a time.
using Tell = std::function<void(const std::string& text)>;

// Runs `board` in a process of its own, and again after every crash; `heard` gets what it tells. Returns this process's exit code, once the board process has ended by itself or a stop was asked for.
int run(const std::function<int(const Tell& tell)>& board, const std::function<void(const std::string& text)>& heard);

} // namespace dv::node_process
