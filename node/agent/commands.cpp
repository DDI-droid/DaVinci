#include "agent/commands.hpp"

namespace dv::board_process {

std::vector<std::byte> CommandBuffer::take() {
    std::vector<std::byte> out = std::move(w_.buf());
    w_.clear();
    count_ = 0;
    return out;
}

CommandApplier::Result CommandApplier::apply(std::span<const std::byte> commands) const {
    Result r;
    Reader in(commands.data(), commands.size());
    while (!in.done()) {
        uint16_t kind = in.u16();
        uint32_t size = in.u32();
        const std::byte* body = in.raw(size);
        if (in.failed()) {
            r.error = "command " + std::to_string(r.applied + 1) + " is cut short";
            return r;
        }
        auto h = handlers_.find(kind);
        if (h == handlers_.end()) {
            r.error = "command " + std::to_string(r.applied + 1) + " has unknown kind " + std::to_string(kind);
            return r;
        }
        Reader b(body, size);
        Action act = h->second(b);
        // Every byte read and none left over before anything changes.
        if (!act || b.failed() || !b.done()) {
            r.error = "command " + std::to_string(r.applied + 1) + " of kind " + std::to_string(kind) + " is malformed";
            return r;
        }
        act();
        ++r.applied;
    }
    return r;
}

} // namespace dv::board_process
