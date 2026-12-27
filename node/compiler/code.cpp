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

std::vector<std::byte> encode(const Code& code) {
    Writer w;
    w.u32(code.number);
    w.str(code.source);
    w.str(code.start);
    w.bytes(code.library.data(), code.library.size());
    w.var(code.records.size());
    for (const Record& r : code.records) {
        w.str(r.cxx_name);
        put_desc(w, r.desc);
    }
    w.var(code.functions.size());
    for (const Function& f : code.functions) {
        w.str(f.symbol);
        w.str(f.name);
        w.u8(f.takes);
    }
    w.var(code.names.size());
    for (const std::string& name : code.names) w.str(name);
    return std::move(w.buf());
}

bool decode(std::span<const std::byte> bytes, Code& code) {
    Reader r(bytes.data(), bytes.size());
    code.number = r.u32();
    code.source = r.str();
    code.start = r.str();
    code.library = bytes_of(r);
    code.records.resize(count_of(r));
    for (Record& record : code.records) {
        record.cxx_name = r.str();
        record.desc = get_desc(r);
    }
    code.functions.resize(count_of(r));
    for (Function& f : code.functions) {
        f.symbol = r.str();
        f.name = r.str();
        f.takes = r.u8();
    }
    code.names.resize(count_of(r));
    for (std::string& name : code.names) name = r.str();
    return !r.failed() && r.done();
}

} // namespace dv::compiler
