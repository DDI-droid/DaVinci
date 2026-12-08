#pragma once
#include <cstddef>
#include <string>
#include <type_traits>

#include "davinci/base.hpp"

namespace dv {

enum class Scalar : uint8_t { Bytes, F32, F64, I8, I16, I32, I64, U8, U16, U32, U64, Bool, Id, Hash128 };

struct FieldSink {
    virtual void field(const std::string& name, uint32_t offset, uint32_t size, Scalar kind, uint32_t count) = 0;
    virtual ~FieldSink() = default;
};

// Specialized by DV_FIELDS / DV_TAG. Types without it register as one opaque byte field.
template <class T> struct Reflect;

// Specialized by DV_DELIVERY: how a type's payload fields reach iPads, by field name.
template <class T> struct Deliveries {
    static int of(const std::string&) { return -1; }
};

template <class T, class = void> struct HasReflect : std::false_type {};
template <class T> struct HasReflect<T, std::void_t<decltype(Reflect<T>::name)>> : std::true_type {};

namespace detail {

// Integers classify by size and signedness so every platform agrees; plain char is always I8.
template <class F> constexpr Scalar scalar_of() {
    if constexpr (std::is_same_v<F, float>) return Scalar::F32;
    else if constexpr (std::is_same_v<F, double>) return Scalar::F64;
    else if constexpr (std::is_same_v<F, bool>) return Scalar::Bool;
    else if constexpr (std::is_same_v<F, char>) return Scalar::I8;
    else if constexpr (std::is_same_v<F, Id>) return Scalar::Id;
    else if constexpr (std::is_same_v<F, Hash128>) return Scalar::Hash128;
    else if constexpr (std::is_enum_v<F>) return scalar_of<std::underlying_type_t<F>>();
    else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>)
        return sizeof(F) == 1 ? Scalar::I8 : sizeof(F) == 2 ? Scalar::I16 : sizeof(F) == 4 ? Scalar::I32 : Scalar::I64;
    else if constexpr (std::is_integral_v<F>)
        return sizeof(F) == 1 ? Scalar::U8 : sizeof(F) == 2 ? Scalar::U16 : sizeof(F) == 4 ? Scalar::U32 : Scalar::U64;
    else return Scalar::Bytes;
}

template <class M> void emit(FieldSink& s, const std::string& prefix, const char* name, uint32_t offset);

template <class V, class E, int N> void emit_vec(FieldSink& s, const std::string& full, uint32_t offset) {
    static const char* names[4] = {"x", "y", "z", "w"};
    for (int i = 0; i < N; ++i) emit<E>(s, full + ".", names[i], offset + uint32_t(i * sizeof(E)));
}

template <class M> void emit(FieldSink& s, const std::string& prefix, const char* name, uint32_t offset) {
    std::string full = prefix + name;
    if constexpr (std::is_array_v<M>) {
        using E = std::remove_all_extents_t<M>;
        constexpr uint32_t n = uint32_t(sizeof(M) / sizeof(E));
        if constexpr (scalar_of<E>() != Scalar::Bytes) s.field(full, offset, sizeof(E), scalar_of<E>(), n);
        else s.field(full, offset, sizeof(M), Scalar::Bytes, 1);
    } else if constexpr (scalar_of<M>() != Scalar::Bytes) {
        s.field(full, offset, sizeof(M), scalar_of<M>(), 1);
    } else if constexpr (std::is_same_v<M, Vec2T<float>> || std::is_same_v<M, Vec2T<double>>) {
        emit_vec<M, decltype(M::x), 2>(s, full, offset);
    } else if constexpr (std::is_same_v<M, Vec3T<float>> || std::is_same_v<M, Vec3T<double>>) {
        emit_vec<M, decltype(M::x), 3>(s, full, offset);
    } else if constexpr (std::is_same_v<M, Vec4T<float>> || std::is_same_v<M, Vec4T<double>> || std::is_same_v<M, Quat>) {
        emit_vec<M, decltype(M::x), 4>(s, full, offset);
    } else if constexpr (HasReflect<M>::value) {
        Reflect<M>::fields(s, full + ".", offset);
    } else {
        s.field(full, offset, sizeof(M), Scalar::Bytes, 1);
    }
}

} // namespace detail
} // namespace dv

#define DV_PP_CAT_(a, b) a##b
#define DV_PP_CAT(a, b) DV_PP_CAT_(a, b)
#define DV_PP_NARGS_(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _13, _14, _15, _16, _17, _18, _19, _20, _21, _22, \
                     _23, _24, _25, _26, _27, _28, _29, _30, _31, _32, N, ...)                                               \
    N
#define DV_PP_NARGS(...) \
    DV_PP_NARGS_(__VA_ARGS__, 32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1)
