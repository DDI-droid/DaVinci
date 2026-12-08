#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/bytes.hpp"

namespace dv::agent {

// What agent code did that only the main process may apply, in order, answered at a turn's end (as Bevy's Commands).
class CommandBuffer {
public:
    // One command: its kind, then the bytes `body` writes.
    template <class F> void add(uint16_t kind, F&& body) {
        w_.u16(kind);
        size_t at = w_.mark_u32();
        size_t start = w_.size();
        body(w_);
        w_.patch_u32(at, uint32_t(w_.size() - start));
        ++count_;
    }
    size_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    // The commands so far, leaving the buffer empty.
    std::vector<std::byte> take();

private:
    Writer w_;
    size_t count_ = 0;
};

// Applies commands in order, each by its kind's handler. One it cannot read stops the rest, which may depend on it.
class CommandApplier {
public:
    // Reads the command's body and applies it; false when the body is malformed.
    using Handler = std::function<bool(Reader& body)>;
    void on(uint16_t kind, Handler h) { handlers_[kind] = std::move(h); }

    struct Result {
        size_t applied = 0;
        std::string error;
    };
    Result apply(std::span<const std::byte> commands) const;

private:
    std::unordered_map<uint16_t, Handler> handlers_;
};

} // namespace dv::agent
