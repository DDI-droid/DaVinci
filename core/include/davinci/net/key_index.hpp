#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "davinci/base.hpp"

namespace dv::net {

inline std::uint64_t mix_bits(std::uint64_t value) {
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return value;
}

// Keyed hash of traffic, channel and key; a random seed stops peers from choosing colliding keys.
class KeyHasher {
public:
    explicit KeyHasher(std::uint64_t seed = 0) {
        if (!seed) {
            std::random_device device;
            seed = (std::uint64_t(device()) << 32) ^ device();
        }
        first_ = mix_bits(seed);
        second_ = mix_bits(seed ^ 0xD6E8FEB86659FD93ull);
    }

    std::uint64_t operator()(std::uint8_t traffic, std::uint64_t channel, std::uint64_t key) const {
        std::uint64_t value = mix_bits(first_ + traffic);
        value = mix_bits(value ^ channel);
        return mix_bits((value ^ key) + second_);
    }

private:
    std::uint64_t first_ = 0;
    std::uint64_t second_ = 0;
};

// Linear probing over twice the capacity in cells; never resizes, never refuses an insert within capacity.
class KeyIndex {
public:
    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

    explicit KeyIndex(std::size_t capacity) : capacity_(capacity) {
        DV_CHECK(capacity <= std::numeric_limits<std::size_t>::max() / 4, "network key index size overflow");
        cells_.resize(std::bit_ceil(std::max<std::size_t>(capacity, 1) * 2));
        mask_ = cells_.size() - 1;
    }

    // Returns the slot with an equal hash for which match(slot) holds; counts each cell inspected.
    template <typename Match>
    std::size_t find(std::uint64_t hash, Match&& match, std::uint64_t& probes) const {
        for (std::size_t i = hash & mask_;; i = (i + 1) & mask_) {
            const Cell& cell = cells_[i];
            ++probes;
            if (cell.slot == kNone) return kNone;
            if (cell.hash == hash && match(cell.slot)) return cell.slot;
        }
    }

    void insert(std::uint64_t hash, std::size_t slot, std::uint64_t& probes) {
        DV_CHECK(count_ < capacity_, "network key index is full");
        std::size_t i = hash & mask_;
        ++probes;
        while (cells_[i].slot != kNone) {
            i = (i + 1) & mask_;
            ++probes;
        }
        cells_[i] = Cell{hash, slot};
        ++count_;
    }

    void erase(std::uint64_t hash, std::size_t slot) {
        std::size_t hole = hash & mask_;
        while (cells_[hole].slot != slot) {
            DV_CHECK(cells_[hole].slot != kNone, "network key index lost an entry");
            hole = (hole + 1) & mask_;
        }
        std::size_t next = hole;
        while (true) {
            next = (next + 1) & mask_;
            if (cells_[next].slot == kNone) break;
            const std::size_t home = cells_[next].hash & mask_;
            if (((next - home) & mask_) >= ((next - hole) & mask_)) {
                cells_[hole] = cells_[next];
                hole = next;
            }
        }
        cells_[hole] = Cell{};
        --count_;
    }

    std::size_t size() const { return count_; }
    std::size_t capacity() const { return capacity_; }
    std::size_t cell_count() const { return cells_.size(); }

private:
    struct Cell {
        std::uint64_t hash = 0;
        std::size_t slot = kNone;
    };

    std::size_t capacity_ = 0;
    std::size_t count_ = 0;
    std::size_t mask_ = 0;
    std::vector<Cell> cells_;
};

} // namespace dv::net
