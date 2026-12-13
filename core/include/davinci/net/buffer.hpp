#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

namespace dv::net {

struct BufferCopyCounter {
    // Counts only bytes copied by BufferSlice::copy_to.
    std::atomic<std::uint64_t> copy_to_bytes{0};
};

class Buffer {
public:
    // The owner keeps bytes immutable and address-stable until every shared handle is released.
    Buffer(std::shared_ptr<const void> owner, std::span<const std::byte> bytes,
           std::shared_ptr<BufferCopyCounter> copy_counter = {})
        : owner_(std::move(owner)), data_(bytes.data()), size_(bytes.size()), copy_counter_(std::move(copy_counter)) {}

    std::span<const std::byte> bytes() const { return {data_, size_}; }
    std::size_t size() const { return size_; }
    bool valid() const { return !size_ || (owner_ && data_); }
    const std::shared_ptr<BufferCopyCounter>& copy_counter() const { return copy_counter_; }

private:
    std::shared_ptr<const void> owner_;
    const std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::shared_ptr<BufferCopyCounter> copy_counter_;
};

using BufferHandle = std::shared_ptr<const Buffer>;

struct BufferSlice {
    BufferHandle buffer;
    std::size_t offset = 0;
    std::size_t size = 0;

    bool valid() const {
        return (!buffer && !size && !offset) ||
               (buffer && buffer->valid() && offset <= buffer->size() && size <= buffer->size() - offset);
    }

    std::span<const std::byte> bytes() const {
        return valid() && buffer ? buffer->bytes().subspan(offset, size) : std::span<const std::byte>{};
    }

    bool copy_to(std::span<std::byte> into) const {
        if (!valid() || into.size() < size) return false;
        if (size) std::memcpy(into.data(), bytes().data(), size);
        if (size && buffer->copy_counter()) buffer->copy_counter()->copy_to_bytes.fetch_add(static_cast<std::uint64_t>(size), std::memory_order_relaxed);
        return true;
    }
};

} // namespace dv::net
