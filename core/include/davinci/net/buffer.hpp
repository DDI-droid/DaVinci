#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

namespace dv::net {

// Immutable bytes kept alive by a shared owner; a view shares the owner and copies nothing.
class Buffer {
public:
    // The owner keeps bytes immutable and address-stable until every shared handle is released.
    Buffer(std::shared_ptr<const void> owner, std::span<const std::byte> bytes)
        : owner_(std::move(owner)), data_(bytes.data()), size_(bytes.size()) {}

    std::span<const std::byte> bytes() const { return {data_, size_}; }
    std::size_t size() const { return size_; }
    bool valid() const { return !size_ || (owner_ && data_); }
    const std::shared_ptr<const void>& owner() const { return owner_; }

private:
    std::shared_ptr<const void> owner_;
    const std::byte* data_ = nullptr;
    std::size_t size_ = 0;
};

using BufferHandle = std::shared_ptr<const Buffer>;

} // namespace dv::net
