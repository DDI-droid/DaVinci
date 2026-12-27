#include "agent_process/agent_process.hpp"

#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "agent/program.hpp"
#include "agent/protocol.hpp"
#include "agent/wire.hpp"
#include "compiler/compiler.hpp"

namespace dv::agent_process {

namespace {

using namespace code_process;

constexpr const char* kHeaders = "include";
constexpr const char* kClangHeaders = "headers/clang";

// The programs CI hands out carry Clang's headers and DaVinci's beside them; a build tree reads its LLVM's and the source's.
std::string beside_program(const char* name) {
    char program[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", program, sizeof(program));
    const std::string path(program, size_t(n > 0 ? n : 0));
    return path.substr(0, path.rfind('/') + 1) + name;
}

compiler::Settings settings_for(const OpenRequest& request) {
    compiler::Settings s;
    const std::string clang = beside_program(kClangHeaders), davinci = beside_program(kHeaders);
    s.resource_dir = access(clang.c_str(), R_OK) == 0 ? clang : DV_CLANG_RESOURCE_DIR;
    s.include_dirs = access(davinci.c_str(), R_OK) == 0 ? std::vector{davinci} : std::vector<std::string>{DV_CORE_INCLUDE_DIR, DV_NODE_INCLUDE_DIR};
    s.exports = request.exports;
    s.deadline = std::chrono::milliseconds(request.deadline_ms);
    return s;
}

// The board's one session.
class Session {
public:
    void open(const OpenRequest& request) {
        std::string error;
        compiler_ = compiler::Compiler::open(settings_for(request), &error);
        if (!compiler_) quit("no compiler: %s", error.c_str());
    }

    void know(std::span<const std::byte> bytes) {
        compiler::Code code;
        if (!compiler_) return;
        check(compiler::decode(bytes, code) ? compiler_->know({&code, 1}) : "a snippet's saved code is broken");
    }

    void started(bool ok) {
        if (compiler_) check(compiler_->started(ok));
    }

    CompiledCode compile(const CompileRequest& request) {
        if (!compiler_)
            return {request.id, false, "DaVinci compiles the board's code again first, so this was not compiled; send it again: " + problem_ + "\n", {}, true};
        compiler::Compiled c = compiler_->compile(request.source);
        return {request.id, c.ok, std::move(c.diagnostics), c.ok ? compiler::encode(c.code) : std::vector<std::byte>()};
    }

private:
    // A compiler that couldn't take something in is of no more use.
    void check(std::string problem) {
        if (problem.empty()) return;
        problem_ = std::move(problem);
        compiler_.reset();
    }

    std::unique_ptr<compiler::Compiler> compiler_;
    std::string problem_;
};

void answer(Session& session, const Frame& f) {
    const std::span<const std::byte> body = f.body;
    OpenRequest open;
    CompileRequest compile;
    if (f.kind == uint32_t(Msg::Open) && decode(body, open)) session.open(open);
    else if (f.kind == uint32_t(Msg::Know)) session.know(body);
    else if (f.kind == uint32_t(Msg::Started) && body.size() == 1) session.started(body[0] != std::byte(0));
    else if (f.kind == uint32_t(Msg::Compile) && decode(body, compile)) send_frame(kFirstFd, uint32_t(Msg::Code), encode(session.compile(compile)));
    else quit("unexpected frame %u", f.kind);
}

} // namespace

void run_agent_process(int argc, char** argv) {
    begin_program(parse_program_args(argc, argv));
    Session session;
    for (Frame f; recv_frame(kFirstFd, f);) answer(session, f);
    std::_Exit(0);
}

} // namespace dv::agent_process
