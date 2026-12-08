#include "agent/cli_server.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "agent/protocol.hpp"

namespace dv::agent {

namespace {
constexpr int kBacklog = 16;
}

std::unique_ptr<CliServer> CliServer::listen(const std::string& path, Host& host, std::string* error) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "the Clang CLI socket path is too long: " + path;
        return nullptr;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink(path.c_str());
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, kBacklog) != 0) {
        if (error) *error = "cannot listen for the Clang CLI on " + path + ": " + std::strerror(errno);
        if (fd >= 0) close(fd);
        return nullptr;
    }
    return std::unique_ptr<CliServer>(new CliServer(fd, path, host));
}

CliServer::CliServer(int fd, std::string path, Host& host) : fd_(fd), path_(std::move(path)), host_(host) {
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
    for (auto& [id, c] : clients_) close(c.fd);
    close(fd_);
    unlink(path_.c_str());
}

void CliServer::poll() {
    for (int fd; (fd = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC)) >= 0;) clients_[next_client_++] = Client{fd, {}, {}};
    for (auto it = clients_.begin(); it != clients_.end();) {
        Client& c = it->second;
        bool open = c.writer.flush(c.fd) && c.reader.pump(c.fd);
        take(it->first, c);
        if (open || !c.writer.empty()) {
            ++it;
            continue;
        }
        close(c.fd);
        it = clients_.erase(it);
    }
}

void CliServer::take(uint64_t who, Client& c) {
    Frame f;
    while (c.reader.next(f)) {
        CompileRequest req;
        if (f.kind == uint32_t(Msg::Compile) && decode(f.body, req)) compiles_[host_.compile(std::move(req.source), req.agent)] = who;
        else if (f.kind == uint32_t(Msg::Retire)) {
            retires_.push_back(who);
            host_.retire();
        } else if (f.kind == uint32_t(Msg::Ask)) {
            c.writer.add(uint32_t(Msg::Report), encode(host_.look()));
            c.writer.flush(c.fd);
        }
    }
}

void CliServer::answer(uint64_t compile, const CompileResult& r) {
    auto w = compiles_.find(compile);
    if (w == compiles_.end()) return;
    auto c = clients_.find(w->second);
    compiles_.erase(w);
    if (c == clients_.end()) return;
    c->second.writer.add(uint32_t(Msg::Compiled), encode(r));
    c->second.writer.flush(c->second.fd);
}

void CliServer::answer_retired(const LoadResult& r) {
    if (host_.retiring()) return;
    for (uint64_t who : retires_) {
        auto c = clients_.find(who);
        if (c == clients_.end()) continue;
        c->second.writer.add(uint32_t(Msg::Retired), encode(r));
        c->second.writer.flush(c->second.fd);
    }
    retires_.clear();
}

} // namespace dv::agent
