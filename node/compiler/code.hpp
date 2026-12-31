#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/store.hpp"

// What the process that compiles agents' C++ hands to the process that runs it.
namespace dv::compiler {

#if defined(__aarch64__)
inline constexpr uint8_t kHostProcessor = 2;
#else
inline constexpr uint8_t kHostProcessor = 1;
#endif

// Every snippet's declarations sit under this namespace, which stands so in a mangled name.
inline constexpr std::string_view kSessionNs = "__dv", kMangledSession = "4__dv";

// A struct a snippet defined: its compiler-spelled C++ name, its layout with its definition as source, and where that stands in the snippet.
struct Record {
    std::string cxx_name;
    TypeDesc desc;
    uint32_t begin = 0, size = 0;
};

// A name of an earlier snippet that a later one uses, and which compile of the earlier one that was.
struct Use {
    std::string name;
    uint32_t id = 0, number = 0;
};

// A component's definition as it's compiled now, in place of the one written there: other fields, or the one that stands in the snippet `home`.
struct Edit {
    std::string name;
    uint32_t begin = 0, size = 0, home = 0;
    std::string text;
};

// A macro or a using-directive, which holds in all later snippets too.
struct Line {
    std::string name, text;
};

// A function that can be a system's or an observer's code: its symbol, a name that is the same whenever its snippet is compiled, and how many it takes of a world, an entity and a value.
struct Function {
    std::string symbol, name;
    uint8_t takes = 0;
};

// A shader a snippet brings: its Slang, and what is stored of it, last its record, which names the others.
struct Shader {
    std::string text;
    std::vector<std::vector<std::byte>> payloads;
};

// A system or an observer that a snippet puts into the trees of iPads: its name there, and its function's symbol in the native code; none for a lambda, which only its own snippet can hand in.
struct IPadSystem {
    std::string name, symbol;
};

// What a snippet puts into the trees of iPads: its WebAssembly, what is in it, and the components of agents' code that this uses.
struct IPadCode {
    std::string error;
    std::vector<std::byte> module;
    std::vector<IPadSystem> systems;
    std::vector<TypeDesc> components;
};

// One snippet compiled.
struct Code {
    // Which snippet it is, and which compile: the names it defines contain that number.
    uint32_t id = 0, number = 0;
    uint8_t processor = kHostProcessor;
    std::string source;
    std::vector<Edit> edits;
    // The function that runs its top-level code.
    std::string start;
    // A shared library; none while nothing needs it.
    std::vector<std::byte> library;
    // The structs it defined that can be components, laid out by the compiler.
    std::vector<Record> records;
    // Those of other snippets it can use, as their own code isn't always loaded.
    std::vector<Record> used_records;
    // The functions it defines that can be a system's or an observer's code.
    std::vector<Function> functions;
    // The functions and variables its library defines, for later snippets.
    std::vector<std::string> names;
    // What later snippets can name of it, and what holds in them.
    std::vector<std::string> declares;
    std::vector<Line> lines;
    // What it names of earlier ones, and the snippets without whose library its own doesn't load.
    std::vector<Use> uses;
    std::vector<uint32_t> needs;
    std::vector<Shader> shaders;
    // Those of other snippets it can use: their inline functions can be in its own library.
    std::vector<Shader> used_shaders;
    IPadCode ipad;
};

// A component on the board, and its layout_hash there.
struct Component {
    std::string name;
    uint64_t layout = 0;
};

// Earlier code that doesn't fit what it uses any more, and what Clang says of it.
struct Unfit {
    uint32_t id = 0;
    std::string diagnostics;
};

// Whether a name in a library is agents' own; any other is a header's, and other libraries can have it too.
bool agents_own(std::string_view name);
// Leaves of a snippet what later code can still use: its text, names and shaders, not its library.
void put_to_rest(Code& code);

// As bytes, to send and to save.
std::vector<std::byte> encode(const Code& code);
bool decode(std::span<const std::byte> bytes, Code& code);
// Empty when the recorded processor agrees with the library's ELF header.
std::string library_processor_problem(const Code& code);

// A component or event type's layout.
void put_desc(Writer& w, const TypeDesc& d);
TypeDesc get_desc(Reader& r);

// Whether this processor has arm64's newer atomic instructions; code compiled here then uses them.
bool has_lse();

} // namespace dv::compiler
