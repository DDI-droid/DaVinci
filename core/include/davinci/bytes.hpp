#pragma once
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/base.hpp"

namespace dv {

// CRC32C (Castagnoli) of n bytes, continuing from crc; checks saved records and entries.
uint32_t crc32c(const void* data, size_t n, uint32_t crc = 0);

// Little-endian writer for wire messages and saved data.
class Writer {
public:
    std::vector<std::byte>& buf() { return b_; }
    const std::vector<std::byte>& buf() const { return b_; }
    size_t size() const { return b_.size(); }
    void clear() { b_.clear(); }

    template <class T> void put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        size_t at = b_.size();
        b_.resize(at + sizeof(T));
        std::memcpy(b_.data() + at, &v, sizeof(T));
    }
    void u8(uint8_t v) { put(v); }
    void u16(uint16_t v) { put(v); }
    void u32(uint32_t v) { put(v); }
    void u64(uint64_t v) { put(v); }
    void id(Id v) { put(v.v); }
    void var(uint64_t v) {
        while (v >= 0x80) {
            b_.push_back(std::byte(uint8_t(v) | 0x80));
            v >>= 7;
        }
        b_.push_back(std::byte(uint8_t(v)));
    }
    void bytes(const void* p, size_t n) {
        var(n);
        raw(p, n);
    }
    void raw(const void* p, size_t n) {
        size_t at = b_.size();
        b_.resize(at + n);
        if (n) std::memcpy(b_.data() + at, p, n);
    }
    void str(std::string_view s) { bytes(s.data(), s.size()); }
    // Reserves a u32 to fill in later, e.g. a frame length.
    size_t mark_u32() {
        size_t at = b_.size();
        u32(0);
        return at;
    }
    void patch_u32(size_t at, uint32_t v) { std::memcpy(b_.data() + at, &v, 4); }

private:
    std::vector<std::byte> b_;
};

// Reader over a byte range; any read past the end sets failed() and returns zeros.
class Reader {
public:
    Reader(const std::byte* p, size_t n) : p_(p), end_(p + n) {}
    explicit Reader(std::span<const std::byte> v) : Reader(v.data(), v.size()) {}

    bool failed() const { return failed_; }
    size_t left() const { return size_t(end_ - p_); }
    bool done() const { return p_ >= end_; }

    template <class T> T get() {
        T v{};
        if (left() < sizeof(T)) {
            failed_ = true;
            p_ = end_;
            return v;
        }
        std::memcpy(&v, p_, sizeof(T));
        p_ += sizeof(T);
        return v;
    }
    uint8_t u8() { return get<uint8_t>(); }
    uint16_t u16() { return get<uint16_t>(); }
    uint32_t u32() { return get<uint32_t>(); }
    uint64_t u64() { return get<uint64_t>(); }
    Id id() { return Id(get<uint64_t>()); }
    uint64_t var() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (done()) {
                failed_ = true;
                return 0;
            }
            uint8_t b = uint8_t(*p_++);
            v |= uint64_t(b & 0x7F) << shift;
            if (!(b & 0x80)) return v;
        }
        failed_ = true;
        return 0;
    }
    // A length-prefixed byte run, valid while the underlying buffer lives.
    std::pair<const std::byte*, size_t> bytes() {
        uint64_t n = var();
        if (n > left()) {
            failed_ = true;
            p_ = end_;
            return {nullptr, 0};
        }
        const std::byte* at = p_;
        p_ += n;
        return {at, size_t(n)};
    }
    std::string str() {
        auto [p, n] = bytes();
        return std::string(reinterpret_cast<const char*>(p), n);
    }
    const std::byte* raw(size_t n) {
        if (n > left()) {
            failed_ = true;
            p_ = end_;
            return nullptr;
        }
        const std::byte* at = p_;
        p_ += n;
        return at;
    }

private:
    const std::byte* p_;
    const std::byte* end_;
    bool failed_ = false;
};

} // namespace dv
