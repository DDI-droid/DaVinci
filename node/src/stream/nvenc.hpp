#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "encoder.hpp"

// NVIDIA's HEVC encoder, loaded when the program runs, so a machine without it builds and runs the same.
namespace dv::stream {

// The encoder on the GPU with this id, the one that draws; nothing, and why, when there is none.
std::unique_ptr<Encoders> open_nvenc(const std::array<uint8_t, 16>& gpu, std::string* why);

} // namespace dv::stream
