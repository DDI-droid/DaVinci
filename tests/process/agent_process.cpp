// Takes the agent process's place where Clang isn't installed: the answer to every compile is the code built with the tests.
#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>

#include "agent/protocol.hpp"
#include "agent/wire.hpp"

using namespace dv;
using namespace dv::code_process;

int main() {
    std::ifstream file(DV_AGENT_CODE, std::ios::binary);
    const std::string library{std::istreambuf_iterator<char>(file), {}};
    const auto* bytes = reinterpret_cast<const std::byte*>(library.data());
    compiler::Code code;
    code.start = "dv_start_agent_code";
    code.library.assign(bytes, bytes + library.size());
    for (Frame f; recv_frame(kAgentSocketFd, f);) {
        CompileRequest request;
        if (f.kind != uint32_t(Msg::Compile) || !decode(f.body, request)) continue;
        code.source = request.source;
        send_frame(kAgentSocketFd, uint32_t(Msg::Code), encode(CompiledCode{request.id, true, {}, compiler::encode(code)}));
    }
}
