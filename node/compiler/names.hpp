#pragma once
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>

#include <string>
#include <vector>

namespace dv::compiler {

// What a program or library defines for others, and what it can't do without from them.
struct Symbols {
    std::vector<std::string> defined, needed;
    // Whether other code can be linked against it; a program can't be.
    bool library = false;
};
llvm::Expected<Symbols> symbols_of(llvm::MemoryBufferRef file);

// The functions and variables a snippet can use from outside: what the program that runs it exports, and what started snippets defined.
class Names {
public:
    // The problem, or empty.
    std::string add_exports(const std::string& file);
    void add(const std::vector<std::string>& names);
    bool has(llvm::StringRef name) const { return names_.contains(name); }
    // The files of the libraries that export some of them.
    const std::vector<std::string>& libraries() const { return libraries_; }

private:
    llvm::StringSet<> names_;
    std::vector<std::string> libraries_;
};

} // namespace dv::compiler
