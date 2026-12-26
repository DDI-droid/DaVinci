#include "compiler/code.hpp"

namespace dv::compiler {

std::vector<std::byte> encode(const Code&) { return {}; }
bool decode(std::span<const std::byte>, Code&) { return false; }

} // namespace dv::compiler
