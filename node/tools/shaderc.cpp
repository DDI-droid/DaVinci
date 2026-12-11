// dv-shaderc: compiles a Slang file as the node does and writes its SPIR-V, each entry point's Metal source, and the
// shader file an app build ships (NAME.shader: the record and that code, which put_shader_file reads).
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "render/slang_compiler.hpp"

namespace {

int usage() {
    std::fprintf(stderr, "usage: dv-shaderc SHADER.slang OUT_DIR [-I SEARCH_PATH]...\n");
    return 2;
}

bool write(const std::filesystem::path& path, const void* data, size_t n) {
    std::ofstream f(path, std::ios::binary);
    f.write(static_cast<const char*>(data), std::streamsize(n));
    return bool(f);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return usage();
    std::filesystem::path input = argv[1], out = argv[2];
    std::vector<std::string> search{input.parent_path().string()};
    for (int i = 3; i < argc; ++i) {
        if (std::string(argv[i]) != "-I" || i + 1 >= argc) return usage();
        search.push_back(argv[++i]);
    }
    std::ifstream f(input);
    if (!f) {
        std::fprintf(stderr, "cannot read %s\n", input.string().c_str());
        return 1;
    }
    std::stringstream src;
    src << f.rdbuf();
    dv::render::SlangCompiler compiler(search);
    std::string error;
    std::string name = input.stem().string();
    std::optional<dv::render::Compiled> c = compiler.compile(name, src.str(), &error);
    if (!c) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::filesystem::create_directories(out);
    bool ok = write(out / (name + ".spv"), c->spirv.data(), c->spirv.size());
    for (size_t i = 0; i < c->shader.entries.size(); ++i)
        ok = ok && write(out / (name + "." + c->shader.entries[i].name + ".metal"), c->msl[i].data(), c->msl[i].size());
    std::vector<std::byte> file = dv::render::shader_file(*c);
    ok = ok && write(out / (name + ".shader"), file.data(), file.size());
    std::printf("%s: %zu entry points, %s\n", name.c_str(), c->shader.entries.size(), c->shader.compilers.c_str());
    return ok ? 0 : 1;
}
