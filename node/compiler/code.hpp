#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/store.hpp"

// What the process that compiles agents' C++ hands to the process that runs it.
namespace dv::compiler {

// A struct a snippet defined: its compiler-spelled C++ name and its layout, with its definition as source.
struct Record {
    std::string cxx_name;
    TypeDesc desc;
};

// A function that can be a system's or an observer's code: its symbol, a name that is the same whenever its snippet is compiled, and how many it takes of a world, an entity and a value.
struct Function {
    std::string symbol, name;
    uint8_t takes = 0;
};

// One snippet compiled.
struct Code {
    // Its place in the session; the names it defines contain it.
    uint32_t number = 0;
    std::string source;
    // The function that runs its top-level code.
    std::string start;
    // A shared library.
    std::vector<std::byte> library;
    // The structs it defined that can be components, laid out by the compiler.
    std::vector<Record> records;
    // The functions it defines that can be a system's or an observer's code.
    std::vector<Function> functions;
    // The functions and variables it defines, for later snippets.
    std::vector<std::string> names;
};

// As bytes, to send and to save.
std::vector<std::byte> encode(const Code& code);
bool decode(std::span<const std::byte> bytes, Code& code);

// A component or event type's layout.
void put_desc(Writer& w, const TypeDesc& d);
TypeDesc get_desc(Reader& r);

// Whether this processor has arm64's newer atomic instructions; code compiled here then uses them.
bool has_lse();

} // namespace dv::compiler
