#include "squares.hpp"

namespace dv::stream {

void Squares::reset(uint32_t count) { squares_.assign(count, {}); }
void Squares::lose() {}
void Squares::lose(std::span<const uint32_t>) {}
void Squares::changed(uint32_t, uint64_t) {}
void Squares::sent_exactly(uint32_t) {}
void Squares::sent_as_video(std::span<const uint32_t>) {}
bool Squares::keeps_changing(uint32_t, uint64_t, const SwitchRule&) const { return false; }
bool Squares::as_video(std::span<const uint32_t>, uint64_t, const SwitchRule&) const { return false; }
std::vector<uint32_t> Squares::owed() const { return {}; }
std::vector<uint32_t> Squares::due(uint64_t, const SwitchRule&) const { return {}; }

} // namespace dv::stream
