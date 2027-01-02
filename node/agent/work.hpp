#pragma once

#include <span>
#include <string>
#include <string_view>

namespace dv::agents::work {

// A quotation is supported only when each of its sentences appears in one person's line, in order.
bool stands(std::string_view quote, std::span<const std::string> lines);

} // namespace dv::agents::work
