#pragma once
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>

#include <string>
#include <utility>
#include <vector>

namespace dv::compiler {

// What stands between a C name and the number of its snippet's compile, where that was compiled again.
constexpr char kMark = '.';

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
    // Of any snippet that is loaded, also one that this doesn't use.
    void add_loaded(const std::vector<std::string>& names);
    bool loaded(llvm::StringRef name) const { return loaded_.contains(name); }
    // What a C name defined now gets behind it, where loaded code defines it too: that has to run on beside this.
    void set_mark(std::string mark) { mark_ = std::move(mark); }
    const std::string& mark() const { return mark_; }
    // What the C name that code calls so is in its library; empty when it is that one.
    llvm::StringRef renamed(llvm::StringRef name) const {
        const auto now = renamed_.find(name);
        return now == renamed_.end() ? llvm::StringRef() : llvm::StringRef(now->second);
    }
    bool exported(llvm::StringRef name) const { return exports_.contains(name); }
    bool has(llvm::StringRef name) const { return exported(name) || names_.contains(name); }
    // The files of the libraries that export some of them.
    const std::vector<std::string>& libraries() const { return libraries_; }

private:
    llvm::StringSet<> exports_, names_, loaded_;
    std::string mark_;
    llvm::StringMap<std::string> renamed_;
    std::vector<std::string> libraries_;
};

} // namespace dv::compiler
