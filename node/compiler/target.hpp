#pragma once
#include <array>

#include "compiler/compiler.hpp"

namespace dv::compiler {

struct Target {
    TargetProcessor processor;
    const char* directory;
    const char* triple;
    const char* emulation;
};

inline constexpr std::array<Target, 2> kTargets{{
    {TargetProcessor::X64, "x64", "x86_64-unknown-linux-gnu", "elf_x86_64"},
    {TargetProcessor::Arm64, "arm64", "aarch64-unknown-linux-gnu", "aarch64linux"},
}};

inline const Target& target_for(TargetProcessor processor) {
    return kTargets[processor == TargetProcessor::Arm64 ? 1 : 0];
}

} // namespace dv::compiler
