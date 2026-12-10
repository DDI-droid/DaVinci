#include "ranges.hpp"

#include <algorithm>

namespace dv::render {

uint32_t Ranges::take(uint32_t n) {
    for (auto it = free_.begin(); it != free_.end(); ++it) {
        if (it->second < n) continue;
        uint32_t at = it->first, left = it->second - n;
        free_.erase(it);
        if (left) free_.emplace(at + n, left);
        return at;
    }
    uint32_t at = end_;
    end_ += n;
    return at;
}

void Ranges::give(uint32_t at, uint32_t n) {
    if (n == 0) return;
    auto next = free_.lower_bound(at);
    if (next != free_.end() && next->first == at + n) {
        n += next->second;
        next = free_.erase(next);
    }
    if (next != free_.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == at) {
            at = prev->first;
            n += prev->second;
            free_.erase(prev);
        }
    }
    if (at + n == end_) {
        end_ = at;
        return;
    }
    free_.emplace(at, n);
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
