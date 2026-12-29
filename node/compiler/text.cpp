#include "compiler/text.hpp"

#include <clang/Basic/SourceLocation.h>
#include <clang/Lex/Lexer.h>
#include <llvm/Demangle/Demangle.h>

#include <algorithm>
#include <cctype>

namespace dv::compiler {

namespace {

constexpr std::string_view kIncludeDirective = "#include";

std::string_view trimmed(std::string_view line) {
    size_t at = line.find_first_not_of(" \t\r");
    return at == std::string_view::npos ? std::string_view{} : line.substr(at);
}

bool is_include(std::string_view line) { return trimmed(line).starts_with(kIncludeDirective); }

bool is_blank_or_comment(std::string_view line) {
    std::string_view t = trimmed(line);
    return t.empty() || t.starts_with("//");
}

// The bracket a token opens, or the one it closes; 0 for any other token.
char opened_by(const clang::Token& t) { return t.is(clang::tok::l_brace) ? '{' : t.is(clang::tok::l_paren) ? '(' : t.is(clang::tok::l_square) ? '[' : 0; }
char closed_by(const clang::Token& t) { return t.is(clang::tok::r_brace) ? '{' : t.is(clang::tok::r_paren) ? '(' : t.is(clang::tok::r_square) ? '[' : 0; }

} // namespace

std::string file_name(uint32_t number) { return "snippet-" + std::to_string(number); }

Split split_includes(std::string_view source, uint32_t number) {
    Split s;
    bool leading = true;
    for (uint32_t line_no = 1; !source.empty(); ++line_no) {
        size_t nl = source.find('\n');
        std::string_view line = source.substr(0, nl);
        source = nl == std::string_view::npos ? std::string_view{} : source.substr(nl + 1);
        leading = leading && (is_include(line) || is_blank_or_comment(line));
        if (is_include(line) && !leading) {
            s.error = file_name(number) + ":" + std::to_string(line_no) + ": #include lines go at the top of a snippet, before any code or other directive\n";
            return s;
        }
        if (is_include(line)) {
            s.includes.append(line).push_back('\n');
            s.body.push_back('\n');
        } else {
            s.body.append(line).push_back('\n');
        }
    }
    return s;
}

std::string statements_as_initializers(std::string_view body, const std::vector<StatementSpan>& spans) {
    std::string out;
    size_t at = 0, n = 0;
    for (const StatementSpan& sp : spans) {
        for (char c : body.substr(at, sp.begin - at))
            if (c == '\n') out.push_back('\n');
        out += "[[maybe_unused]] static const int dv_statement_" + std::to_string(n++) + " = ([] { ";
        out.append(body.substr(sp.begin, sp.end - sp.begin));
        out += " }(), 0);";
        at = sp.end;
    }
    return out;
}

std::string without_statements(std::string body, const std::vector<StatementSpan>& spans) {
    for (const StatementSpan& s : spans)
        std::replace_if(body.begin() + ptrdiff_t(s.begin), body.begin() + ptrdiff_t(s.end), [](char c) { return c != '\n'; }, ' ');
    return body;
}

Split text_of(const Code& code) {
    Split s = split_includes(code.source, code.number);
    for (auto e = code.edits.rbegin(); e != code.edits.rend(); ++e) s.body.replace(e->begin, e->size, e->text);
    return s;
}

void replace_definition(Code& code, const Record& definition, uint32_t home, std::string text) {
    const std::string body = split_includes(code.source, code.number).body;
    const size_t end = definition.begin + definition.size;
    const auto line = 1 + std::count(body.begin(), body.begin() + ptrdiff_t(end), '\n');
    text += "\n#line " + std::to_string(line) + "\n";
    std::erase_if(code.edits, [&](const Edit& e) { return e.begin == definition.begin; });
    const auto after = std::find_if(code.edits.begin(), code.edits.end(), [&](const Edit& e) { return e.begin > definition.begin; });
    code.edits.insert(after, {definition.desc.name, definition.begin, definition.size, home, std::move(text)});
}

std::string whole_name(const Record& defined) {
    constexpr std::string_view kUnnamed = "(anonymous namespace)::";
    std::string name = "::" + defined.cxx_name;
    for (size_t at; (at = name.find(kUnnamed)) != std::string::npos;) name.erase(at, kUnnamed.size());
    return name;
}

std::string alias_of(const Record& elsewhere) {
    const std::string there = whole_name(elsewhere);
    return "using " + there.substr(there.rfind(':') + 1) + " = " + there;
}

uint32_t place_before(const std::vector<Edit>& edits, uint32_t at) {
    for (const Edit& e : edits) {
        if (at < e.begin + e.text.size()) break;
        at = at - uint32_t(e.text.size()) + e.size;
    }
    return at;
}

std::unordered_set<std::string> names_in(const std::string& text, const clang::LangOptions& language) {
    using namespace clang::tok;
    std::unordered_set<std::string> names;
    clang::Lexer lexer(clang::SourceLocation(), language, text.data(), text.data(), text.data() + text.size());
    for (clang::Token t; lexer.LexFromRawLexer(t), t.isNot(eof);) {
        const std::string_view spelled = std::string_view(text).substr(lexer.getCurrentBufferOffset() - t.getLength(), t.getLength());
        if (t.is(raw_identifier)) names.emplace(spelled);
        if (const char* punctuation = getPunctuatorSpelling(t.getKind())) names.insert(std::string("operator") + punctuation);
        // C++20 makes these of others.
        if (t.is(exclaimequal)) names.insert("operator==");
        if (t.isOneOf(less, lessequal, greater, greaterequal)) names.insert("operator<=>");
        if (!t.isLiteral()) continue;
        const size_t quote = spelled.find_last_of("\"'"), suffix = spelled.find('_', quote == std::string_view::npos ? 0 : quote);
        if (suffix != std::string_view::npos) names.insert("operator\"\"" + std::string(spelled.substr(suffix)));
    }
    return names;
}

std::string without_session(std::string_view name) {
    std::string out;
    size_t i = 0;
    while (i < name.size()) {
        if (name.substr(i).starts_with(kSessionNs) && name.substr(i + kSessionNs.size()).starts_with("::")) {
            size_t j = i + kSessionNs.size() + 2;
            for (;;) {
                size_t k = j;
                if (k < name.size() && name[k] == kSnippetPrefix) {
                    ++k;
                    while (k < name.size() && std::isdigit(static_cast<unsigned char>(name[k]))) ++k;
                }
                if (k > j + 1 && name.substr(k).starts_with("::")) j = k + 2;
                else break;
            }
            i = j;
            continue;
        }
        out.push_back(name[i++]);
    }
    return out;
}

std::string readable(std::string_view text) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        bool starts = text.substr(i).starts_with("_Z") && (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])));
        if (!starts) {
            out.push_back(text[i++]);
            continue;
        }
        size_t j = i;
        while (j < text.size() && (std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '_' || text[j] == '.' || text[j] == '$')) ++j;
        out += llvm::demangle(std::string(text.substr(i, j - i)));
        i = j;
    }
    return without_session(out);
}

