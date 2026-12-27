#pragma once
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

// What modules.sh compiled from code/<name>.cpp, in the folder that DV_IPAD_MODULES names.
inline std::vector<std::byte> module_bytes(const std::string& name) {
    const char* folder = std::getenv("DV_IPAD_MODULES");
    std::ifstream file(std::string(folder ? folder : ".") + "/" + name + ".wasm", std::ios::binary);
    if (!file) throw std::runtime_error("no module " + name + ": set DV_IPAD_MODULES to the folder modules.sh wrote");
    const std::vector<char> read{std::istreambuf_iterator<char>(file), {}};
    const auto* bytes = reinterpret_cast<const std::byte*>(read.data());
    return {bytes, bytes + read.size()};
}
