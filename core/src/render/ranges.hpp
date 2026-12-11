#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

// Ranges of a growing array with best-fit allocation and adjacent-free merging.
namespace dv::render {

class Ranges {
public:
    // The start of n free slots; past the end when nothing free fits.
    uint32_t take(uint32_t n);
    void give(uint32_t at, uint32_t n);
    // One past the last slot in use.
    uint32_t end() const { return end_; }

private:
    std::map<uint32_t, uint32_t> free_by_offset_;
    std::set<std::pair<uint32_t, uint32_t>> free_by_size_;
    uint32_t end_ = 0;
};

// Slot ranges written since they were last uploaded, merged when they touch.
class Dirty {
public:
    void mark(uint32_t at, uint32_t n);
    // The marked ranges in order, merged, and forgotten.
    std::vector<std::pair<uint32_t, uint32_t>> take();
    bool empty() const { return marks_.empty(); }

private:
    std::vector<std::pair<uint32_t, uint32_t>> marks_;
};

} // namespace dv::render
