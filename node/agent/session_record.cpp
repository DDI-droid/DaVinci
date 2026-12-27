#include "agent/session_record.hpp"

#include <algorithm>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

void put_snippets(Writer& w, const SessionState& s) {
    if (s.snippets.empty()) return;
    w.str(s.build);
    for (const KeptSnippet& k : s.snippets) {
        w.str(k.source);
        w.u16(k.agent);
        w.bytes(k.code.data(), k.code.size());
    }
}

bool get_snippets(Reader r, SessionState& s) {
    s.build = r.str();
    while (!r.done()) {
        KeptSnippet& k = s.snippets.emplace_back();
        k.source = r.str();
        k.agent = r.u16();
        const auto [code, size] = r.bytes();
        k.code.assign(code, code + size);
    }
    return !r.failed();
}

Hash128 store(World& w, const Writer& bytes) {
    if (!bytes.size()) return {};
    return w.payloads().put(bytes.buf().data(), bytes.size(), w.board_step());
}

const PayloadBytes* fetch(World& w, Hash128 h) { return h ? w.payloads().fetch(h, w.board_step()) : nullptr; }

void put_systems(Writer& w, const SessionState& s) {
    if (s.systems.empty() && s.gone.empty() && s.observers.empty() && s.authors_off.empty()) return;
    w.var(s.systems.size());
    for (const KeptSystem& k : s.systems) {
        w.str(k.name);
        w.u64(k.behavior);
        w.u16(k.agent);
        put_how_often(w, k.how_often);
        w.u8(k.on);
        w.u8(k.replaced);
        w.u64(k.counts_from);
        w.id(k.entity);
    }
    w.var(s.gone.size());
    for (const std::string& name : s.gone) w.str(name);
    w.var(s.observers.size());
    for (const auto& [behavior, agent] : s.observers) {
        w.u64(behavior);
        w.u16(agent);
    }
    w.var(s.authors_off.size());
    for (uint16_t agent : s.authors_off) w.u16(agent);
}

bool get_systems(Reader r, SessionState& s) {
    const auto count = [&] { return size_t(std::min<uint64_t>(r.var(), r.left())); };
    s.systems.resize(count());
    for (KeptSystem& k : s.systems) {
        k.name = r.str();
        k.behavior = r.u64();
        k.agent = r.u16();
        k.how_often = get_how_often(r);
        k.on = r.u8() != 0;
        k.replaced = r.u8() != 0;
        k.counts_from = r.u64();
        k.entity = r.id();
    }
    s.gone.resize(count());
    for (std::string& name : s.gone) name = r.str();
    s.observers.resize(count());
    for (auto& [behavior, agent] : s.observers) {
        behavior = r.u64();
        agent = r.u16();
    }
    s.authors_off.resize(count());
    for (uint16_t& agent : s.authors_off) agent = r.u16();
    return !r.failed() && r.done();
}

} // namespace

// The framework's types first, so each keeps its own flags whoever registers it.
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
    const PayloadBytes* snippets = fetch(w_, a->snippets);
    const PayloadBytes* disabled = fetch(w_, a->disabled);
    const PayloadBytes* systems = fetch(w_, a->systems);
    if ((a->snippets && !snippets) || (a->disabled && !disabled) || (a->systems && !systems)) return std::nullopt;
    if (snippets && !get_snippets(Reader(*snippets), s)) return std::nullopt;
    if (disabled)
        for (Reader r(*disabled); !r.done();) {
            uint64_t behavior = r.u64();
            if (r.failed()) return std::nullopt;
            s.disabled.push_back(behavior);
        }
    if (systems && !get_systems(Reader(*systems), s)) return std::nullopt;
    return s;
}

void SessionRecord::write(const SessionState& s, SessionPart part) {
    Id e = find();
    AgentSession kept = e ? *w_.get<AgentSession>(e) : AgentSession{};
    Writer bytes;
    switch (part) {
    case SessionPart::Snippets:
    case SessionPart::LastSnippet:
        put_snippets(bytes, s);
        kept.snippets = store(w_, bytes);
        break;
    case SessionPart::Disabled:
        for (uint64_t b : s.disabled) bytes.u64(b);
        kept.disabled = store(w_, bytes);
        break;
    case SessionPart::Systems:
        put_systems(bytes, s);
        kept.systems = store(w_, bytes);
        break;
    }
    // Under the board's root, in the main node's own tree, which no machine's sync carries.
    if (!e) e = w_.create(board_);
    w_.set(e, kept);
}

} // namespace dv::code_process
