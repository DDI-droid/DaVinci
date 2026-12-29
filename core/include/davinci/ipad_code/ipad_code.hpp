#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string>

#include "davinci/world.hpp"

// Runs agents' C++ in a world on an iPad, where nothing compiles: the code comes as WebAssembly, written against module/ beside this file.
namespace dv::ipad_code {

// How long one turn may run. Time that the iPad spends on something else meanwhile doesn't count.
inline constexpr double kTurnSeconds = 0.1;

// The system a new one goes before or after; with neither it goes last, after DaVinci's own.
struct Place {
    std::string before, after;
};

// Adds the system or the observer of this name that the compiled code holds; when it can't, says why. A turn that crashes or runs too long is the last: World::report says so, and `ended` is told why.
std::string add(World& w, const std::string& name, std::span<const std::byte> wasm, const Place& place = {}, Author author = {},
                std::function<void(const std::string& why)> ended = {});

} // namespace dv::ipad_code
