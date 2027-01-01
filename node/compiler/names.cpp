#include "compiler/names.hpp"

#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>

namespace dv::compiler {

llvm::Expected<Symbols> symbols_of(llvm::MemoryBufferRef file) {
    using llvm::object::SymbolRef;
    auto object = llvm::object::ObjectFile::createObjectFile(file);
    if (!object) return object.takeError();
    const auto& elf = llvm::cast<llvm::object::ELF64LEObjectFile>(**object);
    auto entries = elf.getELFFile().dynamicEntries();
    if (!entries) return entries.takeError();
    Symbols all;
    for (const auto& entry : *entries) all.library |= entry.getTag() == llvm::ELF::DT_SONAME;
    for (const SymbolRef& s : elf.getDynamicSymbolIterators()) {
        const uint32_t flags = llvm::cantFail(s.getFlags());
        const bool elsewhere = flags & SymbolRef::SF_Undefined;
        if (elsewhere && (flags & SymbolRef::SF_Weak)) continue;
        (elsewhere ? all.needed : all.defined).push_back(llvm::cantFail(s.getName()).str());
    }
    return all;
}

std::string Names::add_exports(const std::string& file) {
    auto bytes = llvm::MemoryBuffer::getFile(file);
    if (!bytes) return file + ": " + bytes.getError().message();
    llvm::StringRef text = (*bytes)->getBuffer();
    if (text.consume_front("DV_EXPORTS_V2\n")) {
        auto [build, rest] = text.split('\n');
        if (!build.consume_front("build ") || build.size() != 40 || build.find_first_not_of("0123456789abcdef") != llvm::StringRef::npos)
            return file + ": invalid build identity";
        text = rest;
        if (text.empty()) return file + ": empty exports manifest";
        while (!text.empty()) {
            const auto [line, rest] = text.split('\n');
            if (!line.empty()) exports_.insert(line);
            text = rest;
        }
        return {};
    }
    llvm::Expected<Symbols> symbols = symbols_of((*bytes)->getMemBufferRef());
    if (!symbols) return file + ": " + llvm::toString(symbols.takeError());
    for (const std::string& name : symbols->defined) exports_.insert(name);
    if (symbols->library) libraries_.push_back(file);
    return {};
}

void Names::add_loaded(const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        loaded_.insert(name);
        if (const size_t end = name.rfind(kMark); !name.starts_with("_Z") && end != std::string::npos) renamed_[name.substr(0, end)] = name;
    }
}

void Names::add(const std::vector<std::string>& names) {
    for (const std::string& name : names) names_.insert(name);
}

} // namespace dv::compiler
