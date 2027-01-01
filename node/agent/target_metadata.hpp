#pragma once
#include <cstdint>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/lib/tree_systems.hpp"

namespace dv::code_process {

inline constexpr uint32_t kTargetMetadata = 0x544d5644;

struct TargetMetadata {
    uint32_t revision = 0, pending = 0;
    uint64_t behavior = 0;
    uint16_t agent = 0;
    std::vector<std::byte> observer;
};

inline bool target_metadata(const tree_systems::Listed& system, TargetMetadata& state, size_t& prefix) {
    Reader in(system.native);
    in.str();
    for (size_t i = 0; i < system.libraries.size(); ++i) in.bytes();
    if (in.failed()) return false;
    prefix = system.native.size() - in.left();
    if (in.done()) return true;
    if (in.u32() != kTargetMetadata) return false;
    state.revision = in.u32();
    state.pending = in.u32();
    state.behavior = in.u64();
    state.agent = in.u16();
    const auto [bytes, size] = in.bytes();
    if (size) state.observer.assign(bytes, bytes + size);
    return !in.failed() && in.done();
}

inline bool set_target_metadata(tree_systems::Listed& system, const TargetMetadata& state) {
    TargetMetadata previous;
    size_t prefix = 0;
    if (!target_metadata(system, previous, prefix)) return false;
    Writer out;
    out.raw(system.native.data(), prefix);
    out.u32(kTargetMetadata);
    out.u32(state.revision);
    out.u32(state.pending);
    out.u64(state.behavior);
    out.u16(state.agent);
    out.bytes(state.observer.data(), state.observer.size());
    system.native = std::move(out.buf());
    return true;
}

} // namespace dv::code_process
