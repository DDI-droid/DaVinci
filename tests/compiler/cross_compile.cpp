#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "agent/cross_source.hpp"
#include "agent/protocol.hpp"
#include "agent/wire.hpp"

using namespace dv::code_process;

class AgentChild {
public:
    AgentChild() {
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends)) throw std::runtime_error("no socket");
        const std::string parent = std::to_string(getpid());
        const char* program = std::getenv("DV_CROSS_AGENT");
        if (!program) program = DV_AGENT_PROCESS_BIN;
        pid_ = fork();
        if (pid_ < 0) throw std::runtime_error("no process");
        if (!pid_) {
            if (ends[0] != kAgentSocketFd) close(ends[0]);
            if (ends[1] != kAgentSocketFd) {
                if (dup2(ends[1], kAgentSocketFd) < 0) _exit(126);
                close(ends[1]);
            }
            execl(program, program, "--parent", parent.c_str(), nullptr);
            _exit(127);
        }
        close(ends[1]);
        socket_ = ends[0];
        timeval wait{30, 0};
        if (setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait))) throw std::runtime_error("no socket timeout");
    }
    ~AgentChild() {
        if (socket_ >= 0) close(socket_);
        if (pid_ > 0) { kill(pid_, SIGKILL); waitpid(pid_, nullptr, 0); }
    }
    void select(uint8_t processor) {
        OpenRequest request;
        request.processor = processor;
        request.deadline_ms = 30000;
        request.first_number = 1;
        if (!send_frame(socket_, uint32_t(Msg::Open), encode(request))) throw std::runtime_error("cannot select processor");
    }
    CompiledCode compile(uint64_t id, const std::string& source) {
        if (!send_frame(socket_, uint32_t(Msg::Compile), encode(CompileRequest{id, 0, source}))) throw std::runtime_error("cannot compile");
        Frame frame;
        do {
            if (!recv_frame(socket_, frame)) throw std::runtime_error("compiler did not answer");
        } while (frame.kind == uint32_t(Msg::Compiling));
        CompiledCode result;
        if (frame.kind != uint32_t(Msg::Code) || !decode(frame.body, result)) throw std::runtime_error("bad compiler answer");
        return result;
    }
private:
    pid_t pid_ = 0;
    int socket_ = -1;
};

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    try {
        const std::string arch = argv[1];
        if (arch != "x64" && arch != "arm64") throw std::runtime_error("unknown processor");
        std::ifstream exports(std::string(argv[2]) + "/" + arch + "/exports");
        if (!exports) throw std::runtime_error("missing target exports");
        const uint8_t target = arch == "x64" ? 1 : 2;
        AgentChild child;
        child.select(0);
        const CompiledCode native = child.compile(1, "int broken = no_such_name;\n");
        child.select(target);
        const CompiledCode foreign = child.compile(2, "int broken = no_such_name;\n");
        if (native.ok || foreign.ok || native.diagnostics != foreign.diagnostics)
            throw std::runtime_error("diagnostics differ:\n" + native.diagnostics + "---\n" + foreign.diagnostics);
        child.select(target);
        const CompiledCode made = child.compile(3, kCrossSource);
        if (!made.ok) throw std::runtime_error(made.diagnostics);
        dv::compiler::Code code;
        if (!dv::compiler::decode(made.code, code) || code.library.size() < 20 ||
            std::to_integer<unsigned>(code.library[18]) != (arch == "x64" ? 62u : 183u)) throw std::runtime_error("wrong library processor");
        std::ofstream out(argv[3], std::ios::binary);
        out.write(reinterpret_cast<const char*>(made.code.data()), std::streamsize(made.code.size()));
        if (!out) throw std::runtime_error("cannot write code");
        if (made.target_build.empty()) throw std::runtime_error("missing target code-process build identity");
        std::ofstream build(std::string(argv[3]) + ".build");
        build << made.target_build << '\n';
        if (!build) throw std::runtime_error("cannot write target build identity");
        std::cout << "wrote " << made.code.size() << " bytes; diagnostics match\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
