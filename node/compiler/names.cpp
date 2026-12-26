#include "compiler/names.hpp"

#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>

namespace dv::compiler {

llvm::Expected<Symbols> symbols_of(llvm::MemoryBufferRef file) {
    using llvm::object::SymbolRef;
    auto object = llvm::object::ObjectFile::createObjectFile(file);
    if (!object) return object.takeError();
    Symbols all;
    for (const SymbolRef& s : llvm::cast<llvm::object::ELFObjectFileBase>(**object).getDynamicSymbolIterators()) {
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
    llvm::Expected<Symbols> symbols = symbols_of((*bytes)->getMemBufferRef());
    if (!symbols) return file + ": " + llvm::toString(symbols.takeError());
    add(symbols->defined);
    return {};
}

void Names::add(const std::vector<std::string>& names) {
    for (const std::string& name : names) names_.insert(name);
}

} // namespace dv::compiler
