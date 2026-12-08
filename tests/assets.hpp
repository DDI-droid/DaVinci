#pragma once
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// A file's bytes; empty when it is missing.
inline std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<char> c((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(c.size());
    if (!c.empty()) std::memcpy(out.data(), c.data(), c.size());
    return out;
}

// A file from the repository's assets folder, which ships.
inline std::vector<std::byte> read_asset(const char* name) { return read_file(std::string(DV_ASSETS_DIR) + "/" + name); }

// A file only the tests use, never shipped.
inline std::vector<std::byte> read_test_file(const char* name) { return read_file(std::string(DV_TESTS_DIR) + "/" + name); }
