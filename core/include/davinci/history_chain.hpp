#pragma once

#include <optional>
#include <span>
#include <string>

#include "davinci/bytes.hpp"

namespace dv::history_chain {

constexpr uint32_t kMagic = 0x48535644;

struct Entry {
    Hash128 previous;
    Id from;
    uint64_t call = 0;
    uint8_t kind = 0;
    std::string text;
    uint64_t basis = 0;
    uint32_t slot = 0, index = 0;
    uint8_t talking = 0;
};

inline std::vector<std::byte> encode(const Entry& entry) {
    Writer out;
    out.u32(kMagic);
    out.put(entry.previous);
    out.id(entry.from);
    out.u64(entry.call);
    out.u8(entry.kind);
    out.str(entry.text);
    out.u64(entry.basis);
    out.u32(entry.slot);
    out.u32(entry.index);
    out.u8(entry.talking);
    return out.buf();
}

inline bool is_chain(std::span<const std::byte> bytes) {
    return bytes.size() >= sizeof(uint32_t) && Reader(bytes).u32() == kMagic;
}

inline std::optional<Entry> decode(std::span<const std::byte> bytes) {
    if (!is_chain(bytes)) return {};
    Reader in(bytes);
    in.u32();
    Entry entry;
    entry.previous = in.get<Hash128>();
    entry.from = in.id();
    entry.call = in.u64();
    entry.kind = in.u8();
    const auto [text, size] = in.bytes();
    if (in.failed()) return {};
    if (size) entry.text.assign(reinterpret_cast<const char*>(text), size);
    entry.basis = in.u64();
    entry.slot = in.u32();
    entry.index = in.u32();
    entry.talking = in.u8();
    if (in.failed() || !in.done()) return {};
    return entry;
}

} // namespace dv::history_chain
