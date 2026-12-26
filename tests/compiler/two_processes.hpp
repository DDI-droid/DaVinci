#pragma once
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"
#include "compiler/loader.hpp"

// Agents' code goes from this process, which compiles it, to another, which runs it.
namespace test {

using namespace dv::compiler;

// The process that runs code. Asking it for something throws std::runtime_error when it died.
class CodeProcess {
public:
    CodeProcess();
    ~CodeProcess();
    CodeProcess(const CodeProcess&) = delete;
    CodeProcess& operator=(const CodeProcess&) = delete;

    Loader::Started start(const Code& code);
    // What an extern "C" int64_t function returns; throws what it threw.
    int64_t call(const std::string& function);
    // Runs a system; the time it began, on the machine's steady clock.
    std::chrono::steady_clock::time_point run(const std::string& system);
    // The program and libraries it consists of.
    std::vector<std::string> files();
    pid_t pid() const { return pid_; }

private:
    std::vector<std::byte> ask(const std::vector<std::byte>& message);

    int socket_ = -1;
    pid_t pid_ = 0;
};

// A compiler for code that such a process runs.
Settings settings();
std::unique_ptr<Compiler> open_compiler(const Settings& s = settings());

// One of each, and what has started.
struct TwoProcesses {
    std::unique_ptr<Compiler> compiler = open_compiler();
    std::unique_ptr<CodeProcess> code = std::make_unique<CodeProcess>();
    std::vector<Code> kept;

    // Compiles a snippet, starts it and tells the compiler. What went wrong, or empty.
    std::string add(const std::string& source);
    // A fresh process for the code, after a crash.
    void restart_code();
};

} // namespace test
