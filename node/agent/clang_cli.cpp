// davinci-clang: the harness's one tool. Sends C++ to a board's session on the node and prints what compiling it did.
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "agent/protocol.hpp"
#include "agent/wire.hpp"

namespace {

using namespace dv::agent;

constexpr const char* kUsage =
    "usage: davinci-clang (--board DIR | --socket PATH) [--agent N] [--retire] [FILE | -]\n"
    "  Compiles FILE (or standard input) into the board's session and prints Clang's messages.\n"
    "  --retire starts a fresh session with the same snippets and waits until it has taken over.\n";

struct Options {
    std::string socket, file = "-";
    uint16_t agent = 0;
    bool retire = false;
};

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto value = [&] {
            if (i + 1 >= argc) usage();
            return std::string(argv[++i]);
        };
        if (k == "--board") o.socket = value() + "/" + kCliSocketName;
        else if (k == "--socket") o.socket = value();
        else if (k == "--agent") o.agent = uint16_t(std::stoi(value()));
        else if (k == "--retire") o.retire = true;
        else if (k == "--help" || k == "-h") usage();
        else o.file = k;
    }
    if (o.socket.empty()) usage();
    return o;
}

std::string read_source(const std::string& file) {
    std::ostringstream s;
    if (file == "-") s << std::cin.rdbuf();
    else s << std::ifstream(file).rdbuf();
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

} // namespace

int main(int argc, char** argv) {
    Options o = parse(argc, argv);
    int fd = connect_to(o.socket);
    if (fd < 0) {
        std::fprintf(stderr, "davinci-clang: no board session at %s: %s\n", o.socket.c_str(), std::strerror(errno));
        return 2;
    }
    Frame f;
    if (o.retire) {
        LoadResult r;
        if (!send_frame(fd, uint32_t(Msg::Retire), {}) || !recv_frame(fd, f) || f.kind != uint32_t(Msg::Retired) || !decode(f.body, r)) {
            std::fputs("davinci-clang: the node closed the connection\n", stderr);
            return 2;
        }
        std::fputs(r.diagnostics.c_str(), stderr);
        std::printf("fresh session: %u snippets loaded, %u failed\n", r.loaded, r.failed);
        return r.failed ? 1 : 0;
    }
    CompileRequest req{0, o.agent, read_source(o.file)};
    CompileResult r;
    if (!send_frame(fd, uint32_t(Msg::Compile), encode(req)) || !recv_frame(fd, f) || f.kind != uint32_t(Msg::Compiled) || !decode(f.body, r)) {
        std::fputs("davinci-clang: the node closed the connection\n", stderr);
        return 2;
    }
    std::fputs(r.diagnostics.c_str(), stderr);
    return r.ok ? 0 : 1;
}
