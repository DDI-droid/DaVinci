#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <exception>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "code.hpp"
#include "davinci/framework.hpp"

namespace dv::ipad_code {

namespace {

using bulk::F32;
using bulk::I32;

// Many times what 10,000 bodies need, and well under 0.1 s and 32 MB.
constexpr bulk::Limits kMostPairs{.pairs = 1 << 21, .tests = 1 << 24};

// When code may make a call: at its top level, which only says what it brings, in its turns, or at any time.
enum class When : uint8_t { Loading, Turn, Always };

template <class T> inline constexpr bool kSpan = false;
template <class T> inline constexpr bool kSpan<std::span<T>> = true;

// How compiled code passes a type: numbers as they are, a text or a span as its address and length, a column as the address of its description.
template <class T> constexpr const char* letters() {
    if constexpr (std::is_void_v<T>) return "";
    else if constexpr (std::is_same_v<T, float>) return "f";
    else if constexpr (std::is_same_v<T, double>) return "F";
    else if constexpr (std::is_same_v<T, Id> || std::is_same_v<T, uint64_t>) return "I";
    else if constexpr (std::is_same_v<T, std::string_view> || kSpan<T>) return "ii";
    else return "i";
}

struct Passed {
    const Room& room;
    const uint64_t* next;

    template <class T> T take() {
        if constexpr (std::is_same_v<T, float>) {
            return std::bit_cast<float>(uint32_t(*next++));
        } else if constexpr (std::is_same_v<T, double>) {
            return std::bit_cast<double>(*next++);
        } else if constexpr (std::is_same_v<T, std::string_view>) {
            const auto text = take<std::span<const char>>();
            return {text.data(), text.size()};
        } else if constexpr (kSpan<T>) {
            const uint32_t address = take<uint32_t>(), n = take<uint32_t>();
            return T(room.memory().at<typename T::element_type>(address, n), n);
        } else if constexpr (std::is_same_v<T, F32>) {
            const auto [address, n, stride] = *room.memory().at<const std::array<uint32_t, 3>>(take<uint32_t>());
            if (n > 1 && !stride) throw Stop{"a bulk operation was given a column with a stride of 0"};
            return {room.memory().at<float>(address, n ? size_t(n - 1) * stride + 1 : 0), n, stride};
        } else if constexpr (std::is_same_v<T, I32>) {
            const auto [address, n] = *room.memory().at<const std::array<uint32_t, 2>>(take<uint32_t>());
            return {room.memory().at<int32_t>(address, n), n};
        } else {
            return static_cast<T>(*next++);
        }
    }
};

template <class T> uint64_t given_as(T value) {
    if constexpr (std::is_same_v<T, float>) return std::bit_cast<uint32_t>(value);
    else if constexpr (std::is_same_v<T, double>) return std::bit_cast<uint64_t>(value);
    else if constexpr (std::is_same_v<T, Id>) return value.v;
    else return uint64_t(value);
}

template <When when, class R, class... A, class F>
bool answer(std::type_identity<R(A...)>, Code& code, dv_wasm_caller* caller, const uint64_t* taken, uint64_t* given, F&& call) {
    code.room.enter(caller);
    try {
        if (when == When::Turn && !code.loaded) throw Stop{"its top level reads or changes the board, which only its systems and observers can"};
        if (when == When::Loading && code.loaded) throw Stop{"it added a component, a system or an observer in a turn, and they belong at its top level"};
        [[maybe_unused]] Passed passed{code.room, taken};
        const std::tuple<A...> args{passed.take<A>()...};
        if constexpr (std::is_void_v<R>) std::apply(call, args);
        else *given = given_as<R>(std::apply(call, args));
        return true;
    } catch (const Stop& stop) {
        code.why = stop.why;
    } catch (const std::exception& error) {
        code.why = error.what();
    }
    return false;
}

// A call that works on the code that makes it.
template <auto Call, When when> struct OnCode;
template <class R, class... A, R (*Call)(Code&, A...), When when> struct OnCode<Call, when> {
    static std::string takes() { return (std::string() + ... + letters<A>()); }
    static const char* gives() { return letters<R>(); }
    static bool run(void* app, dv_wasm_caller* caller, const uint64_t* taken, uint64_t* given) {
        Code& code = *static_cast<Code*>(app);
        return answer<when>(std::type_identity<R(A...)>{}, code, caller, taken, given, [&](A... args) -> R { return Call(code, args...); });
    }
};

// A call that only needs what it is passed.
template <auto Call> struct OnColumns;
template <class R, class... A, R (*Call)(A...)> struct OnColumns<Call> {
    static std::string takes() { return (std::string() + ... + letters<A>()); }
    static const char* gives() { return letters<R>(); }
    static bool run(void* app, dv_wasm_caller* caller, const uint64_t* taken, uint64_t* given) {
        return answer<When::Turn>(std::type_identity<R(A...)>{}, *static_cast<Code*>(app), caller, taken, given, Call);
    }
};

template <class Bound> dv_wasm_call offer(const char* name) {
    static const std::string takes = Bound::takes();
    return {name, takes.c_str(), Bound::gives(), &Bound::run};
}

void type(Code& c, std::string_view name, uint32_t size, uint32_t align, uint32_t flags, uint32_t storage) {
    c.described = {};
    c.described.name = name;
    c.described.size = size;
    c.described.align = align;
    c.described.flags = flags;
    c.described.storage = Storage(storage);
}

void field(Code& c, std::string_view name, uint32_t offset, uint32_t size, uint32_t count, uint32_t kind, uint32_t delivery) {
    c.described.fields.push_back({std::string(name), offset, size, count, Scalar(kind), Delivery(delivery)});
}

uint32_t type_done(Code& c, uint32_t value) {
    if (value) {
        const auto* bytes = c.room.memory().at<const std::byte>(value, c.described.size);
        c.described.defaults.assign(bytes, bytes + c.described.size);
    }
    // An agent's, which the board tells from its own by their source; the source itself stays with the author.
    c.described.source = "compiled into " + c.name;
    const auto known = std::ranges::find(c.components, c.described.name, &TypeDesc::name);
    const uint32_t number = uint32_t(known - c.components.begin());
    if (known == c.components.end()) c.components.push_back(std::move(c.described));
    return number;
}

void system(Code& c, std::string_view name, uint32_t run, bool once, double seconds) {
    c.entries.push_back({std::string(name), run, 0, {once, seconds}, {}});
}

void on(Code& c, std::string_view name, uint32_t type, uint32_t hear, uint32_t fn, uint32_t event) {
    if (type >= c.components.size()) throw Stop{"it hears an event that it didn't describe"};
    c.room.memory().at<std::byte>(event, c.components[type].size);
    c.entries.push_back({std::string(name), fn, hear, {}, type, event});
}

std::vector<TypeId> types_of(const Code& c, std::span<const uint32_t> numbers) {
    std::vector<TypeId> out;
    for (const uint32_t number : numbers) out.push_back(c.type(number));
    return out;
}

uint32_t query(Code& c, std::span<const uint32_t> types, uint32_t written, std::span<const uint32_t> without, bool whole_tables) {
    c.loops.emplace_back(c.world, types_of(c, types), written, types_of(c, without), whole_tables);
    return uint32_t(c.loops.size() - 1);
}

uint32_t next(Code& c, uint32_t loop, uint32_t found, uint32_t words) {
    if (loop >= c.loops.size()) throw Stop{"it went on with a query's loop that had ended"};
    const uint32_t n = c.loops[loop].next(c.copies, c.room);
    if (!n) {
        c.loops.erase(c.loops.begin() + loop, c.loops.end());
        return 0;
    }
    const std::vector<uint32_t>& where = c.loops[loop].found();
    if (where.size() != words) throw Stop{"a query's loop has no place for what it found"};
    std::ranges::copy(where, c.room.memory().at<uint32_t>(found, words));
    return n;
}

uint32_t count(Code& c, std::span<const uint32_t> types, std::span<const uint32_t> without) {
    return uint32_t(Loop(c.world, types_of(c, types), 0, types_of(c, without), false).count());
}

uint32_t value(Code& c, Id id, uint32_t type, bool write) {
    const TypeId t = c.type(type);
    const std::optional<Loc> at = row_of(c.world.store(), id, t);
    return at ? c.copies.values(t, at->table, at->row, 1, write) : 0;
}

void missing(Code& c, uint32_t type) { throw Stop{"write: the entity has no " + std::string(c.world.store().type(c.type(type)).name.view())}; }

bool has(Code& c, Id id, uint32_t type) { return c.world.store().has(id, c.type(type)); }

bool set(Code& c, Id id, uint32_t type, uint32_t value) {
    const TypeId t = c.type(type);
    const uint32_t size = c.world.store().meta[t].size;
    const Memory memory = c.room.memory();
    const std::byte* bytes = value ? memory.at<const std::byte>(value, size) : nullptr;
    const std::optional<Loc> at = row_of(c.world.store(), id, t);
    const uint32_t copy = bytes && at && !c.world.removed_in_turn(id, t) ? c.copies.to_overwrite(t, *at) : 0;
    if (!copy) return c.world.set_raw(id, t, bytes);
    std::memmove(memory.at<std::byte>(copy, size), bytes, size);
    return true;
}

// Starts from the code's own defaults, as the board's type may have none.
bool add(Code& c, Id id, uint32_t type) {
    const TypeId t = c.type(type);
    const std::vector<std::byte>& start = c.components[type].defaults;
    return c.world.add_raw(id, t, start.empty() ? nullptr : start.data());
}

bool remove(Code& c, Id id, uint32_t type) { return c.world.remove_raw(id, c.type(type)); }

bool send(Code& c, Id id, uint32_t type, uint32_t event) {
    const TypeId t = c.type(type);
    const uint32_t size = c.world.store().meta[t].size;
    return c.world.send_raw(id, t, c.room.memory().at<const std::byte>(event, size), size);
}

Id create(Code& c, Id parent) { return c.world.create(parent); }
Id copy(Code& c, Id id, Id parent) { return c.world.copy(id, parent); }
Id twin(Code& c, Id id) { return c.world.copy(id); }
bool destroy(Code& c, Id id) { return c.world.destroy(id); }
bool alive(Code& c, Id id) { return c.world.alive(id); }
Id parent(Code& c, Id id) { return c.world.parent(id); }
bool set_parent(Code& c, Id id, Id parent) { return c.world.set_parent(id, parent); }

uint32_t kids(Code& c, Id id, uint32_t n) {
    std::vector<Id> ids;
    for (const Id kid : c.world.kids(id)) ids.push_back(kid);
    const uint32_t address = c.room.take(ids.size() * sizeof(Id));
    const Memory memory = c.room.memory();
    std::ranges::copy(ids, memory.at<Id>(address, ids.size()));
    *memory.at<uint32_t>(n) = uint32_t(ids.size());
    return address;
}

uint32_t device(Code& c) { return c.world.device(); }
uint64_t step_number(Code& c) { return c.world.step_number(); }
uint64_t board_step(Code& c) { return c.world.board_step(); }
uint64_t event_step(Code& c) { return c.world.event_step(); }
double step_seconds(Code& c) { return c.world.step_seconds(); }
Id root(Code& c) { return dv::root(c.world); }
float steps_per_second(Code& c, float fallback) { return dv::steps_per_second(c.world, fallback); }
float own_steps_per_second(Code& c, float fallback) { return dv::own_steps_per_second(c.world, fallback); }

void print(Code& c, std::string_view text) { c.world.report("%s: %.*s", c.name.c_str(), int(text.size()), text.data()); }
void stop(Code&, std::string_view why) { throw Stop{std::string(why)}; }

[[noreturn]] void outside(int32_t row, size_t rows) { throw Stop{"a bulk operation was given row " + std::to_string(row) + ", outside its column of " + std::to_string(rows)}; }

// The code picks these rows itself, and they may lie in the column that is written, so each is read once and looked at as it is used.
float& at_row(const F32& column, int32_t row) {
    if (row < 0 || size_t(row) >= column.n) outside(row, column.n);
    return column[size_t(row)];
}

void gather(F32 dst, F32 src, I32 idx) {
    for (size_t i = 0, n = std::min(dst.n, idx.n); i < n; ++i) dst[i] = at_row(src, idx[i]);
}

void scatter_add(F32 dst, I32 idx, F32 src) {
    for (size_t i = 0, n = std::min(src.n, idx.n); i < n; ++i) at_row(dst, idx[i]) += src[i];
}

uint32_t select_idx(I32 out, F32 a, float lo) { return uint32_t(bulk::select_idx(out, a, lo)); }

void check_lengths(size_t n, std::initializer_list<F32> columns) {
    for (const F32& column : columns)
        if (column.n < n) throw Stop{"a bulk operation was given columns of " + std::to_string(n) + " and " + std::to_string(column.n) + " rows"};
}

uint32_t point_pairs(Code& c, F32 x, F32 y, F32 r, float cell) {
    check_lengths(x.n, {y, r.n ? r : x});
    for (auto& of_pairs : c.pairs) of_pairs.clear();
    return uint32_t(bulk::point_pairs(x, y, r, cell, c.pairs[0], c.pairs[1], kMostPairs));
}

// The grid reads its boxes again for each pairs(), when the code's memory may have moved, so it has its own copy of them.
int32_t grid(Code& c, F32 minx, F32 miny, F32 maxx, F32 maxy, float cell) {
    check_lengths(minx.n, {miny, maxx, maxy});
    Code::Grid& made = *c.grids.emplace_back(std::make_unique<Code::Grid>());
    const auto own = [&](size_t side, F32 column) {
        made.sides[side].resize(minx.n);
        const F32 kept{made.sides[side].data(), minx.n};
        bulk::copy(kept, column);
        return kept;
    };
    made.grid.build(own(0, minx), own(1, miny), own(2, maxx), own(3, maxy), cell, kMostPairs);
    return int32_t(c.grids.size());
}

uint32_t grid_pairs(Code& c, int32_t grid, F32 x, F32 y, F32 r) {
    if (grid < 1 || size_t(grid) > c.grids.size()) throw Stop{"it used a grid after the turn that built it"};
    check_lengths(x.n, {y, r.n ? r : x});
    for (auto& of_pairs : c.pairs) of_pairs.clear();
    return uint32_t(c.grids[size_t(grid) - 1]->grid.pairs(x, y, r, c.pairs[0], c.pairs[1], kMostPairs));
}

void take_pairs(Code& c, std::span<int32_t> a, std::span<int32_t> b) {
    if (a.size() != c.pairs[0].size() || b.size() != c.pairs[1].size()) throw Stop{"it took pairs that nothing found"};
    std::ranges::copy(c.pairs[0], a.begin());
    std::ranges::copy(c.pairs[1], b.begin());
}

} // namespace

std::span<const dv_wasm_call> calls() {
#define DV_OFFER_AT(when, call) offer<OnCode<&call, When::when>>(#call)
#define DV_OFFER(call) DV_OFFER_AT(Turn, call)
#define DV_OFFER_BULK(name, call) offer<OnColumns<&call>>("bulk_" #name)
    static const dv_wasm_call offered[] = {
        DV_OFFER_AT(Loading, type), DV_OFFER_AT(Loading, field), DV_OFFER_AT(Loading, type_done), DV_OFFER_AT(Loading, system), DV_OFFER_AT(Loading, on),
        DV_OFFER(query), DV_OFFER(next), DV_OFFER(count),
        DV_OFFER(value), DV_OFFER(missing), DV_OFFER(has), DV_OFFER(set), DV_OFFER(add), DV_OFFER(remove), DV_OFFER(send),
        DV_OFFER(create), DV_OFFER(copy), DV_OFFER(twin), DV_OFFER(destroy), DV_OFFER(alive), DV_OFFER(parent), DV_OFFER(set_parent), DV_OFFER(kids),
        DV_OFFER(device), DV_OFFER(step_number), DV_OFFER(board_step), DV_OFFER(event_step), DV_OFFER(step_seconds), DV_OFFER(root), DV_OFFER(steps_per_second), DV_OFFER(own_steps_per_second),
        DV_OFFER_AT(Always, print), DV_OFFER_AT(Always, stop),
        DV_OFFER_BULK(add, bulk::add), DV_OFFER_BULK(sub, bulk::sub), DV_OFFER_BULK(mul, bulk::mul), DV_OFFER_BULK(div, bulk::div),
        DV_OFFER_BULK(add_s, bulk::add_s), DV_OFFER_BULK(scale, bulk::scale), DV_OFFER_BULK(axpy, bulk::axpy), DV_OFFER_BULK(clamp, bulk::clamp),
        DV_OFFER_BULK(sqrt, bulk::sqrt), DV_OFFER_BULK(copy, bulk::copy), DV_OFFER_BULK(fill, bulk::fill), DV_OFFER_BULK(sum, bulk::sum),
        DV_OFFER_BULK(gather, gather), DV_OFFER_BULK(scatter_add, scatter_add), DV_OFFER_BULK(select_lt0, bulk::select_lt0), DV_OFFER_BULK(select_idx, select_idx),
        DV_OFFER(point_pairs), DV_OFFER(grid), DV_OFFER(grid_pairs), DV_OFFER(take_pairs),
    };
#undef DV_OFFER
#undef DV_OFFER_AT
#undef DV_OFFER_BULK
    return offered;
}

} // namespace dv::ipad_code