std::string unpaired_brackets(const std::string& body, uint32_t number, const clang::LangOptions& language) {
    struct Place {
        char bracket;
        size_t at;
    };
    std::vector<Place> open, unpaired;
    clang::Lexer lexer(clang::SourceLocation(), language, body.data(), body.data(), body.data() + body.size());
    for (clang::Token t; lexer.LexFromRawLexer(t), t.isNot(clang::tok::eof);) {
        const size_t at = lexer.getCurrentBufferOffset() - t.getLength();
        if (const char bracket = opened_by(t)) open.push_back({bracket, at});
        const auto partner = std::find_if(open.rbegin(), open.rend(), [&](const Place& o) { return o.bracket == closed_by(t); });
        if (partner == open.rend()) {
            if (t.is(clang::tok::r_brace)) unpaired.push_back({'}', at});
            continue;
        }
        // Whatever was opened after its partner was forgotten.
        unpaired.insert(unpaired.end(), partner.base(), open.end());
        open.erase(partner.base() - 1, open.end());
    }
    unpaired.insert(unpaired.end(), open.begin(), open.end());
    std::sort(unpaired.begin(), unpaired.end(), [](const Place& a, const Place& b) { return a.at < b.at; });
    std::string errors;
    for (const Place& p : unpaired) {
        const auto line = 1 + std::count(body.begin(), body.begin() + ptrdiff_t(p.at), '\n');
        const size_t line_start = body.rfind('\n', p.at) + 1;
        errors += file_name(number) + ":" + std::to_string(line) + ":" + std::to_string(p.at - line_start + 1) + ": error: ";
        errors += p.bracket == '}' ? "extraneous closing brace ('}')\n" : std::string("this '") + p.bracket + "' is never closed\n";
    }
    return errors;
}

} // namespace dv::compiler
