#pragma once
#include <clang/Basic/LangOptions.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "compiler/code.hpp"

// A snippet's text on its way into Clang, and Clang's words on their way back.
namespace dv::compiler {

// Each compile of a snippet has a namespace of its own, twice nested: __dv::s7::s7.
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

// The rest without them, which keeps its lines.
std::string without_statements(std::string body, const std::vector<StatementSpan>& spans);

// A snippet as it's compiled, its edits made.
Split text_of(const Code& code);
// Puts another text in place of a definition of `code`; the lines after it keep their numbers.
void replace_definition(Code& code, const Record& definition, uint32_t home, std::string text);
// How any code names a struct that a snippet defines.
std::string whole_name(const Record& defined);
// What stands in place of a definition whose component is defined elsewhere.
std::string alias_of(const Record& elsewhere);
// Where a place in the edited text was before.
uint32_t place_before(const std::vector<Edit>& edits, uint32_t at);
// What a text can mean of code before it: its identifiers, operators and literals' suffixes, as Clang writes them.
std::unordered_set<std::string> names_in(const std::string& text, const clang::LangOptions& language);

// A name without the session's own namespaces.
std::string without_session(std::string_view name);
// Mangled names demangled and the session's namespaces left out, so messages name what the agent wrote.
std::string readable(std::string_view text);

// An error for each brace, parenthesis or bracket the body opens and never closes, and for each brace that closes nothing.
std::string unpaired_brackets(const std::string& body, uint32_t number, const clang::LangOptions& language);

} // namespace dv::compiler
