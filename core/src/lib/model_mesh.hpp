#pragma once
#include <span>
#include <string>
#include <vector>

#include "davinci/lib/media.hpp"

namespace dv::model {

// What drawing a model takes, made of its file: the bytes of its two payloads, or why it can't be drawn.
struct Made {
    Model model;
    std::vector<std::byte> mesh, pictures;
    std::string problem;
};

// Runs on the loader's threads.
Made make(std::span<const std::byte> file);

} // namespace dv::model
