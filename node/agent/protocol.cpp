#include "agent/protocol.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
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
    }
    w.var(m.observers.size());
    for (const ObserverEntry& o : m.observers) {
        w.str(o.name);
        w.u64(o.behavior);
        put_desc(w, o.type);
        w.u8(uint8_t(o.hears));
        w.id(o.entity);
        w.u8(uint8_t(o.existing));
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
    }
    m.observers.resize(count_of(r));
    for (ObserverEntry& o : m.observers) {
        o.name = r.str();
        o.behavior = r.u64();
        o.type = get_desc(r);
        o.hears = World::Hears(std::min(r.u8(), uint8_t(World::Hears::Removed)));
        o.entity = r.id();
        o.existing = Existing(r.u8());
    }
    return m;
}

} // namespace

std::vector<std::byte> encode(const StatusReport& m) {
    Writer w;
    w.u8(m.state);
    w.put(m.pid);
    w.u64(m.starts);
    put_strings(w, m.session.snippets);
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
    m.session.snippets = get_strings(r);
    m.session.disabled.resize(size_t(std::min<uint64_t>(r.var(), r.left())));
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

std::vector<std::byte> encode(const LoadRequest& m) {
    Writer w;
    put_strings(w, m.sources);
    return std::move(w.buf());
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
    return std::move(w.buf());
}

std::vector<std::byte> encode(const CompileResult& m) {
    Writer w;
    w.u64(m.id);
    w.u8(m.ok);
    w.str(m.diagnostics);
    w.str(m.output);
    w.u32(m.once);
    w.u8(m.damaged);
    w.u8(m.not_compiled);
    put_registered(w, m.registered);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, LoadRequest& m) {
    Reader r = reader_of(b);
    m.sources = get_strings(r);
    return finished(r);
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
    return finished(r);
}

bool decode(std::span<const std::byte> b, CompileResult& m) {
    Reader r = reader_of(b);
    m.id = r.u64();
    m.ok = r.u8() != 0;
    m.diagnostics = r.str();
    m.output = r.str();
    m.once = r.u32();
    m.damaged = r.u8() != 0;
    m.not_compiled = r.u8() != 0;
    m.registered = get_registered(r);
    return finished(r);
}

std::vector<std::byte> encode(const SystemOutcome& m) {
    Writer w;
    w.str(m.error);
    w.bytes(m.commands.data(), m.commands.size());
    w.str(m.output);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, SystemOutcome& m) {
    Reader r = reader_of(b);
    m.error = r.str();
    std::pair<const std::byte*, size_t> commands = r.bytes();
    if (!r.failed()) m.commands.assign(commands.first, commands.first + commands.second);
    m.output = r.str();
    return finished(r);
}

std::vector<std::byte> encode(const std::vector<World::SystemInfo>& m) {
    Writer w;
    w.var(m.size());
    for (const World::SystemInfo& s : m) {
        w.str(s.name);
        w.u8(uint8_t(s.phase));
        put_how_often(w, s.how_often);
        w.u8(s.on);
        w.u8(s.author_on);
        w.u16(s.author.device);
        w.u16(s.author.agent);
        w.u8(s.crashed);
        w.id(s.entity);
    }
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, std::vector<World::SystemInfo>& m) {
    Reader r = reader_of(b);
    m.resize(count_of(r));
    for (World::SystemInfo& s : m) {
        s.name = r.str();
        s.phase = World::Phase(r.u8());
        s.how_often = get_how_often(r);
        s.on = r.u8() != 0;
        s.author_on = r.u8() != 0;
        s.author.device = r.u16();
        s.author.agent = r.u16();
        s.crashed = r.u8() != 0;
        s.entity = r.id();
    }
    return finished(r);
}

std::vector<std::byte> encode(const ObserverRound& m) {
    Writer w;
    w.var(m.events.size());
    for (const HeardEvent& e : m.events) {
        w.id(e.id);
        w.u64(e.step);
        w.var(e.behaviors.size());
        for (uint64_t b : e.behaviors) w.u64(b);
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
        e.behaviors.resize(count_of(r));
        for (uint64_t& behavior : e.behaviors) behavior = r.u64();
        std::span<const std::byte> event = bytes_of(r);
        e.event.assign(event.begin(), event.end());
    }
    return finished(r);
}

std::vector<std::byte> encode(const ObserversOutcome& m) {
    Writer w;
    w.var(m.errors.size());
    for (const auto& [behavior, error] : m.errors) {
        w.u64(behavior);
        w.str(error);
    }
    w.bytes(m.commands.data(), m.commands.size());
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, ObserversOutcome& m) {
    Reader r = reader_of(b);
    m.errors.resize(count_of(r));
    for (auto& [behavior, error] : m.errors) {
        behavior = r.u64();
        error = r.str();
    }
    std::span<const std::byte> commands = bytes_of(r);
    m.commands.assign(commands.begin(), commands.end());
    return finished(r);
}

void put_desc(Writer& w, const TypeDesc& d) {
    w.str(d.name);
    w.u32(d.version);
    w.u32(d.size);
    w.u32(d.align);
    w.u32(d.flags);
    w.u8(uint8_t(d.storage));
    w.var(d.fields.size());
    for (const FieldDesc& f : d.fields) {
        w.str(f.name);
        w.u32(f.offset);
        w.u32(f.size);
        w.u32(f.count);
        w.u8(uint8_t(f.kind));
        w.u8(uint8_t(f.delivery));
    }
    w.str(d.source);
    w.bytes(d.defaults.data(), d.defaults.size());
}

TypeDesc get_desc(Reader& r) {
    TypeDesc d;
    d.name = r.str();
    d.version = r.u32();
    d.size = r.u32();
    d.align = r.u32();
    d.flags = r.u32();
    d.storage = Storage(r.u8());
    d.fields.resize(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (FieldDesc& f : d.fields) {
        f.name = r.str();
        f.offset = r.u32();
        f.size = r.u32();
        f.count = r.u32();
        f.kind = Scalar(r.u8());
        f.delivery = Delivery(r.u8());
    }
    d.source = r.str();
    std::span<const std::byte> defaults = bytes_of(r);
    d.defaults.assign(defaults.begin(), defaults.end());
    return d;
}

void put_how_often(Writer& w, HowOften h) {
    w.u8(h.once);
    w.put(h.seconds);
}

HowOften get_how_often(Reader& r) {
    const bool once = r.u8() != 0;
    return {once, r.get<double>()};
}

std::string cli_dir(const std::string& board) { return board + "/" + kClangCliDirName; }

std::string cli_socket(const std::string& board) { return cli_dir(board) + "/" + kCliSocketName; }

std::string world_arg(const WorldPlace& p) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%#" PRIxPTR ":%zu", p.address, p.reserve);
    return buf;
}

CodeProcessArgs parse_code_process_args(int argc, char** argv) {
    CodeProcessArgs a;
    bool world = false;
    for (int i = 1; i < argc; ++i) {
        const char* k = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (std::strcmp(k, "--world") == 0 && v) {
            world = std::sscanf(v, "%" SCNxPTR ":%zu", &a.place.address, &a.place.reserve) == 2;
            ++i;
        } else if (std::strcmp(k, "--parent") == 0 && v) {
            a.parent = pid_t(std::atol(v));
            ++i;
        } else if (std::strcmp(k, "--engine") == 0 && v) {
            a.engine = v;
            ++i;
        } else if (std::strcmp(k, "--memory") == 0 && v) {
            a.memory_limit = std::strtoull(v, nullptr, 10);
            ++i;
        } else if (std::strcmp(k, "--core-dumps") == 0) {
            a.core_dumps = true;
        }
    }
    if (!world) a.error = "--world ADDRESS:RESERVE is missing or malformed";
    else if (!a.parent) a.error = "--parent PID is missing";
    return a;
}

} // namespace dv::code_process
