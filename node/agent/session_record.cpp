#include "agent/session_record.hpp"

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv::agent {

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

SessionState SessionRecord::read() {
    SessionState s;
    Id e = find();
    if (!e) return s;
    const AgentSession* a = w_.get<AgentSession>(e);
    if (const std::vector<std::byte>* b = fetch(w_, a->snippets)) {
        Reader r(*b);
        while (!r.done() && !r.failed()) s.snippets.push_back(r.str());
    }
    if (const std::vector<std::byte>* b = fetch(w_, a->disabled)) {
        Reader r(*b);
        while (!r.done() && !r.failed()) s.disabled.push_back(r.u64());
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

} // namespace dv::agent
