#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "davinci/lib/process.hpp"

// What a launch spec asks of this machine: whether it can be launched, and the environment its app gets.
namespace dv::process {

// Channels take the app's fd numbers from here on, in spec order.
constexpr int kFirstChannelFd = 3;
constexpr uint32_t kCpuWeightMax = 10000;
constexpr uint64_t kCpuPeriodUs = 100000;
// The kernel's smallest cpu.max quota is 1 ms, a hundredth of the period.
constexpr double kMinCpus = 0.01;
constexpr double kMaxCpus = 65536;

// Why a spec or a set of limits cannot be applied, or nothing.
std::optional<std::string> invalid(const LaunchSpec& spec);
std::optional<std::string> invalid(const Limits& limits);

// The app's environment: base, then spec.env, then what preloads and channels add, appended and never replacing.
std::vector<std::string> build_environment(const LaunchSpec& spec, const std::vector<std::string>& base);

// The node's own environment, as "NAME=value" entries.
std::vector<std::string> current_environment();

// The same program, able to connect to the board: with a channel to ask on, and with `python_path` among the places its Python looks in.
LaunchSpec with_board(LaunchSpec spec, const std::string& python_path);

// A file beside the running program.
std::string beside_this_program(const std::string& name);

} // namespace dv::process
