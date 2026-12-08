#include "agent/protocol.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "davinci/bytes.hpp"

namespace dv::agent {

namespace {

Reader reader_of(std::span<const std::byte> b) { return Reader(b.data(), b.size()); }

bool finished(const Reader& r) { return !r.failed() && r.done(); }

} // namespace

std::vector<std::byte> encode(const LoadRequest& m) {
    Writer w;
    w.var(m.sources.size());
    for (const std::string& s : m.sources) w.str(s);
    return std::move(w.buf());
}

std::vector<std::byte> encode(const LoadResult& m) {
    Writer w;
    w.u32(m.loaded);
    w.u32(m.failed);
    w.str(m.diagnostics);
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
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> b, LoadRequest& m) {
    Reader r = reader_of(b);
    uint64_t n = r.var();
    m.sources.clear();
    for (uint64_t i = 0; i < n && !r.failed(); ++i) m.sources.push_back(r.str());
    return finished(r);
}

bool decode(std::span<const std::byte> b, LoadResult& m) {
    Reader r = reader_of(b);
    m.loaded = r.u32();
    m.failed = r.u32();
    m.diagnostics = r.str();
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
    return finished(r);
}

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
        }
    }
    if (!world) a.error = "--world ADDRESS:RESERVE is missing or malformed";
    else if (!a.parent) a.error = "--parent PID is missing";
    return a;
}

} // namespace dv::agent
