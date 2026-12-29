#include "agent/protocol.hpp"

#include <algorithm>
#include <iterator>

#include "davinci/bytes.hpp"

namespace dv::code_process {

namespace {

Reader reader_of(std::span<const std::byte> b) { return Reader(b.data(), b.size()); }

bool finished(const Reader& r) { return !r.failed() && r.done(); }

void put_strings(Writer& w, const std::vector<std::string>& v) {
    w.var(v.size());
    for (const std::string& s : v) w.str(s);
}

std::vector<std::string> get_strings(Reader& r) {
    std::vector<std::string> v(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (std::string& s : v) s = r.str();
    return v;
}

std::span<const std::byte> bytes_of(Reader& r) {
    std::pair<const std::byte*, size_t> b = r.bytes();
    return {b.first, b.second};
}

// A count read off the wire, never more than the bytes left could hold.
size_t count_of(Reader& r) { return size_t(std::min<uint64_t>(r.var(), r.left())); }

void put_said(Writer& w, const std::vector<std::pair<uint64_t, std::string>>& said) {
    w.var(said.size());
    for (const auto& [behavior, text] : said) {
        w.u64(behavior);
        w.str(text);
    }
}

std::vector<std::pair<uint64_t, std::string>> get_said(Reader& r) {
    std::vector<std::pair<uint64_t, std::string>> said(count_of(r));
    for (auto& [behavior, text] : said) {
        behavior = r.u64();
        text = r.str();
    }
    return said;
}

template <class T> void put_numbers(Writer& w, const std::vector<T>& all) {
    w.var(all.size());
    for (T n : all) w.put(n);
}

template <class T> void get_numbers(Reader& r, std::vector<T>& all) {
    all.resize(count_of(r));
    for (T& n : all) n = r.get<T>();
}

using Codes = std::vector<std::vector<std::byte>>;

void put_codes(Writer& w, const Codes& all) {
    w.var(all.size());
    for (const std::vector<std::byte>& code : all) w.bytes(code.data(), code.size());
}

Codes get_codes(Reader& r) {
    Codes all(count_of(r));
    for (std::vector<std::byte>& code : all) {
        const std::span<const std::byte> bytes = bytes_of(r);
        code.assign(bytes.begin(), bytes.end());
    }
    return all;
}

} // namespace

std::set<uint64_t> Registered::behaviors() const {
    std::set<uint64_t> all(functions.begin(), functions.end());
    for (const SystemEntry& s : systems) all.insert(s.behavior);
    for (const ObserverEntry& o : observers) all.insert(o.behavior);
    return all;
}

void put_observer(Writer& w, const ObserverEntry& o) {
    w.str(o.name);
    w.u64(o.behavior);
    put_desc(w, o.type);
    w.u8(uint8_t(o.hears));
    w.id(o.entity);
    w.u8(uint8_t(o.existing));
    w.u8(o.removed);
    w.id(o.machine);
}

ObserverEntry get_observer(Reader& r) {
    ObserverEntry o;
    o.name = r.str();
    o.behavior = r.u64();
    o.type = get_desc(r);
    o.hears = World::Hears(std::min(r.u8(), uint8_t(World::Hears::Removed)));
    o.entity = r.id();
    o.existing = Existing(r.u8());
    o.removed = r.u8() != 0;
    o.machine = r.id();
    return o;
}

void put_on_ipads(Writer& w, const OnIPads& all) {
    w.var(all.size());
    for (const auto& [name, behavior] : all) {
        w.str(name);
        w.u64(behavior);
    }
}

OnIPads get_on_ipads(Reader& r) {
    OnIPads all(count_of(r));
    for (auto& [name, behavior] : all) {
        name = r.str();
        behavior = r.u64();
    }
    return all;
}

void put_registered(Writer& w, const Registered& m) {
    w.var(m.systems.size());
    for (const SystemEntry& s : m.systems) {
        w.str(s.name);
        w.u64(s.behavior);
        w.u8(uint8_t(s.ask));
        put_how_often(w, s.how_often);
        w.u16(s.agent);
        w.u8(s.on);
        w.id(s.entity);
        put_place(w, s.place);
        w.u8(s.asynchronous);
        w.id(s.machine);
        w.u64(s.queries);
    }
    w.var(m.observers.size());
    for (const ObserverEntry& o : m.observers) put_observer(w, o);
    put_numbers(w, m.functions);
    w.var(m.snippets.size());
    for (const Brought& b : m.snippets) {
        w.u32(b.snippet);
        put_numbers(w, b.behaviors);
        put_numbers(w, b.functions);
        put_on_ipads(w, b.on_ipads);
    }
}

Registered get_registered(Reader& r) {
    Registered m;
    m.systems.resize(count_of(r));
    for (SystemEntry& s : m.systems) {
        s.name = r.str();
        s.behavior = r.u64();
        s.ask = SystemEntry::Ask(r.u8());
        s.how_often = get_how_often(r);
        s.agent = r.u16();
        s.on = r.u8() != 0;
        s.entity = r.id();
        s.place = get_place(r);
        s.asynchronous = r.u8() != 0;
        s.machine = r.id();
        s.queries = r.u64();
    }
    m.observers.resize(count_of(r));
    for (ObserverEntry& o : m.observers) o = get_observer(r);
    get_numbers(r, m.functions);
    m.snippets.resize(count_of(r));
    for (Brought& b : m.snippets) {
        b.snippet = r.u32();
        get_numbers(r, b.behaviors);
        get_numbers(r, b.functions);
        b.on_ipads = get_on_ipads(r);
    }
    return m;
}

std::vector<std::byte> encode(const StatusReport& m) {
    Writer w;
    w.u8(m.state);
    w.put(m.pid);
    w.u64(m.starts);
    w.var(m.session.snippets.size());
    for (const KeptSnippet& s : m.session.snippets) w.str(s.source);
    w.var(m.session.disabled.size());
    for (uint64_t b : m.session.disabled) w.u64(b);
    put_strings(w, m.notices);
    w.u64(m.resident);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, StatusReport& m) {
    Reader r = reader_of(b);
    m.state = r.u8();
    m.pid = r.get<int32_t>();
    m.starts = r.u64();
    m.session.snippets.resize(count_of(r));
    for (KeptSnippet& s : m.session.snippets) s.source = r.str();
    m.session.disabled.resize(count_of(r));
    for (uint64_t& d : m.session.disabled) d = r.u64();
    m.notices = get_strings(r);
    m.resident = r.u64();
    return finished(r);
}

const char* state_name(uint8_t state) {
    constexpr const char* kNames[] = {"starting", "attached", "waiting to restart", "stopped"};
    static_assert(std::size(kNames) == size_t(CodeProcessState::Stopped) + 1, "a name for every code process state, in order");
    return state < std::size(kNames) ? kNames[state] : "unknown";
}

std::vector<std::byte> encode(const AskRequest& m) {
    Writer w;
    w.u16(m.agent);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, AskRequest& m) {
    Reader r = reader_of(b);
    m.agent = r.u16();
    return finished(r);
}

std::vector<std::byte> encode(const Hello& m) {
    Writer w;
    w.str(m.build);
    put_strings(w, m.exports);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, Hello& m) {
    Reader r = reader_of(b);
    m.build = r.str();
    m.exports = get_strings(r);
    return finished(r);
}

std::vector<std::byte> encode(const OpenRequest& m) {
    Writer w;
    put_strings(w, m.exports);
    w.u32(m.deadline_ms);
    w.u32(m.first_number);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, OpenRequest& m) {
    Reader r = reader_of(b);
    m.exports = get_strings(r);
    m.deadline_ms = r.u32();
    m.first_number = r.u32();
    return finished(r);
}

std::vector<std::byte> encode(const CompiledCode& m) {
    Writer w;
    w.u64(m.id);
    w.u8(m.ok);
    w.str(m.diagnostics);
    w.bytes(m.code.data(), m.code.size());
    w.u8(m.lost);
    put_codes(w, m.first);
    put_codes(w, m.users);
    w.var(m.changed.size());
    for (const TypeDesc& d : m.changed) put_desc(w, d);
    w.var(m.unfit.size());
    for (const compiler::Unfit& u : m.unfit) {
        w.u32(u.id);
        w.str(u.diagnostics);
    }
    w.u32(m.next_number);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, CompiledCode& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    m.ok = r.u8() != 0;
    m.diagnostics = r.str();
    std::span<const std::byte> code = bytes_of(r);
    m.code.assign(code.begin(), code.end());
    m.lost = r.u8() != 0;
    m.first = get_codes(r);
    m.users = get_codes(r);
    m.changed.resize(count_of(r));
    for (TypeDesc& d : m.changed) d = get_desc(r);
    m.unfit.resize(count_of(r));
    for (compiler::Unfit& u : m.unfit) {
        u.id = r.u32();
        u.diagnostics = r.str();
    }
    m.next_number = r.u32();
    return finished(r);
}

std::vector<std::byte> encode(const AgainRequest& m) {
    Writer w;
    w.u64(m.id);
    put_numbers(w, m.snippets);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, AgainRequest& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    get_numbers(r, m.snippets);
    return finished(r);
}

std::vector<std::byte> encode(const RunRequest& m) {
    Writer w;
    w.u32(m.place);
    w.str(m.system);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, RunRequest& m) {
    Reader r = reader_of(b);
    m.place = r.u32();
    m.system = r.str();
    return finished(r);
}

std::vector<std::byte> encode(const StartRequest& m) {
    Writer w;
    w.u64(m.id);
    w.bytes(m.code.data(), m.code.size());
    put_codes(w, m.first);
    put_codes(w, m.users);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, StartRequest& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    std::span<const std::byte> code = bytes_of(r);
    m.code.assign(code.begin(), code.end());
    m.first = get_codes(r);
    m.users = get_codes(r);
    return finished(r);
}

std::vector<std::byte> encode(const LoadResult& m) {
    Writer w;
    w.u32(m.loaded);
    w.u32(m.failed);
    w.str(m.diagnostics);
    put_registered(w, m.registered);
    return std::move(w.buf());
}

std::vector<std::byte> encode(const CompileRequest& m) {
    Writer w;
    w.u64(m.id);
    w.u16(m.agent);
    w.str(m.source);
    w.var(m.components.size());
    for (const compiler::Component& c : m.components) {
        w.str(c.name);
        w.u64(c.layout);
    }
    put_numbers(w, m.running);
    return std::move(w.buf());
}

std::vector<std::byte> encode(const CompileResult& m) {
    Writer w;
    w.u64(m.id);
    w.u8(m.ok);
    w.str(m.diagnostics);
    w.str(m.output);
    w.u32(m.once);
    put_registered(w, m.registered);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, LoadResult& m) {
    Reader r = reader_of(b);
    m.loaded = r.u32();
    m.failed = r.u32();
    m.diagnostics = r.str();
    m.registered = get_registered(r);
    return finished(r);
}

bool decode(std::span<const std::byte> b, CompileRequest& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    m.agent = r.u16();
    m.source = r.str();
    m.components.resize(count_of(r));
    for (compiler::Component& c : m.components) {
        c.name = r.str();
        c.layout = r.u64();
    }
    get_numbers(r, m.running);
    return finished(r);
}

bool decode(std::span<const std::byte> b, CompileResult& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    m.ok = r.u8() != 0;
    m.diagnostics = r.str();
    m.output = r.str();
    m.once = r.u32();
    m.registered = get_registered(r);
    return finished(r);
}

std::vector<std::byte> encode(const SystemsToRun& m) {
    Writer w;
    for (const SystemToRun& s : m) {
        w.u64(s.behavior);
        w.u64(s.queries);
        w.id(s.entity);
        w.u8(s.once);
        w.u8(s.alone);
    }
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, SystemsToRun& m) {
    Reader r = reader_of(b);
    while (!r.done()) {
        const uint64_t behavior = r.u64(), queries = r.u64();
        const Id entity = r.id();
        const bool once = r.u8() != 0, alone = r.u8() != 0;
        m.push_back({behavior, queries, entity, once, alone});
    }
    return finished(r);
}

std::vector<std::byte> encode(const SystemOutcomes& m) {
    Writer w;
    for (const SystemOutcome& s : m) {
        w.str(s.error);
        w.bytes(s.commands.data(), s.commands.size());
        w.str(s.output);
        w.u64(s.took);
        w.u8(s.takes.has_value());
        if (!s.takes) continue;
        put_numbers(w, s.takes->reads);
        put_numbers(w, s.takes->writes);
        w.u8(s.takes->commands);
    }
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, SystemOutcomes& m) {
    Reader r = reader_of(b);
    while (!r.done()) {
        SystemOutcome& s = m.emplace_back();
        s.error = r.str();
        const std::span<const std::byte> commands = bytes_of(r);
        s.commands.assign(commands.begin(), commands.end());
        s.output = r.str();
        s.took = r.u64();
        if (!r.u8()) continue;
        s.takes.emplace();
        get_numbers(r, s.takes->reads);
        get_numbers(r, s.takes->writes);
        s.takes->commands = r.u8() != 0;
    }
    return finished(r);
}

std::vector<std::byte> encode(const World::Mirrored& m) {
    Writer w;
    w.var(m.systems.size());
    for (const World::SystemInfo& s : m.systems) {
        w.str(s.name);
        w.u8(uint8_t(s.phase));
        put_how_often(w, s.how_often);
        w.u8(s.on);
        w.u8(s.author_on);
        w.u16(s.author.device);
        w.u16(s.author.agent);
        w.u8(s.crashed);
        w.id(s.entity);
        w.u8(s.asynchronous);
        w.var(s.last_pull);
        w.var(s.last_push);
    }
    w.var(m.library.size());
    for (const World::LibraryInfo& s : m.library) {
        w.str(s.name);
        w.u8(uint8_t(s.phase));
        w.u8(s.observer);
        w.u8(s.runs);
    }
    put_strings(w, m.observers);
    w.var(m.authors_off.size());
    for (uint16_t agent : m.authors_off) w.u16(agent);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, World::Mirrored& m) {
    Reader r = reader_of(b);
    m.systems.resize(count_of(r));
    for (World::SystemInfo& s : m.systems) {
        s.name = r.str();
        s.phase = World::Phase(r.u8());
        s.how_often = get_how_often(r);
        s.on = r.u8() != 0;
        s.author_on = r.u8() != 0;
        s.author.device = r.u16();
        s.author.agent = r.u16();
        s.crashed = r.u8() != 0;
        s.entity = r.id();
        s.asynchronous = r.u8() != 0;
        s.last_pull = r.var();
        s.last_push = r.var();
    }
    m.library.resize(count_of(r));
    for (World::LibraryInfo& s : m.library) {
        s.name = r.str();
        s.phase = World::Phase(r.u8());
        s.observer = r.u8() != 0;
        s.runs = r.u8() != 0;
    }
    m.observers = get_strings(r);
    m.authors_off.resize(count_of(r));
    for (uint16_t& agent : m.authors_off) agent = r.u16();
    return finished(r);
}

std::vector<std::byte> encode(const ObserverRound& m) {
    Writer w;
    w.var(m.events.size());
    for (const HeardEvent& e : m.events) {
        w.id(e.id);
        w.u64(e.step);
        w.u64(e.behavior);
        w.bytes(e.event.data(), e.event.size());
    }
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, ObserverRound& m) {
    Reader r = reader_of(b);
    m.events.resize(count_of(r));
    for (HeardEvent& e : m.events) {
        e.id = r.id();
        e.step = r.u64();
        e.behavior = r.u64();
        std::span<const std::byte> event = bytes_of(r);
        e.event.assign(event.begin(), event.end());
    }
    return finished(r);
}

std::vector<std::byte> encode(const ObserversOutcome& m) {
    Writer w;
    put_said(w, m.errors);
    put_said(w, m.printed);
    w.bytes(m.commands.data(), m.commands.size());
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, ObserversOutcome& m) {
    Reader r = reader_of(b);
    m.errors = get_said(r);
    m.printed = get_said(r);
    std::span<const std::byte> commands = bytes_of(r);
    m.commands.assign(commands.begin(), commands.end());
    return finished(r);
}

void put_how_often(Writer& w, HowOften h) {
    w.u8(h.once);
    w.put(h.seconds);
}

HowOften get_how_often(Reader& r) {
    const bool once = r.u8() != 0;
    return {once, r.get<double>()};
}

void put_place(Writer& w, const World::Place& p) {
    w.u8(uint8_t(p.phase));
    w.str(p.beside);
    w.u8(p.before);
}

World::Place get_place(Reader& r) {
    const auto phase = World::Phase(r.u8());
    std::string beside = r.str();
    return {phase, std::move(beside), r.u8() != 0};
}

std::string cli_dir(const std::string& board) { return board + "/" + kClangCliDirName; }

std::string cli_socket(const std::string& board) { return cli_dir(board) + "/" + kCliSocketName; }

} // namespace dv::code_process
