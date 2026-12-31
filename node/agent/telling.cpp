#include "agent/telling.hpp"

#include "davinci/framework.hpp"

namespace dv::code_process {

namespace {
// How much waits for one notice.
constexpr size_t kMostText = 4096;
} // namespace

void Telling::say(uint16_t agent, const std::string& who, const std::string& text) {
    if (on_say) on_say(who, text);
    Waiting& next = waiting_[{agent, who}];
    ++next.said;
    if (!next.text.empty() && next.text.size() + text.size() > kMostText) ++next.left_out;
    else if (!text.empty()) next.text += text + (text.ends_with('\n') ? "" : "\n");
}

void Telling::tell() {
    const uint64_t now = w_.step_number();
    std::erase_if(waiting_, [&](auto& one) {
        auto& [by, next] = one;
        if (now < next.from_step) return false;
        if (!next.said) return true;
        const std::string more = next.left_out ? "and " + std::to_string(next.left_out) + " more\n" : "";
        host_.tell(by.first, by.second + (next.text.empty() ? "" : ": " + next.text + more));
        next = {.from_step = now + uint64_t(steps_per_second(w_))};
        return false;
    });
}

} // namespace dv::code_process
