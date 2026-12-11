#include "agent/protocol.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "davinci/bytes.hpp"

namespace dv::agent {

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

void put_systems(Writer& w, const std::vector<SystemEntry>& v) {
    w.var(v.size());
    for (const SystemEntry& s : v) {
        w.str(s.name);
        w.u64(s.behavior);
    }
}

std::vector<SystemEntry> get_systems(Reader& r) {
    std::vector<SystemEntry> v(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (SystemEntry& s : v) {
        s.name = r.str();
        s.behavior = r.u64();
    }
    return v;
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
    static_assert(std::size(kNames) == size_t(AgentState::Stopped) + 1, "a name for every agent state, in order");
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
    put_systems(w, m.systems);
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
    put_systems(w, m.systems);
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
    m.systems = get_systems(r);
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
    m.systems = get_systems(r);
    return finished(r);
}

std::vector<std::byte> encode(const SystemOutcome& m) {
    Writer w;
    w.str(m.error);
    w.bytes(m.commands.data(), m.commands.size());
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, SystemOutcome& m) {
    Reader r = reader_of(b);
    m.error = r.str();
    std::pair<const std::byte*, size_t> commands = r.bytes();
    if (!r.failed()) m.commands.assign(commands.first, commands.first + commands.second);
    return finished(r);
}

std::string cli_dir(const std::string& board) { return board + "/" + kCliDirName; }

std::string cli_socket(const std::string& board) { return cli_dir(board) + "/" + kCliSocketName; }

std::string world_arg(const WorldPlace& p) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%#" PRIxPTR ":%zu", p.address, p.reserve);
    return buf;
}

AgentArgs parse_agent_args(int argc, char** argv) {
    AgentArgs a;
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

} // namespace dv::agent
