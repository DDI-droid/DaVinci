#include "agent/session_record.hpp"

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv::board_process {

namespace {

Hash128 store(World& w, const Writer& bytes) {
    if (!bytes.size()) return {};
    return w.payloads().put(bytes.buf().data(), bytes.size(), w.board_step());
}

const std::vector<std::byte>* fetch(World& w, Hash128 h) { return h ? w.payloads().fetch(h, w.board_step()) : nullptr; }

} // namespace

// The framework's types first, so Audience keeps its own flags whoever registers it.
SessionRecord::SessionRecord(World& w, Id board) : w_(w), board_(board) { register_framework(w_); }

Id SessionRecord::find() {
    Id found;
    w_.query<const AgentSession>().each([&](Handle h, const AgentSession&) { found = h.id; });
    return found;
}

std::optional<SessionState> SessionRecord::read() {
    SessionState s;
    Id e = find();
    if (!e) return s;
    const AgentSession* a = w_.get<AgentSession>(e);
    const std::vector<std::byte>* snippets = fetch(w_, a->snippets);
    const std::vector<std::byte>* disabled = fetch(w_, a->disabled);
    if ((a->snippets && !snippets) || (a->disabled && !disabled)) return std::nullopt;
    if (snippets)
        for (Reader r(*snippets); !r.done();) {
            std::string src = r.str();
            if (r.failed()) return std::nullopt;
            s.snippets.push_back(std::move(src));
        }
    if (disabled)
        for (Reader r(*disabled); !r.done();) {
            uint64_t behavior = r.u64();
            if (r.failed()) return std::nullopt;
            s.disabled.push_back(behavior);
        }
    return s;
}

void SessionRecord::write(const SessionState& s) {
    Writer snippets, disabled;
    for (const std::string& src : s.snippets) snippets.str(src);
    for (uint64_t b : s.disabled) disabled.u64(b);
    Id e = find();
    if (!e) e = w_.create(board_);
    // An audience of no viewers: no iPad is ever sent the element, not even that it exists.
    if (!w_.has<Audience>(e)) set_audience(w_, e, AudienceMode::Only);
    w_.set(e, AgentSession{store(w_, snippets), store(w_, disabled)});
}

} // namespace dv::board_process
