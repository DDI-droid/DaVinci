#pragma once
#include <clang/AST/Decl.h>
#include <clang/Interpreter/Interpreter.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "compiler/compiler.hpp"
#include "compiler/names.hpp"
#include "compiler/text.hpp"

namespace dv::compiler {

// Clang-REPL with every snippet taken in so far. It gets no execution engine, so nothing can run in it.
class Session {
public:
    static std::unique_ptr<Session> open(const Settings& settings, std::string* error);

    // Takes in a snippet for its names; no code is made. The problem, or empty.
    std::string take(uint32_t number, std::string_view source);
    // Makes a snippet's code. It leaves this session unfit for more, so it belongs in a forked child.
    Compiled compile(uint32_t number, std::string_view source, const Names& names);
    // At its limit of errors Clang 18 goes on for ever if a brace isn't closed, so `answer` gets what there is to say and doesn't return.
    void at_error_limit(std::function<void(const std::string&)> answer);

private:
    class Messages;
    using Modules = std::vector<std::unique_ptr<llvm::Module>>;

    bool parse(uint32_t number, std::string_view source, Modules* parts, std::vector<Record>* records);
    const clang::TranslationUnitDecl* input(const std::string& code, Modules* parts);
    std::string messages() const;

    std::string said_;
    llvm::raw_string_ostream said_stream_{said_};
    // Clang owns it.
    Messages* messages_ = nullptr;
    std::unique_ptr<clang::Interpreter> clang_;
    // The namespace the next snippet nests in.
    std::string path_{kSessionNs};
    // The snippet being parsed.
    uint32_t number_ = 0;
    Split split_;
};

} // namespace dv::compiler
