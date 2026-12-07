#pragma once
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(__GNUC__) || defined(__clang__)
#define DV_LIKELY(x) __builtin_expect(!!(x), 1)
#define DV_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define DV_INLINE inline __attribute__((always_inline))
#define DV_NOINLINE __attribute__((noinline))
#else
#define DV_LIKELY(x) (x)
#define DV_UNLIKELY(x) (x)
#define DV_INLINE inline
#define DV_NOINLINE
#endif

namespace dv {

[[noreturn]] void fatal(const char* fmt, ...);

#define DV_CHECK(cond, ...) \
    do { if (DV_UNLIKELY(!(cond))) ::dv::fatal(__VA_ARGS__); } while (0)

// 16-bit device number (the node is 0) and a 48-bit counter on that device; never reused.
struct Id {
    uint64_t v = 0;
    static constexpr int kCounterBits = 48;
    static constexpr uint64_t kCounterMask = (uint64_t(1) << kCounterBits) - 1;
    constexpr Id() = default;
    constexpr explicit Id(uint64_t raw) : v(raw) {}
    constexpr Id(uint16_t device, uint64_t counter) : v((uint64_t(device) << kCounterBits) | (counter & kCounterMask)) {}
    constexpr uint16_t device() const { return uint16_t(v >> kCounterBits); }
    constexpr uint64_t counter() const { return v & kCounterMask; }
    constexpr explicit operator bool() const { return v != 0; }
    constexpr bool operator==(const Id&) const = default;
    constexpr auto operator<=>(const Id&) const = default;
};

struct IdHash { size_t operator()(Id id) const { uint64_t x = id.v * 0x9E3779B97F4A7C15ull; return size_t(x ^ (x >> 32)); } };

using TypeId = uint32_t;
constexpr TypeId kNoType = 0xFFFFFFFFu;

// The device a world belongs to, before it is resolved to a number.
constexpr uint16_t kLocalDevice = 0xFFFF;

// Author of a change: a device, and on that device a code author (library or an agent).
struct Author {
    uint16_t device = kLocalDevice;
    uint16_t agent = 0;
    constexpr bool operator==(const Author&) const = default;
};

struct Hash128 {
    uint64_t lo = 0, hi = 0;
    constexpr bool operator==(const Hash128&) const = default;
    constexpr explicit operator bool() const { return lo | hi; }
};

template <class T> struct Vec2T { T x{}, y{}; };
template <class T> struct Vec3T { T x{}, y{}, z{}; };
template <class T> struct Vec4T { T x{}, y{}, z{}, w{}; };
using Vec2 = Vec2T<float>;
using Vec3 = Vec3T<float>;
using Vec4 = Vec4T<float>;
using Vec2d = Vec2T<double>;
using Vec3d = Vec3T<double>;
struct Quat { float x = 0, y = 0, z = 0, w = 1; };

template <class T> constexpr bool kComponentOk = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

constexpr size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

} // namespace dv
