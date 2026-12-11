#include "ranges.hpp"

#include <algorithm>

namespace dv::render {

uint32_t Ranges::take(uint32_t n) {
    auto best = free_by_size_.lower_bound({n, 0});
    if (best != free_by_size_.end()) {
        uint32_t size = best->first, at = best->second;
        free_by_size_.erase(best);
        free_by_offset_.erase(at);
        uint32_t left = size - n;
        if (left) {
            free_by_offset_.emplace(at + n, left);
            free_by_size_.emplace(left, at + n);
        }
        return at;
    }
    uint32_t at = end_;
    end_ += n;
    return at;
}

void Ranges::give(uint32_t at, uint32_t n) {
    if (n == 0) return;
    auto next = free_by_offset_.lower_bound(at);
    if (next != free_by_offset_.end() && next->first == at + n) {
        n += next->second;
        free_by_size_.erase({next->second, next->first});
        next = free_by_offset_.erase(next);
    }
    if (next != free_by_offset_.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == at) {
            at = prev->first;
            n += prev->second;
            free_by_size_.erase({prev->second, prev->first});
            free_by_offset_.erase(prev);
        }
    }
    if (at + n == end_) {
        end_ = at;
        return;
    }
    free_by_offset_.emplace(at, n);
    free_by_size_.emplace(n, at);
}

void Dirty::mark(uint32_t at, uint32_t n) {
    if (n) marks_.push_back({at, at + n});
}

std::vector<std::pair<uint32_t, uint32_t>> Dirty::take() {
    std::sort(marks_.begin(), marks_.end());
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (const auto& m : marks_) {
        if (!out.empty() && m.first <= out.back().second) out.back().second = std::max(out.back().second, m.second);
        else out.push_back(m);
    }
    marks_.clear();
    return out;
}

} // namespace dv::render
