#include "davinci/lib/surface_stream.hpp"

namespace dv::surface {

uint32_t square_count(uint32_t, uint32_t) { return 0; }

Area square_area(uint32_t, uint32_t, uint32_t) { return {}; }

void pack(const uint8_t*, size_t, uint32_t, uint32_t, std::vector<std::byte>&) {}

bool unpack(std::span<const std::byte>, uint32_t, uint32_t, uint8_t*, size_t) { return false; }

std::vector<std::byte> write_squares(const Head&, std::span<const Square>) { return {}; }

std::vector<std::byte> write_video(const Head&, const Video&) { return {}; }

std::optional<Record> read(std::span<const std::byte>) { return std::nullopt; }

bool Place::take(const Record&) { return false; }

} // namespace dv::surface
