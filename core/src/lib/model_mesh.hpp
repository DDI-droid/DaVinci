#pragma once
#include <span>
#include <string>
#include <vector>

#include "davinci/lib/media.hpp"

namespace dv::model {

// What drawing a model takes, made of its file: the bytes of its two payloads, or what is wrong with the file.
struct Made {
    Model model;
    std::vector<std::byte> mesh, pictures;
    std::string problem;
};

// Runs on the loader's threads.
Made make(std::span<const std::byte> file);
// Whether a mesh is laid out as make() does it, so a GPU that draws it reads nothing else.
bool whole(std::span<const std::byte> mesh);

} // namespace dv::model
