#include "agent/model.hpp"

#include <algorithm>
#include <utility>

#include "davinci/bytes.hpp"

namespace dv::agents {

std::vector<std::byte> encode_script(const ModelScript& script) {
    Writer out;
    out.u32(0x4d535644);
    out.u8(script.late_after_cancel);
    out.u32(uint32_t(script.calls.size()));
    for (const auto& call : script.calls) {
        out.u32(uint32_t(call.size()));
        for (const auto& piece : call) {
            out.u32(piece.delay_ms);
            out.u8(uint8_t(piece.kind));
            out.id(piece.target);
            out.str(piece.text);
            out.u64(piece.gate);
        }
    }
    return out.buf();
}

bool decode_script(std::span<const std::byte> bytes, ModelScript& script) {
    Reader in(bytes);
    if (in.u32() != 0x4d535644) return false;
    ModelScript result;
    result.late_after_cancel = in.u8() != 0;
    const uint32_t calls = in.u32();
    if (in.failed() || calls > 1024) return false;
    result.calls.resize(calls);
    for (auto& call : result.calls) {
        const uint32_t pieces = in.u32();
        if (in.failed() || pieces > 65536) return false;
        for (uint32_t i = 0; i != pieces; ++i) {
            ModelPiece piece;
            piece.delay_ms = in.u32();
            const uint8_t kind = in.u8();
            piece.target = in.id();
            const auto [text, size] = in.bytes();
            if (in.failed() || kind > uint8_t(ModelEventKind::End)) return false;
            piece.kind = ModelEventKind(kind);
            if (size) piece.text.assign(reinterpret_cast<const char*>(text), size);
            piece.gate = in.u64();
            if (in.failed()) return false;
            call.push_back(std::move(piece));
        }
    }
    if (!in.done()) return false;
    script = std::move(result);
    return true;
}

namespace {

class Played final : public Model {
    using Clock = std::chrono::steady_clock;
    struct Call {
        uint64_t id;
        ModelRequest request;
        size_t script, next = 0;
        Clock::time_point began;
        bool cancelled = false;
    };
public:
    explicit Played(ModelScript script) : script_(std::move(script)) {}
    uint64_t start(const ModelRequest& request) override {
        if (script_.calls.empty()) return 0;
        const uint64_t id = ++next_;
        const uint64_t turn = request.messages + request.words;
        const uint64_t index = (turn ? turn - 1 : 0) + request.slot;
        calls_.push_back({id, request, size_t(index % script_.calls.size()), 0, Clock::now(), false});
        return id;
    }
    void cancel(uint64_t id) override {
        for (auto& call : calls_) if (call.id == id) call.cancelled = true;
    }
    void release(uint64_t gate) override { gate_ = gate; }
    std::vector<ModelEvent> poll() override {
        std::vector<ModelEvent> events;
        const auto now = Clock::now();
        for (auto& call : calls_) {
            const auto& script = script_.calls[call.script];
            if (call.cancelled && !script_.late_after_cancel) call.next = script.size();
            while (call.next < script.size() && script[call.next].gate <= gate_ && now - call.began >= std::chrono::milliseconds(script[call.next].delay_ms)) {
                events.push_back({call.id, call.request, uint32_t(call.next), script[call.next]});
                ++call.next;
            }
            if (call.next == script.size()) {
                events.push_back({call.id, call.request, uint32_t(call.next), ModelPiece{0, ModelEventKind::End, {}, {}}});
                ++call.next;
            }
        }
        std::erase_if(calls_, [&](const Call& call) { return call.next > script_.calls[call.script].size(); });
        return events;
    }
    bool active() const override { return !calls_.empty(); }
private:
    ModelScript script_;
    uint64_t next_ = 0, gate_ = 0;
    std::vector<Call> calls_;
};

} // namespace

std::unique_ptr<Model> played_model(ModelScript script) { return std::make_unique<Played>(std::move(script)); }

} // namespace dv::agents
