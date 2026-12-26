#include "two_processes.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <stdexcept>

#include "davinci/bytes.hpp"
#include "talk.hpp"

namespace test {

namespace {

dv::Writer message(Ask ask) {
    dv::Writer w;
    w.u8(uint8_t(ask));
    return w;
}

} // namespace

CodeProcess::CodeProcess() {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) throw std::runtime_error("no socket");
    const std::string end = std::to_string(ends[1]);
    // Not fork: that would first copy the page tables of all that Clang holds here.
    const pid_t child = vfork();
    if (child == 0) {
        fcntl(ends[1], F_SETFD, 0);
        execl(DV_CODE_PROCESS, DV_CODE_PROCESS, end.c_str(), nullptr);
        _exit(127);
    }
    pid_ = child;
    close(ends[1]);
    socket_ = ends[0];
}

CodeProcess::~CodeProcess() {
    close(socket_);
    if (!pid_) return;
    kill(pid_, SIGKILL);
    waitpid(pid_, nullptr, 0);
}

std::vector<std::byte> CodeProcess::ask(const std::vector<std::byte>& message) {
    std::vector<std::byte> answer;
    if (pid_ && send_message(socket_, message) && receive_message(socket_, answer)) return answer;
    int status = 0;
    if (pid_) waitpid(pid_, &status, 0);
    pid_ = 0;
    throw std::runtime_error(std::string("the code process died: ") + (WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "it ended"));
}

Loader::Started CodeProcess::start(const Code& code) {
    dv::Writer w = message(Ask::Start);
    const std::vector<std::byte> bytes = encode(code);
    w.raw(bytes.data(), bytes.size());
    const std::vector<std::byte> answer = ask(w.buf());
    dv::Reader r(answer);
    const bool ok = r.u8() != 0;
    return {ok, r.str()};
}

int64_t CodeProcess::call(const std::string& function) {
    dv::Writer w = message(Ask::Call);
    w.str(function);
    const std::vector<std::byte> answer = ask(w.buf());
    dv::Reader r(answer);
    const auto value = r.get<int64_t>();
    if (const std::string threw = r.str(); !threw.empty()) throw std::runtime_error(threw);
    return value;
}

std::chrono::steady_clock::time_point CodeProcess::run(const std::string& system) {
    dv::Writer w = message(Ask::Run);
    w.str(system);
    const std::vector<std::byte> answer = ask(w.buf());
    dv::Reader r(answer);
    if (!r.u8()) throw std::runtime_error("no system " + system);
    return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(r.get<int64_t>()));
}

std::vector<std::string> CodeProcess::files() {
    const std::vector<std::byte> answer = ask(message(Ask::Files).buf());
    std::vector<std::string> all;
    for (dv::Reader r(answer); !r.done();) all.push_back(r.str());
    return all;
}

Settings settings() {
    Settings s;
    s.resource_dir = DV_CLANG_RESOURCE_DIR;
    s.include_dirs = {DV_CORE_INCLUDE_DIR, DV_TESTS_DIR};
    s.exports = CodeProcess().files();
    return s;
}

std::unique_ptr<Compiler> open_compiler(const Settings& s) {
    std::string error;
    std::unique_ptr<Compiler> made = Compiler::open(s, &error);
    if (!made) throw std::runtime_error(error);
    return made;
}

std::string TwoProcesses::add(const std::string& source) {
    const Compiled c = compiler->compile(source);
    if (!c.ok) return c.diagnostics.empty() ? "refused without a word" : c.diagnostics;
    const Loader::Started started = code->start(c.code);
    if (started.ok) kept.push_back(c.code);
    const std::string problem = compiler->started(started.ok);
    return started.ok ? problem : started.what;
}

void TwoProcesses::restart_code() {
    code = std::make_unique<CodeProcess>();
    for (const Code& c : kept)
        if (const Loader::Started started = code->start(c); !started.ok) throw std::runtime_error(started.what);
}

} // namespace test
