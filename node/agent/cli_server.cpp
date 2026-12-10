#include "agent/cli_server.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "agent/protocol.hpp"

namespace dv::agent {

namespace {
constexpr int kBacklog = 16;
}

namespace {

constexpr mode_t kPrivateDir = 0700, kPrivateSocket = 0600;

// A directory only `owner` may enter: made so, or an existing one of theirs made so; another's is refused.
bool private_dir(const std::string& dir, uid_t owner, std::string* error) {
    if (mkdir(dir.c_str(), kPrivateDir) != 0 && errno != EEXIST) {
        if (error) *error = "cannot make " + dir + ": " + std::strerror(errno);
        return false;
    }
    struct stat st;
    if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != owner || chmod(dir.c_str(), kPrivateDir) != 0) {
        if (error) *error = dir + " is not a directory of this user's that can be made private";
        return false;
    }
    return true;
}

} // namespace

std::unique_ptr<CliServer> CliServer::listen(const std::string& board, Host& host, std::string* error, uid_t allowed, CliLimits limits) {
    if (!private_dir(cli_dir(board), geteuid(), error)) return nullptr;
    std::string path = cli_socket(board);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "the Clang CLI socket path is too long: " + path;
        return nullptr;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink(path.c_str());
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || chmod(path.c_str(), kPrivateSocket) != 0 ||
        ::listen(fd, kBacklog) != 0) {
        if (error) *error = "cannot listen for the Clang CLI on " + path + ": " + std::strerror(errno);
        if (fd >= 0) close(fd);
        return nullptr;
    }
    return std::unique_ptr<CliServer>(new CliServer(fd, path, host, allowed, limits));
}

CliServer::CliServer(int fd, std::string path, Host& host, uid_t allowed, CliLimits limits)
    : fd_(fd), path_(std::move(path)), host_(host), allowed_(allowed), limits_(limits) {
    auto compiled = host_.on_compiled;
    host_.on_compiled = [this, compiled](const CompileResult& r) {
        if (compiled) compiled(r);
        answer(r.id, r);
    };
    auto loaded = host_.on_loaded;
    host_.on_loaded = [this, loaded](const LoadResult& r) {
        if (loaded) loaded(r);
        answer_retired(r);
    };
    auto crashed = host_.on_crash;
    host_.on_crash = [this, crashed](const Crash& c) {
        if (crashed) crashed(c);
        if (c.successor) answer_retired(LoadResult{0, 0, "the fresh agent process ended while it loaded: " + c.what + "\n"});
    };
}

CliServer::~CliServer() {
    for (auto& [id, c] : clients_)
        if (!c.gone) close(c.fd);
    close(fd_);
    unlink(path_.c_str());
}

void CliServer::poll() {
    for (int fd; (fd = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC)) >= 0;) {
        if (!allowed(fd)) {
            close(fd);
            continue;
        }
        if (clients_.size() < limits_.clients) {
            clients_.emplace(next_client_++, Client{fd, FrameReader(limits_.frame), {}});
            continue;
        }
        // As a server past its client limit does: say why in the few bytes a new socket always takes, then close.
        std::string why = "the node is serving " + std::to_string(limits_.clients) + " Clang CLI clients already; try again";
        FrameWriter busy;
        busy.add(uint32_t(Msg::Busy), std::as_bytes(std::span(why)));
        busy.flush(fd);
        close(fd);
    }
    for (auto it = clients_.begin(); it != clients_.end();) {
        Client& c = it->second;
        if (!c.gone) {
            bool writable = c.writer.flush(c.fd);
            bool open = writable && c.reader.pump(c.fd);
            take(it->first, c);
            // A peer that stopped sending still gets what it is owed; a broken or vanished one does not.
            if (!c.gone && (!writable || c.reader.broken() || (!open && c.writer.empty()))) drop(c);
        }
        if (c.gone && !c.waiting) it = clients_.erase(it);
        else ++it;
    }
}

void CliServer::drop(Client& c) {
    if (c.gone) return;
    close(c.fd);
    c.gone = true;
}

// Queues an answer; a client that lets answers pile up past the limit is dropped.
void CliServer::send(Client& c, Msg kind, std::span<const std::byte> body) {
    if (c.gone) return;
    if (c.writer.pending() + body.size() > limits_.pending) return drop(c);
    c.writer.add(uint32_t(kind), body);
    if (!c.writer.flush(c.fd)) drop(c);
}

// The kernel's word on who connected: only the allowed user may run C++ in the node.
bool CliServer::allowed(int client) const {
    ucred cred{};
    socklen_t len = sizeof(cred);
    return getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.uid == allowed_;
}

// A compile or a retire at a time per client, a status any time; anything else, or a second request, drops the client.
void CliServer::take(uint64_t who, Client& c) {
    Frame f;
    while (!c.gone && c.reader.next(f)) {
        bool request = f.kind == uint32_t(Msg::Compile) || f.kind == uint32_t(Msg::Retire);
        if (request && c.waiting) return drop(c);
        if (f.kind == uint32_t(Msg::Compile)) {
            CompileRequest req;
            if (!decode(f.body, req)) {
                send(c, Msg::Compiled, encode(CompileResult{0, false, "the node could not read this request\n"}));
                continue;
            }
            c.waiting = true;
            compiles_[host_.compile(std::move(req.source), req.agent)] = who;
        } else if (f.kind == uint32_t(Msg::Retire)) {
            c.waiting = true;
            retires_.push_back(who);
            host_.retire();
        } else if (AskRequest ask; f.kind == uint32_t(Msg::Ask) && decode(f.body, ask)) {
            send(c, Msg::Report, encode(host_.look(ask.agent)));
        } else {
            return drop(c);
        }
    }
}

void CliServer::answer(uint64_t compile, const CompileResult& r) {
    auto w = compiles_.find(compile);
    if (w == compiles_.end()) return;
    auto c = clients_.find(w->second);
    compiles_.erase(w);
    if (c == clients_.end()) return;
    c->second.waiting = false;
    send(c->second, Msg::Compiled, encode(r));
}

void CliServer::answer_retired(const LoadResult& r) {
    if (host_.retiring()) return;
    for (uint64_t who : retires_) {
        auto c = clients_.find(who);
        if (c == clients_.end()) continue;
        c->second.waiting = false;
        send(c->second, Msg::Retired, encode(r));
    }
    retires_.clear();
}

} // namespace dv::agent
