#include "agent/session_record.hpp"

#include <algorithm>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

void put_snippet(Writer& w, const SessionState& s, const KeptSnippet& k) {
    w.str(s.build);
    w.u8(s.processor);
    w.str(k.source);
    w.u16(k.agent);
    w.bytes(k.code.data(), k.code.size());
    w.u32(k.id);
    w.var(k.needs.size());
    for (uint32_t id : k.needs) w.u32(id);
    for (const auto* behaviors : {&k.behaviors, &k.functions}) {
        w.var(behaviors->size());
        for (uint64_t behavior : *behaviors) w.u64(behavior);
    }
    put_on_ipads(w, k.on_ipads);
    w.u8(k.rests);
}

// Never more than the bytes left could hold.
size_t count_of(Reader& r) { return size_t(std::min<uint64_t>(r.var(), r.left())); }

bool get_snippet(Reader r, SessionState& s) {
    const std::string build = r.str();
    const uint8_t processor = r.u8();
    if (processor > 2 || (!s.snippets.empty() && (s.build != build || s.processor != processor))) return false;
    s.build = build;
    s.processor = processor;
    KeptSnippet& k = s.snippets.emplace_back();
    k.source = r.str();
    k.agent = r.u16();
    const auto [code, size] = r.bytes();
    k.code.assign(code, code + size);
    k.id = r.u32();
    k.needs.resize(count_of(r));
    for (uint32_t& id : k.needs) id = r.u32();
    for (auto* behaviors : {&k.behaviors, &k.functions}) {
        behaviors->resize(count_of(r));
        for (uint64_t& behavior : *behaviors) behavior = r.u64();
    }
    k.on_ipads = get_on_ipads(r);
    k.rests = r.u8() != 0;
    return !r.failed() && r.done();
}

Hash128 store(World& w, const Writer& bytes) {
    if (!bytes.size()) return {};
    return w.payloads().put(bytes.buf().data(), bytes.size(), w.board_step());
}

// The session is brought back before the board's first step, so nothing waits for the read.
const PayloadBytes* fetch(World& w, Hash128 h) { return h ? w.payloads().read_now(h, w.board_step()) : nullptr; }

void put_systems(Writer& w, const SessionState& s) {
    if (s.systems.empty() && s.gone.empty() && s.gone_observers.empty() && s.observers.empty() && s.authors_off.empty()) return;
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
        put_place(w, k.place);
        w.u8(k.asynchronous);
        w.u64(k.queries);
    }
    for (const auto* names : {&s.gone, &s.gone_observers}) {
        w.var(names->size());
        for (const std::string& name : *names) w.str(name);
    }
    w.var(s.observers.size());
    for (const KeptObserver& o : s.observers) {
        put_observer(w, o.entry);
        w.u16(o.agent);
    }
    w.var(s.authors_off.size());
    for (uint16_t agent : s.authors_off) w.u16(agent);
}

bool get_systems(Reader r, SessionState& s) {
    s.systems.resize(count_of(r));
    for (KeptSystem& k : s.systems) {
        k.name = r.str();
        k.behavior = r.u64();
        k.agent = r.u16();
        k.how_often = get_how_often(r);
        k.on = r.u8() != 0;
        k.replaced = r.u8() != 0;
        k.counts_from = r.u64();
        k.entity = r.id();
        k.place = get_place(r);
        k.asynchronous = r.u8() != 0;
        k.queries = r.u64();
    }
    for (auto* names : {&s.gone, &s.gone_observers}) {
        names->resize(count_of(r));
        for (std::string& name : *names) name = r.str();
    }
    s.observers.resize(count_of(r));
    for (KeptObserver& o : s.observers) {
        o.entry = get_observer(r);
        o.agent = r.u16();
    }
    s.authors_off.resize(count_of(r));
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
    const PayloadBytes* disabled = fetch(w_, a->disabled);
    const PayloadBytes* systems = fetch(w_, a->systems);
    if ((a->disabled && !disabled) || (a->systems && !systems)) return std::nullopt;
    std::vector<AgentSnippet> snippets;
    w_.query<const AgentSnippet>().each([&](Handle, const AgentSnippet& k) { snippets.push_back(k); });
    std::sort(snippets.begin(), snippets.end(), [](const AgentSnippet& x, const AgentSnippet& y) { return x.place < y.place; });
    for (const AgentSnippet& k : snippets) {
        const PayloadBytes* snippet = fetch(w_, k.snippet);
        if (!snippet || !get_snippet(Reader(*snippet), s)) return std::nullopt;
    }
    if (disabled)
        for (Reader r(*disabled); !r.done();) {
            uint64_t behavior = r.u64();
            if (r.failed()) return std::nullopt;
            s.disabled.push_back(behavior);
        }
    if (systems && !get_systems(Reader(*systems), s)) return std::nullopt;
    return s;
}

void SessionRecord::keep_snippet(Id session, const SessionState& s, size_t place) {
    Writer bytes;
    put_snippet(bytes, s, s.snippets[place]);
    w_.set(w_.create(session), AgentSnippet{store(w_, bytes), uint32_t(place)});
}

void SessionRecord::write(const SessionState& s, SessionPart part) {
    Id e = find();
    // Under the board's root, in the main node's own tree, which no machine's sync carries.
    if (!e) w_.set(e = w_.create(board_), AgentSession{});
    AgentSession kept = *w_.get<AgentSession>(e);
    Writer bytes;
    switch (part) {
    case SessionPart::Snippets:
        w_.query<const AgentSnippet>().each([&](Handle h, const AgentSnippet&) { w_.destroy(h); });
        for (size_t i = 0; i < s.snippets.size(); ++i) keep_snippet(e, s, i);
        return;
    case SessionPart::LastSnippet: return keep_snippet(e, s, s.snippets.size() - 1);
    case SessionPart::Disabled:
        for (uint64_t b : s.disabled) bytes.u64(b);
        kept.disabled = store(w_, bytes);
        break;
    case SessionPart::Systems:
        put_systems(bytes, s);
        kept.systems = store(w_, bytes);
        break;
    }
    w_.set(e, kept);
}

} // namespace dv::code_process
