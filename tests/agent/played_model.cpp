#include "played_model.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <utility>

#include "davinci/bytes.hpp"

namespace dv::agents {

std::vector<std::byte> encode_script(const ModelScript& script) {
    Writer out;
    out.u32(0x4d535644);
    out.u8(script.late_after_cancel);
    out.str(script.gate_file);
    out.str(script.trace_file);
    out.str(script.resume_after);
    out.u32(script.resume_call);
    out.u32(script.fail_starts);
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
    const auto read_string = [&](std::string& value) {
        const auto [data, size] = in.bytes();
        if (size) value.assign(reinterpret_cast<const char*>(data), size);
    };
    read_string(result.gate_file);
    read_string(result.trace_file);
    read_string(result.resume_after);
    result.resume_call = in.u32();
    result.fail_starts = in.u32();
    const uint32_t calls = in.u32();
    if (in.failed() || calls > 1024) return false;
    result.calls.resize(calls);
    for (auto& call : result.calls) {
        const uint32_t pieces = in.u32();
        if (in.failed() || pieces > 65536) return false;
        for (uint32_t i = 0; i != pieces; ++i) {
            ScriptPiece piece;
            piece.delay_ms = in.u32();
            const uint8_t kind = in.u8();
            piece.target = in.id();
            read_string(piece.text);
            piece.gate = in.u64();
            if (in.failed() || kind > uint8_t(ModelEventKind::Reasoning)) return false;
            piece.kind = ModelEventKind(kind);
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
    struct Call { uint64_t id; std::shared_ptr<const ModelRequest> request; size_t script, next = 0; Clock::time_point began; bool cancelled = false; };
public:
    explicit Played(ModelScript script) : script_(std::move(script)) {}
    uint64_t start(std::shared_ptr<const ModelRequest> snapshot) override {
        if (!snapshot || script_.calls.empty()) return 0;
        const ModelRequest& request = *snapshot;
        const auto now = Clock::now();
        if (!script_.trace_file.empty()) {
            std::ofstream trace(script_.trace_file, std::ios::app);
            trace << "start " << std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count()
                  << ' ' << request.input << ' ' << request.conversations.size() << '\n';
            std::vector<const HistoryChunk*> chunks;
            for (auto chunk = request.tail; chunk; chunk = chunk->previous) chunks.push_back(chunk.get());
            for (auto it = chunks.rbegin(); it != chunks.rend(); ++it)
                for (const auto& line : (*it)->entries) trace << "history " << request.input << ' ' << unsigned(line.kind) << ' ' << line.call << ' ' << line.text << '\n';
            for (const auto& line : request.entries) trace << "history " << request.input << ' ' << unsigned(line.kind) << ' ' << line.call << ' ' << line.text << '\n';
        }
        if (failed_starts_ < script_.fail_starts) { ++failed_starts_; return 0; }
        const uint64_t id = ++next_;
        uint64_t index = request.input ? request.input - 1 : 0;
        if (!script_.resume_after.empty()) {
            bool resume = std::any_of(request.entries.begin(), request.entries.end(), [&](const auto& entry) { return entry.text == script_.resume_after; });
            for (auto chunk = request.tail; chunk && !resume; chunk = chunk->previous)
                resume = std::any_of(chunk->entries.begin(), chunk->entries.end(), [&](const auto& entry) { return entry.text == script_.resume_after; });
            if (resume) index = script_.resume_call;
        }
        calls_.push_back({id, std::move(snapshot), size_t(index % script_.calls.size()), 0, now, false});
        return id;
    }
    void cancel(uint64_t id) override { for (auto& call : calls_) if (call.id == id) call.cancelled = true; }
    void release(uint64_t gate) { gate_ = gate; }
    std::vector<ModelEvent> poll() override {
        std::vector<ModelEvent> events;
        if (!script_.gate_file.empty()) std::ifstream(script_.gate_file) >> gate_;
        const auto now = Clock::now();
        for (auto& call : calls_) {
            const auto& script = script_.calls[call.script];
            if (call.cancelled && !script_.late_after_cancel) call.next = script.size();
            while (call.next < script.size() && script[call.next].gate <= gate_ && now - call.began >= std::chrono::milliseconds(script[call.next].delay_ms)) {
                const auto& piece = script[call.next];
                events.push_back({call.id, call.request, {piece.kind, piece.target, piece.text}});
                if (!script_.trace_file.empty()) std::ofstream(script_.trace_file, std::ios::app) << "piece " << call.request->input << ' ' << call.next << '\n';
                ++call.next;
            }
            if (call.next == script.size()) {
                events.push_back({call.id, call.request, {ModelEventKind::End, {}, {}}});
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
    uint32_t failed_starts_ = 0;
    std::vector<Call> calls_;
};

} // namespace

std::unique_ptr<Model> played_model(ModelScript script) { return std::make_unique<Played>(std::move(script)); }
void release(Model& model, uint64_t gate) { static_cast<Played&>(model).release(gate); }
ModelFactory played_factory() {
    return [](std::span<const std::byte> bytes) -> std::unique_ptr<Model> {
        ModelScript script;
        return decode_script(bytes, script) ? played_model(std::move(script)) : nullptr;
    };
}

} // namespace dv::agents
