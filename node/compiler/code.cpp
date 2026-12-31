#include "compiler/code.hpp"

#include <algorithm>
#if defined(__aarch64__)
#include <sys/auxv.h>
#endif

namespace dv::compiler {

namespace {

// Each of them takes a byte at least, so broken bytes can't ask for more than there are.
size_t count_of(Reader& r) { return size_t(std::min<uint64_t>(r.var(), r.left())); }

std::vector<std::byte> bytes_of(Reader& r) {
    auto [data, size] = r.bytes();
    return {data, data + size};
}

void put_strings(Writer& w, const std::vector<std::string>& all) {
    w.var(all.size());
    for (const std::string& s : all) w.str(s);
}

void get_strings(Reader& r, std::vector<std::string>& all) {
    all.resize(count_of(r));
    for (std::string& s : all) s = r.str();
}

void put_records(Writer& w, const std::vector<Record>& all) {
    w.var(all.size());
    for (const Record& r : all) {
        w.str(r.cxx_name);
        put_desc(w, r.desc);
        w.u32(r.begin);
        w.u32(r.size);
    }
}

void get_records(Reader& r, std::vector<Record>& all) {
    all.resize(count_of(r));
    for (Record& record : all) {
        record.cxx_name = r.str();
        record.desc = get_desc(r);
        record.begin = r.u32();
        record.size = r.u32();
    }
}

void put_shaders(Writer& w, const std::vector<Shader>& all) {
    w.var(all.size());
    for (const Shader& s : all) {
        w.str(s.text);
        w.var(s.payloads.size());
        for (const std::vector<std::byte>& p : s.payloads) w.bytes(p.data(), p.size());
    }
}

void get_shaders(Reader& r, std::vector<Shader>& all) {
    all.resize(count_of(r));
    for (Shader& s : all) {
        s.text = r.str();
        s.payloads.resize(count_of(r));
        for (std::vector<std::byte>& p : s.payloads) p = bytes_of(r);
    }
}

} // namespace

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
    d.fields.resize(count_of(r));
    for (FieldDesc& f : d.fields) {
        f.name = r.str();
        f.offset = r.u32();
        f.size = r.u32();
        f.count = r.u32();
        f.kind = Scalar(r.u8());
        f.delivery = Delivery(r.u8());
    }
    d.source = r.str();
    d.defaults = bytes_of(r);
    return d;
}

bool has_lse() {
#if defined(__aarch64__)
    return getauxval(AT_HWCAP) & HWCAP_ATOMICS;
#else
    return false;
#endif
}

bool agents_own(std::string_view name) { return !name.starts_with("_Z") || name.find(kMangledSession) != std::string_view::npos; }

void put_to_rest(Code& code) {
    code.library = {};
    code.functions = {};
    code.used_records = {};
    code.used_shaders = {};
    std::erase_if(code.names, [](const std::string& name) { return !agents_own(name); });
}

std::string library_processor_problem(const Code& code) {
    if (code.processor != 1 && code.processor != 2) return "invalid code processor";
    if (code.library.empty()) return {};
    const auto& b = code.library;
    if (b.size() < 20 || b[0] != std::byte{0x7f} || b[1] != std::byte{'E'} || b[2] != std::byte{'L'} || b[3] != std::byte{'F'} ||
        b[4] != std::byte{2} || b[5] != std::byte{1}) return "invalid processor library ELF header";
    const unsigned machine = std::to_integer<unsigned>(b[18]) | (std::to_integer<unsigned>(b[19]) << 8);
    if (machine != (code.processor == 1 ? 62u : 183u)) return "library ELF processor does not match recorded processor";
    return {};
}

std::vector<std::byte> encode(const Code& code) {
    Writer w;
    w.u32(code.id);
    w.u32(code.number);
    w.u8(code.processor);
    w.str(code.source);
    w.var(code.edits.size());
    for (const Edit& e : code.edits) {
        w.str(e.name);
        for (uint32_t n : {e.begin, e.size, e.home}) w.u32(n);
        w.str(e.text);
    }
    w.str(code.start);
    w.bytes(code.library.data(), code.library.size());
    put_records(w, code.records);
    put_records(w, code.used_records);
    w.var(code.functions.size());
    for (const Function& f : code.functions) {
        w.str(f.symbol);
        w.str(f.name);
        w.u8(f.takes);
    }
    put_strings(w, code.names);
    put_strings(w, code.declares);
    w.var(code.lines.size());
    for (const Line& l : code.lines) {
        w.str(l.name);
        w.str(l.text);
    }
    w.var(code.uses.size());
    for (const Use& u : code.uses) {
        w.str(u.name);
        w.u32(u.id);
        w.u32(u.number);
    }
    w.var(code.needs.size());
    for (uint32_t id : code.needs) w.u32(id);
    put_shaders(w, code.shaders);
    put_shaders(w, code.used_shaders);
    w.str(code.ipad.error);
    w.bytes(code.ipad.module.data(), code.ipad.module.size());
    w.var(code.ipad.systems.size());
    for (const IPadSystem& s : code.ipad.systems) {
        w.str(s.name);
        w.str(s.symbol);
    }
    w.var(code.ipad.components.size());
    for (const TypeDesc& d : code.ipad.components) put_desc(w, d);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> bytes, Code& code) {
    Reader r(bytes.data(), bytes.size());
    code.id = r.u32();
    code.number = r.u32();
    code.processor = r.u8();
    code.source = r.str();
    code.edits.resize(count_of(r));
    for (Edit& e : code.edits) {
        e.name = r.str();
        for (uint32_t* n : {&e.begin, &e.size, &e.home}) *n = r.u32();
        e.text = r.str();
    }
    code.start = r.str();
    code.library = bytes_of(r);
    get_records(r, code.records);
    get_records(r, code.used_records);
    code.functions.resize(count_of(r));
    for (Function& f : code.functions) {
        f.symbol = r.str();
        f.name = r.str();
        f.takes = r.u8();
    }
    get_strings(r, code.names);
    get_strings(r, code.declares);
    code.lines.resize(count_of(r));
    for (Line& l : code.lines) {
        l.name = r.str();
        l.text = r.str();
    }
    code.uses.resize(count_of(r));
    for (Use& u : code.uses) {
        u.name = r.str();
        u.id = r.u32();
        u.number = r.u32();
    }
    code.needs.resize(count_of(r));
    for (uint32_t& id : code.needs) id = r.u32();
    get_shaders(r, code.shaders);
    get_shaders(r, code.used_shaders);
    code.ipad.error = r.str();
    code.ipad.module = bytes_of(r);
    code.ipad.systems.resize(count_of(r));
    for (IPadSystem& s : code.ipad.systems) {
        s.name = r.str();
        s.symbol = r.str();
    }
    code.ipad.components.resize(count_of(r));
    for (TypeDesc& d : code.ipad.components) d = get_desc(r);
    return !r.failed() && r.done();
}

} // namespace dv::compiler
