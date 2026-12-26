#pragma once
#include <clang/Basic/LangOptions.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// A snippet's text on its way into Clang, and Clang's words on their way back.
namespace dv::compiler {

// Every snippet's declarations sit under this namespace, one nested namespace per snippet: __dv::s1::s2.
constexpr std::string_view kSessionNs = "__dv";
constexpr char kSnippetPrefix = 's';

// What Clang calls a snippet in its messages.
std::string file_name(uint32_t number);

// The #include lines, for global scope, and the rest, with blank lines in their place so it keeps its line numbers.
struct Split {
    std::string includes, body, error;
};
// Only the #include lines that lead the snippet move, so no #if or #define around one changes what it means.
Split split_includes(std::string_view source, uint32_t number);

// A top-level statement's place in the snippet's body: where it starts, and where it ends, its ';' included.
struct StatementSpan {
    size_t begin, end;
};
// The statements alone, each an initializer on its own lines, blank lines kept so messages keep their line numbers.
std::string statements_as_initializers(std::string_view body, const std::vector<StatementSpan>& spans);

// A name without the session's own namespaces.
std::string without_session(std::string_view name);
// Mangled names demangled and the session's namespaces left out, so messages name what the agent wrote.
std::string readable(std::string_view text);

// An error for each brace, parenthesis or bracket the body opens and never closes, and for each brace that closes nothing.
std::string unpaired_brackets(const std::string& body, uint32_t number, const clang::LangOptions& language);

} // namespace dv::compiler
