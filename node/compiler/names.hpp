#pragma once
#include <llvm/ADT/StringMap.h>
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

// The functions and variables that exist outside a snippet: what the program that runs it exports, and what the snippets it uses define.
class Names {
public:
    // The problem, or empty.
    std::string add_exports(const std::string& file);
    void add(const std::vector<std::string>& names);
    // Those of a C name's that had to take another, as its snippet was compiled again.
    void add_renamed(const std::vector<std::string>& names);
    // The name code calls so has in its library now; empty when it is that one.
    llvm::StringRef renamed(llvm::StringRef name) const {
        const auto now = renamed_.find(name);
        return now == renamed_.end() ? llvm::StringRef() : llvm::StringRef(now->second);
    }
    bool exported(llvm::StringRef name) const { return exports_.contains(name); }
    bool has(llvm::StringRef name) const { return exported(name) || names_.contains(name); }
    // The files of the libraries that export some of them.
    const std::vector<std::string>& libraries() const { return libraries_; }

private:
    llvm::StringSet<> exports_, names_;
    llvm::StringMap<std::string> renamed_;
    std::vector<std::string> libraries_;
};

} // namespace dv::compiler
