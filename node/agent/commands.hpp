#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/base.hpp"
#include "davinci/bytes.hpp"

namespace dv::board_process {

// What agent code did that only the main process may apply, in order, answered at a turn's end (as Bevy's Commands).
class CommandBuffer {
public:
    // One command: its kind, then the bytes `body` writes.
    template <class F> void add(uint16_t kind, F&& body) {
        w_.u16(kind);
        size_t at = w_.mark_u32();
        size_t start = w_.size();
        body(w_);
        DV_CHECK(w_.size() - start <= UINT32_MAX, "agent: a command's body is past 4 GB");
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
    // What applying one command does, made only after its whole body has been read.
    using Action = std::function<void()>;
    // Reads the command's body and returns its action; an empty one when the body is malformed. Changes nothing itself.
    using Handler = std::function<Action(Reader& body)>;
    void on(uint16_t kind, Handler h) { handlers_[kind] = std::move(h); }

    struct Result {
        size_t applied = 0;
        std::string error;
    };
    Result apply(std::span<const std::byte> commands) const;

private:
    std::unordered_map<uint16_t, Handler> handlers_;
};

} // namespace dv::board_process