#define DV_FE_1(m, x) m(x)
#define DV_FE_2(m, x, ...) m(x) DV_FE_1(m, __VA_ARGS__)
#define DV_FE_3(m, x, ...) m(x) DV_FE_2(m, __VA_ARGS__)
#define DV_FE_4(m, x, ...) m(x) DV_FE_3(m, __VA_ARGS__)
#define DV_FE_5(m, x, ...) m(x) DV_FE_4(m, __VA_ARGS__)
#define DV_FE_6(m, x, ...) m(x) DV_FE_5(m, __VA_ARGS__)
#define DV_FE_7(m, x, ...) m(x) DV_FE_6(m, __VA_ARGS__)
#define DV_FE_8(m, x, ...) m(x) DV_FE_7(m, __VA_ARGS__)
#define DV_FE_9(m, x, ...) m(x) DV_FE_8(m, __VA_ARGS__)
#define DV_FE_10(m, x, ...) m(x) DV_FE_9(m, __VA_ARGS__)
#define DV_FE_11(m, x, ...) m(x) DV_FE_10(m, __VA_ARGS__)
#define DV_FE_12(m, x, ...) m(x) DV_FE_11(m, __VA_ARGS__)
#define DV_FE_13(m, x, ...) m(x) DV_FE_12(m, __VA_ARGS__)
#define DV_FE_14(m, x, ...) m(x) DV_FE_13(m, __VA_ARGS__)
#define DV_FE_15(m, x, ...) m(x) DV_FE_14(m, __VA_ARGS__)
#define DV_FE_16(m, x, ...) m(x) DV_FE_15(m, __VA_ARGS__)
#define DV_FE_17(m, x, ...) m(x) DV_FE_16(m, __VA_ARGS__)
#define DV_FE_18(m, x, ...) m(x) DV_FE_17(m, __VA_ARGS__)
#define DV_FE_19(m, x, ...) m(x) DV_FE_18(m, __VA_ARGS__)
#define DV_FE_20(m, x, ...) m(x) DV_FE_19(m, __VA_ARGS__)
#define DV_FE_21(m, x, ...) m(x) DV_FE_20(m, __VA_ARGS__)
#define DV_FE_22(m, x, ...) m(x) DV_FE_21(m, __VA_ARGS__)
#define DV_FE_23(m, x, ...) m(x) DV_FE_22(m, __VA_ARGS__)
#define DV_FE_24(m, x, ...) m(x) DV_FE_23(m, __VA_ARGS__)
#define DV_FE_25(m, x, ...) m(x) DV_FE_24(m, __VA_ARGS__)
#define DV_FE_26(m, x, ...) m(x) DV_FE_25(m, __VA_ARGS__)
#define DV_FE_27(m, x, ...) m(x) DV_FE_26(m, __VA_ARGS__)
#define DV_FE_28(m, x, ...) m(x) DV_FE_27(m, __VA_ARGS__)
#define DV_FE_29(m, x, ...) m(x) DV_FE_28(m, __VA_ARGS__)
#define DV_FE_30(m, x, ...) m(x) DV_FE_29(m, __VA_ARGS__)
#define DV_FE_31(m, x, ...) m(x) DV_FE_30(m, __VA_ARGS__)
#define DV_FE_32(m, x, ...) m(x) DV_FE_31(m, __VA_ARGS__)
#define DV_PP_FOR_EACH(m, ...) DV_PP_CAT(DV_FE_, DV_PP_NARGS(__VA_ARGS__))(m, __VA_ARGS__)

#define DV_FIELD_ONE_(f) ::dv::detail::emit<decltype(Self::f)>(s, prefix, #f, base + uint32_t(offsetof(Self, f)));

// Use at global scope: DV_FIELDS(ink::Stroke, width, color)
#define DV_FIELDS(T, ...)                                                                                       \
    namespace dv {                                                                                              \
    template <> struct Reflect<T> {                                                                            \
        static constexpr const char* name = #T;                                                                \
        static constexpr bool tag = false;                                                                     \
        static void fields(::dv::FieldSink& s, const std::string& prefix, uint32_t base) {                      \
            using Self = T;                                                                                    \
            static_assert(::dv::kComponentOk<Self>, "components must be trivially copyable, standard layout"); \
            DV_PP_FOR_EACH(DV_FIELD_ONE_, __VA_ARGS__)                                                         \
        }                                                                                                      \
    };                                                                                                         \
    }

// Use at global scope: DV_DELIVERY(ink::Stroke, ::dv::Delivery::Pushed, outline)
#define DV_DELIVERY_NAME_(f) || n == #f
#define DV_DELIVERY(T, mode, ...)                                                    \
    namespace dv {                                                                   \
    template <> struct Deliveries<T> {                                               \
        static int of(const std::string& n) {                                         \
            return (false DV_PP_FOR_EACH(DV_DELIVERY_NAME_, __VA_ARGS__)) ? int(mode) : -1; \
        }                                                                            \
    };                                                                               \
    }

#define DV_FE2_2(m, a, b) m(a, b)
#define DV_FE2_4(m, a, b, ...) m(a, b) DV_FE2_2(m, __VA_ARGS__)
#define DV_FE2_6(m, a, b, ...) m(a, b) DV_FE2_4(m, __VA_ARGS__)
#define DV_FE2_8(m, a, b, ...) m(a, b) DV_FE2_6(m, __VA_ARGS__)
#define DV_FE2_10(m, a, b, ...) m(a, b) DV_FE2_8(m, __VA_ARGS__)
#define DV_FE2_12(m, a, b, ...) m(a, b) DV_FE2_10(m, __VA_ARGS__)
#define DV_PP_FOR_EACH_PAIR(m, ...) DV_PP_CAT(DV_FE2_, DV_PP_NARGS(__VA_ARGS__))(m, __VA_ARGS__)

// Use at global scope, a delivery per payload field: DV_DELIVERIES(ink::Stroke, outline, Pushed, samples, OnRequest)
#define DV_DELIVERY_PAIR_(f, mode) \
    if (n == #f) return int(::dv::Delivery::mode);
#define DV_DELIVERIES(T, ...)                                   \
    namespace dv {                                              \
    template <> struct Deliveries<T> {                          \
        static int of(const std::string& n) {                   \
            DV_PP_FOR_EACH_PAIR(DV_DELIVERY_PAIR_, __VA_ARGS__) \
            return -1;                                          \
        }                                                       \
    };                                                          \
    }

#define DV_TAG(T)                                                                     \
    namespace dv {                                                                    \
    template <> struct Reflect<T> {                                                  \
        static constexpr const char* name = #T;                                      \
        static constexpr bool tag = true;                                            \
        static void fields(::dv::FieldSink&, const std::string&, uint32_t) {}        \
    };                                                                               \
    }
