#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "agent/cross_source.hpp"
#include "compiler/compiler.hpp"

using namespace dv::compiler;

std::unique_ptr<Compiler> open(const Settings& settings) {
    std::string error;
    auto compiler = Compiler::open(settings, &error);
    if (!compiler) throw std::runtime_error(error);
    return compiler;
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    try {
        Settings cross;
        const std::string arch = argv[1], root = std::string(argv[2]) + "/" + arch;
        if (arch != "x64" && arch != "arm64") throw std::runtime_error("unknown processor");
        cross.processor = arch == "x64" ? TargetProcessor::X64 : TargetProcessor::Arm64;
        cross.target_root = argv[2];
        cross.resource_dir = DV_CLANG_RESOURCE_DIR;
        cross.include_dirs = {DV_CORE_INCLUDE_DIR, DV_NODE_INCLUDE_DIR};
        cross.exports = {DV_REAL_CODE_PROCESS, root + "/lib/libstdc++.so.6", root + "/lib/libgcc_s.so.1", root + "/sysroot/lib64/libc.so.6",
                         root + "/sysroot/lib64/libm.so.6", root + "/sysroot/lib64/libpthread.so.0"};
        Settings native = cross;
        native.processor = TargetProcessor::Native;
        native.exports.clear();
        const std::string bad = "int broken = no_such_name;\n";
        const Compiled a = open(native)->compile(bad), b = open(cross)->compile(bad);
        if (a.ok || b.ok || a.diagnostics != b.diagnostics) throw std::runtime_error("diagnostics differ:\n" + a.diagnostics + "---\n" + b.diagnostics);
        const Compiled made = open(cross)->compile(kCrossSource);
        if (!made.ok) throw std::runtime_error(made.diagnostics);
        const std::vector<std::byte> bytes = encode(made.code);
        std::ofstream out(argv[3], std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        if (!out) throw std::runtime_error("cannot write code");
        std::cout << "wrote " << bytes.size() << " bytes; diagnostics match\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
