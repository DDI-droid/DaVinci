#include <doctest/doctest.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "agent/played_model.hpp"
#include "node_support.hpp"

using namespace dv;
using namespace node_run;
using namespace std::chrono_literals;

namespace {

struct Terminal {
    int fd = -1;
    pid_t pid = -1;
    std::string output;

    explicit Terminal(const std::string& program) {
        winsize size{24, 80, 0, 0};
        pid = forkpty(&fd, nullptr, nullptr, &size);
        REQUIRE(pid >= 0);
        if (!pid) {
            setenv("TERM", "xterm-256color", 1);
            execl(program.c_str(), program.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    ~Terminal() {
        if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, nullptr, 0); }
        if (fd >= 0) close(fd);
    }
    void send(const std::string& text) { REQUIRE(write(fd, text.data(), text.size()) == ssize_t(text.size())); }
    bool sees(const std::string& text) {
        return within(kPatience, [&] {
            char bytes[4096];
            for (ssize_t n; (n = read(fd, bytes, sizeof(bytes))) > 0;) output.append(bytes, size_t(n));
            return output.find(text) != std::string::npos;
        });
    }
    bool exits() {
        return within(kPatience, [&] {
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) != pid) return false;
            pid = -1;
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        });
    }
};

} // namespace

TEST_CASE("agent view terminal: live answer and navigation leave the node running") {
    ScratchDir dir;
    Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string board = dir.path + "/board";
    const std::string bin = dir.path + "/bin";
    std::filesystem::create_directories(bin);
    std::filesystem::copy_file(DV_NODE, bin + "/davinci-node");
    std::filesystem::create_symlink(DV_PLAYED_AGENT_PROCESS, bin + "/davinci-agent-process");
    Node node(board, dir.path + "/node.log", kCompileMs, {}, {}, bin + "/davinci-node");
    REQUIRE(within(kPatience, [&] { return std::filesystem::exists(code_process::cli_socket(board)); }));

    agents::ModelScript script;
    script.gate_file = dir.path + "/gate";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "streamed"}, {0, agents::ModelEventKind::Text, {}, " answer", 1}}};
    const auto bytes = agents::encode_script(script);
    std::ostringstream source;
    source << "#include \"agent/api.hpp\"\n#include \"agent/agents.hpp\"\n#include \"davinci/payloads.hpp\"\n"
              "dv::code_process::once([](dv::World& w) {\n"
              "  static const unsigned char script[] = {";
    for (std::byte byte : bytes) source << unsigned(byte) << ',';
    source << "};\n  dv::Id main;\n"
              "  w.query<const dv::agents::Identity>().each([&](dv::Id id, const dv::agents::Identity& a) { if (!a.ipad) main = id; });\n"
              "  if (!main) return;\n"
              "  auto identity = *w.get<dv::agents::Identity>(main);\n"
              "  identity.model = w.payloads().put(script, sizeof(script), w.step_number());\n"
              "  w.set(main, identity);\n"
              "  dv::agents::Identity other{}; __builtin_memcpy(other.name, \"other\", 6);\n"
              "  w.create(main, other);\n"
              "  dv::agents::send(w, main, {}, \"question\");\n"
              "});\n";
    const Run configured = clang(board, "", source.str());
    REQUIRE_MESSAGE(configured.code == 0, configured.output);

    Terminal terminal(DV_VIEW);
    REQUIRE(terminal.sees("DaVinci Engine"));
    terminal.send("x");
    terminal.send("/main\r");
    REQUIRE(terminal.sees("Boards"));
    terminal.send("\r");
    REQUIRE(terminal.sees("streamed"));
    std::ofstream(script.gate_file) << 1;
    REQUIRE(terminal.sees("answer"));
    terminal.send("/agents\r");
    REQUIRE(terminal.sees("Agents"));
    REQUIRE(terminal.sees("other"));
    terminal.output.clear();
    terminal.send("\x1b[B\r");
    REQUIRE(terminal.sees("other"));
    terminal.output.clear();
    terminal.send("\x1b");
    REQUIRE(terminal.sees("Agents"));
    terminal.send("\x03");
    REQUIRE(terminal.exits());
    CHECK(kill(node.pid, 0) == 0);
}
