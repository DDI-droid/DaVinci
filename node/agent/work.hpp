#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace dv::agents::work {

// A quotation is supported only when each of its sentences appears in one person's line, in order.
bool stands(std::string_view quote, std::span<const std::string> lines);

struct Stand {
    uint64_t version = 0, person_lines = 0;
    bool finished = false;
    bool operator==(const Stand&) const = default;
};

enum class LookUse { Ignore, FirstQuestion, Fresh };
LookUse look_use(Stand began, Stand now, bool was_open);

} // namespace dv::agents::work
