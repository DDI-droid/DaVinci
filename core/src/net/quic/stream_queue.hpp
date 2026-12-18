#pragma once

#include <cstddef>
#include <utility>
#include <vector>

namespace dv::net::quic {

// First in, first out over a vector, for a stream's units or chunks: it takes nothing until its first item and then only the items' own size, where a deque takes a whole block per stream: 4 KiB at its first item in libc++ (Apple), 512 bytes even empty in libstdc++ (Linux).
template <class T>
class StreamQueue {
public:
    bool empty() const { return head_ == items_.size(); }
    std::size_t size() const { return items_.size() - head_; }
    T& front() { return items_[head_]; }
    T& back() { return items_.back(); }
    void push_back(T&& item) { items_.push_back(std::move(item)); }
    void pop_back() {
        items_.pop_back();
        if (empty()) clear();
    }
    void pop_front() {
        items_[head_] = T(); // What the item holds is let go now, not when its place is reused.
        if (++head_ == items_.size()) {
            clear();
        } else if (head_ >= kCompactAfter && 2 * head_ >= items_.size()) { // The places before the head are reused once they are half the vector.
            items_.erase(items_.begin(), items_.begin() + static_cast<std::ptrdiff_t>(head_));
            head_ = 0;
        }
    }
    void clear() {
        items_.clear();
        head_ = 0;
    }
    typename std::vector<T>::const_iterator begin() const { return items_.begin() + static_cast<std::ptrdiff_t>(head_); }
    typename std::vector<T>::const_iterator end() const { return items_.end(); }

private:
    static constexpr std::size_t kCompactAfter = 16;
    std::vector<T> items_;
    std::size_t head_ = 0;
};

} // namespace dv::net::quic
