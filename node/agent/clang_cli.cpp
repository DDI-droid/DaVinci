// davinci-clang: the harness's one tool. Sends C++ to a board's session on the node and prints what compiling it did.
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <optional>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "agent/protocol.hpp"
#include "agent/wire.hpp"

namespace {

using namespace dv::agent;

constexpr const char* kUsage =
    "usage: davinci-clang (--board DIR | --socket PATH) [--agent N] [--retire | --status] [FILE | -]\n"
    "  Compiles FILE (or standard input) into the board's session and prints Clang's messages.\n"
    "  --retire starts a fresh session with the same snippets and waits until it has taken over.\n"
    "  --status prints the agent process's state, the session, and what happened since the last look.\n";

constexpr int kNoNode = 2;

struct Options {
    std::string socket, file = "-";
    uint16_t agent = 0;
    bool retire = false, status = false;
};

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(kNoNode);
}

uint16_t agent_number(const std::string& v) {
    uint16_t n = 0;
    auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (ec != std::errc() || end != v.data() + v.size()) usage();
    return n;
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto value = [&] {
            if (i + 1 >= argc) usage();
            return std::string(argv[++i]);
        };
        if (k == "--board") o.socket = cli_socket(value());
        else if (k == "--socket") o.socket = value();
        else if (k == "--agent") o.agent = agent_number(value());
        else if (k == "--retire") o.retire = true;
        else if (k == "--status") o.status = true;
        else if (k == "--help" || k == "-h") usage();
        else o.file = k;
    }
    if (o.socket.empty()) usage();
    return o;
}

// The whole file, or standard input; nothing when it cannot be read.
std::optional<std::string> read_source(const std::string& file) {
    std::ostringstream s;
    if (file == "-") {
        s << std::cin.rdbuf();
        return s.str();
    }
    std::ifstream in(file);
    if (!in) return std::nullopt;
    s << in.rdbuf();
    if (in.bad()) return std::nullopt;
    return s.str();
}

int connect_to(const std::string& path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return -1;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

// One request and its answer; false when the node closed the connection or answered something else. A node that turns
// the client away writes why and closes, maybe before the request is sent, so the answer is read either way.
template <class Answer> bool ask(int fd, Msg kind, std::span<const std::byte> body, Msg want, Answer& out) {
    Frame f;
    bool sent = send_frame(fd, uint32_t(kind), body);
    bool got = recv_frame(fd, f);
    if (got && (f.kind == uint32_t(Msg::Busy) || f.kind == uint32_t(Msg::Off))) {
        std::fprintf(stderr, "davinci-clang: %.*s\n", int(f.body.size()), reinterpret_cast<const char*>(f.body.data()));
        return false;
    }
    bool ok = sent && got && f.kind == uint32_t(want) && decode(f.body, out);
    if (!ok) std::fputs("davinci-clang: the node closed the connection\n", stderr);
    return ok;
}

int compile(int fd, const Options& o, const std::string& source) {
    CompileResult r;
    if (!ask(fd, Msg::Compile, encode(CompileRequest{0, o.agent, source}), Msg::Compiled, r)) return kNoNode;
    std::fputs(r.output.c_str(), stdout);
    std::fputs(r.diagnostics.c_str(), stderr);
    return r.ok ? 0 : 1;
}

int retire(int fd) {
    LoadResult r;
    if (!ask(fd, Msg::Retire, {}, Msg::Retired, r)) return kNoNode;
    std::fputs(r.diagnostics.c_str(), stderr);
    std::printf("fresh session: %u snippets loaded, %u failed\n", r.loaded, r.failed);
    return r.failed ? 1 : 0;
}

int status(int fd, const Options& o) {
    StatusReport s;
    if (!ask(fd, Msg::Ask, encode(AskRequest{o.agent}), Msg::Report, s)) return kNoNode;
    std::printf("agent process: %s, pid %d, started %llu times\n", state_name(s.state), s.pid, (unsigned long long)s.starts);
    std::printf("memory: %llu MB resident\n", (unsigned long long)(s.resident >> 20));
    std::printf("session: %zu snippets\n", s.session.snippets.size());
    for (uint64_t b : s.session.disabled) std::printf("disabled behavior: %llu\n", (unsigned long long)b);
    for (const std::string& n : s.notices) std::printf("notice: %s\n", n.c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    Options o = parse(argc, argv);
    std::optional<std::string> source;
    if (!o.status && !o.retire) {
        source = read_source(o.file);
        if (!source) {
            std::fprintf(stderr, "davinci-clang: cannot read %s: %s\n", o.file.c_str(), std::strerror(errno));
            return kNoNode;
        }
    }
    int fd = connect_to(o.socket);
    if (fd < 0) {
        std::fprintf(stderr, "davinci-clang: no board session at %s: %s\n", o.socket.c_str(), std::strerror(errno));
        return kNoNode;
    }
    if (o.status) return status(fd, o);
    if (o.retire) return retire(fd);
    return compile(fd, o, *source);
}
