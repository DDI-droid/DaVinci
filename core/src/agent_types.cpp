#include "davinci/agent_types.hpp"

#include <bit>

namespace dv {

namespace {

// What agent code may ask of a type it registers: everything but marks only the store sets.
constexpr uint32_t kAgentTypeFlags = kTypeTag | kTypeNoSync | kTypeNoSave | kTypeNoCopy;
constexpr uint32_t kMostAlign = 4096;
constexpr size_t kMostNameChars = 256;

// A layout the store can hold: named, aligned, every field inside it, marked only as agent code may mark it.
bool sound(const TypeDesc& d) {
    if (d.name.empty() || d.name.size() > kMostNameChars) return false;
    if (!std::has_single_bit(d.align) || d.align > kMostAlign || d.size % d.align) return false;
    if ((d.flags & ~kAgentTypeFlags) || uint8_t(d.storage) > uint8_t(Storage::Sparse)) return false;
    if (!d.defaults.empty() && d.defaults.size() != d.size) return false;
    for (const FieldDesc& f : d.fields) {
        if (uint8_t(f.kind) > uint8_t(Scalar::Hash128) || uint8_t(f.delivery) > uint8_t(Delivery::OnRequest)) return false;
        if (uint64_t(f.offset) + uint64_t(f.size) * f.count > d.size) return false;
    }
    return true;
}

} // namespace

// The board's own types keep the layout they were built with; agent code's types carry their source.
TypeId register_agent_type(World& board, const TypeDesc& d) {
    if (!sound(d)) {
        board.report("type %s is not bound: the board can't hold its layout", d.name.c_str());
        return kNoType;
    }
    const Store& s = board.store();
    TypeId t = s.find_type(d.name);
    if (t != kNoType && s.type(t).layout_hash == layout_hash(d)) return t;
    if (t != kNoType && s.type(t).source.view().empty()) {
        board.report("type %s is not bound: DaVinci has one of that name with another layout", d.name.c_str());
        return kNoType;
    }
    return board.component(d);
}

} // namespace dv
