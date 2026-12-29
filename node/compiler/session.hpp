#pragma once
#include <clang/AST/Decl.h>
#include <clang/Interpreter/Interpreter.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "compiler/compiler.hpp"
#include "compiler/ipad.hpp"
#include "compiler/names.hpp"
#include "compiler/text.hpp"

namespace dv::compiler {

// What a snippet's text can mean of earlier snippets: their names, and the macros and using-directives that hold in it.
struct Outside {
    std::map<std::string, Use> names;
    std::vector<Line> lines;
};

// Clang-REPL with the headers and the snippets it was given. It gets no execution engine, so nothing can run in it.
class Session {
public:
    using Modules = std::vector<std::unique_ptr<llvm::Module>>;
    // Which snippet defines a name of a library; 0 when none does.
    using Owner = std::function<uint32_t(const std::string&)>;

    static std::unique_ptr<Session> open(const Settings& settings, std::string* error);

    bool has_headers(const Code& code) const;
    // Reads the headers a snippet includes, each of them once. The problem, or empty.
    std::string read_headers(const Code& code, const std::vector<Line>& lines);
    // Takes in a compiled snippet for its names, after those it uses; no code is made. The problem, or empty.
    std::string take(Code code, const Outside& outside);
    bool has(uint32_t number) const { return taken_.contains(number); }
    // What a library already makes of the variables that every snippet has one of.
    void made(const std::vector<std::string>& names);

    // Parses a snippet into `parts` and fills in what it defines and uses, as far as it got; false when it doesn't compile.
    bool parse(Code& code, const Outside& outside, Modules* parts);
    // Makes a parsed snippet's library. It leaves this session unfit for more, so it belongs in a forked child.
    bool link(Code& code, Modules parts, const Names& names, const Owner& owner);
    // What the parsed snippet puts into the trees of iPads, and the text of any that it took in or parsed, as that code has it.
    const std::vector<IPadCall>& ipad_calls() const { return ipad_calls_; }
    const IPadText& ipad_text(uint32_t number) const { return ipad_texts_.at(number); }
    // Past its limit of errors Clang 18 may go on for ever, so `answer` must not return.
    void at_error_limit(std::function<void(const std::string&)> answer);
    // What Clang said about the last snippet.
    std::string messages() const { return messages(false); }

    std::unordered_set<std::string> names_in(const std::string& text) const;

private:
    class Messages;
    class Elsewhere;
    class Macros;

    std::string lines_now(const std::vector<Line>& lines);
    bool read_new_headers(const std::string& includes, const std::vector<Line>& lines, Modules* parts);
    const clang::TranslationUnitDecl* input(const std::string& code, Modules* parts);
    void look_over(Code& code, clang::NamespaceDecl* snippet, bool whole);
    IPadText as_ipad_text(const Code& code, const Outside& outside, const std::vector<StatementSpan>& statements);
    std::string messages(bool at_limit) const;

    std::string said_;
    llvm::raw_string_ostream said_stream_{said_};
    // Clang owns these three.
    Messages* messages_ = nullptr;
    Elsewhere* elsewhere_ = nullptr;
    Macros* macros_ = nullptr;
    std::unique_ptr<clang::Interpreter> clang_;
    // The #include lines it has read, and the snippets' macros as they stand.
    std::set<std::string> headers_;
    std::map<std::string, std::string> macros_now_;
    // Each compile it has taken in, by number.
    std::map<uint32_t, clang::NamespaceDecl*> taken_;
    // The snippet being parsed, and where its text starts in what Clang gets.
    Code* now_ = nullptr;
    uint32_t number_ = 0;
    Split split_;
    size_t body_at_ = 0;
    std::vector<ShaderSource> shaders_;
    std::vector<IPadCall> ipad_calls_;
    std::map<uint32_t, IPadText> ipad_texts_;
    decltype(Settings::shader) compile_shader_;
};

} // namespace dv::compiler
