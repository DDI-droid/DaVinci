#pragma once
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// A file from the repository's assets folder; empty when it is missing.
inline std::vector<std::byte> read_asset(const char* name) {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/" + name, std::ios::binary);
    std::vector<char> c((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(c.size());
    if (!c.empty()) std::memcpy(out.data(), c.data(), c.size());
    return out;
}
