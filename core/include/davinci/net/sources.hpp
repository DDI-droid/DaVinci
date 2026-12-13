#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "davinci/net/stack.hpp"

namespace dv::net {

// Serves views of one resident buffer; the whole buffer counts as retained, so the limits refuse it when too big.
class ResidentSource final : public RecordSource {
public:
    explicit ResidentSource(BufferHandle buffer) : buffer_(std::move(buffer)) {}

    std::uint64_t size() const noexcept override { return buffer_ ? buffer_->size() : 0; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (!buffer_ || offset >= buffer_->size() || !max_bytes) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_->size() - offset, max_bytes));
        return std::make_shared<const Buffer>(buffer_->owner(), buffer_->bytes().subspan(static_cast<std::size_t>(offset), amount));
    }

    std::uint64_t retained_bytes(std::size_t) const noexcept override { return size(); }

private:
    BufferHandle buffer_;
};

// Produces each chunk on demand into a fresh buffer; the filler must give the same bytes for the same offset.
class GeneratedSource final : public RecordSource {
public:
    using Filler = std::function<void(std::uint64_t offset, std::span<std::byte> out)>;

    GeneratedSource(std::uint64_t size, Filler filler) : size_(size), filler_(std::move(filler)) {}

    std::uint64_t size() const noexcept override { return size_; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= size_ || !max_bytes) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset, max_bytes));
        auto storage = std::make_shared<std::vector<std::byte>>(amount);
        filler_(offset, std::span<std::byte>(storage->data(), storage->size()));
        std::shared_ptr<const void> owner = storage;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
    }

private:
    std::uint64_t size_;
    Filler filler_;
};

} // namespace dv::net
