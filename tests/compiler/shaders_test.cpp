#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>

#include "two_processes.hpp"

// The shaders agents' code brings as text; what compiles them here only keeps what it was asked, and refuses text that says "broken".
using namespace test;

namespace {

constexpr const char* kHeaders = "#include \"compiler/api.hpp\"\n";

std::vector<std::byte> bytes_of(const std::string& s) {
    std::vector<std::byte> out(s.size());
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

std::unique_ptr<Compiler> open_with_shaders() {
    Settings s = settings();
    s.shader = [](const ShaderSource& source, Shader& made) -> std::string {
        const std::string at = source.file + ":" + std::to_string(source.line);
        if (source.text.find("broken") != std::string::npos) return at + ": the shader is broken\n";
        made = {source.text, {bytes_of("code of " + at), bytes_of("record of " + at)}};
        return {};
    };
    return open_compiler(s);
}

// The shaders a snippet brings, sorted, each as its text and its last payload.
std::string brought(const Compiled& c) {
    std::vector<std::string> all;
    for (const Shader& s : c.code.shaders) {
        REQUIRE(s.payloads.size() == 2);
        const std::vector<std::byte>& record = s.payloads.back();
        all.push_back(s.text + ": " + std::string(reinterpret_cast<const char*>(record.data()), record.size()) + "\n");
    }
    std::sort(all.begin(), all.end());
    std::string out;
    for (const std::string& s : all) out += s;
    return out;
}

} // namespace

TEST_CASE("shaders: each text that code gives shader() is compiled with the code, wherever the call stands, and once") {
    const std::unique_ptr<Compiler> compiler = open_with_shaders();
    const Compiled c = compiler->compile(std::string(kHeaders) + "using dv::code_process::shader;\n"
                                                                 "constexpr const char* kNamed = R\"(named\ntext)\";\n"
                                                                 "const char kArray[] = \"array\";\n"
                                                                 "template <class T> dv::Hash128 generic(T& w) { return shader(w, \"generic\"); }\n"
                                                                 "test::system(\"draw\", [](dv::World& w) {\n"
                                                                 "    shader(w, \"direct\");\n"
                                                                 "    shader(w, kNamed);\n"
                                                                 "    shader(w, kArray);\n"
                                                                 "    shader(w, \"direct\");\n"
                                                                 "    generic(w);\n"
                                                                 "});\n");
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    CHECK(brought(c) == "array: record of snippet-1:5\ndirect: record of snippet-1:8\ngeneric: record of snippet-1:6\nnamed\ntext: record of snippet-1:3\n");
    std::vector<std::byte> sent = encode(c.code);
    Code back;
    REQUIRE(decode(sent, back));
    CHECK(back.shaders.size() == c.code.shaders.size());
}

TEST_CASE("shaders: code whose shader doesn't compile is refused with the shader's error, and the next code goes on from the one before") {
    const std::unique_ptr<Compiler> compiler = open_with_shaders();
    REQUIRE(compiler->compile("int earlier = 1;\n").ok);
    REQUIRE(compiler->started(true) == "");
    const Compiled broken = compiler->compile(std::string(kHeaders) + "dv::Hash128 made(dv::World& w) {\n    return dv::code_process::shader(w, \"broken\");\n}\n");
    CHECK_FALSE(broken.ok);
    CHECK(broken.diagnostics.find("snippet-2:3: the shader is broken") != std::string::npos);
    CHECK(compiler->compile("int later = earlier;\n").ok);
}

TEST_CASE("shaders: a text the compiler can't see is an error where the call stands") {
    const std::unique_ptr<Compiler> compiler = open_with_shaders();
    const Compiled c = compiler->compile(std::string(kHeaders) + "dv::Hash128 made(dv::World& w, const char* text) {\n    return dv::code_process::shader(w, text);\n}\n");
    CHECK_FALSE(c.ok);
    CHECK_MESSAGE(c.diagnostics.find("snippet-1:3:40: error: ") != std::string::npos, c.diagnostics);
    CHECK_MESSAGE(c.diagnostics.find("string literal") != std::string::npos, c.diagnostics);
}
