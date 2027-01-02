#include "agent/cli_server.hpp"

#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>

#include "agent/protocol.hpp"

namespace dv::code_process {

namespace {

constexpr int kBacklog = 16;
constexpr mode_t kPrivateDir = 0700, kPrivateSocket = 0600;

// Descriptors this process has open, from the kernel's list of them.
size_t open_descriptors() {
    std::error_code ec;
    std::filesystem::directory_iterator listing("/proc/self/fd", ec);
    if (ec) return 0;
    auto n = size_t(std::distance(listing, std::filesystem::directory_iterator{}));
    // The listing's own descriptor is gone once it is done.
    return n ? n - 1 : 0;
}

// The soft limit raised as far as the hard one allows; the limit in force after.
uint64_t raise_open_files() {
    rlimit lim{};
    if (getrlimit(RLIMIT_NOFILE, &lim) != 0) return 0;
    if (lim.rlim_cur < lim.rlim_max) {
        rlimit want{lim.rlim_max, lim.rlim_max};
        if (setrlimit(RLIMIT_NOFILE, &want) == 0) lim = want;
    }
    return uint64_t(lim.rlim_cur);
}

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

// The board's CLI socket, listening, non-blocking, in its private directory; -1 with the reason when it cannot be.
int listen_socket(const std::string& board, std::string* error) {
    if (!private_dir(cli_dir(board), geteuid(), error)) return -1;
    std::string path = cli_socket(board);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "the Clang CLI socket path is too long: " + path;
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink(path.c_str());
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || chmod(path.c_str(), kPrivateSocket) != 0 ||
        ::listen(fd, kBacklog) != 0) {
        if (error) *error = "cannot listen for the Clang CLI on " + path + ": " + std::strerror(errno);
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

// The kernel's word on who connected: only the allowed user may run C++ in the node.
bool same_user(int client, uid_t allowed) {
    ucred cred{};
    socklen_t len = sizeof(cred);
    return getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.uid == allowed;
}

} // namespace

size_t fit_clients(const CliLimits& limits, std::string* why) {
    uint64_t open_files = raise_open_files();
    uint64_t taken = uint64_t(open_descriptors()) + limits.node_fds;
    uint64_t room = open_files > taken ? open_files - taken : 0;
    if (room >= limits.clients) return limits.clients;
    if (why)
        *why = "Clang CLI: " + std::to_string(limits.clients) + " clients at once need " + std::to_string(limits.clients + taken) +
               " open descriptors, and this process may open " + std::to_string(open_files) + "; it serves at most " +
               std::to_string(room) + " (raise the node's hard limit on open files to serve them all)";
    return size_t(room);
}

std::unique_ptr<CliServer> CliServer::listen(const std::string& board, Host& host, std::string* error, uid_t allowed, CliLimits limits) {
    std::string fewer;
    limits.clients = fit_clients(limits, &fewer);
    if (!fewer.empty()) std::fprintf(stderr, "%s\n", fewer.c_str());
    int fd = listen_socket(board, error);
    if (fd < 0) return nullptr;
    return std::unique_ptr<CliServer>(new CliServer(fd, cli_socket(board), host, allowed, limits));
}

std::unique_ptr<CliRefusal> CliRefusal::listen(const std::string& board, std::string reason, std::string* error, uid_t allowed) {
    int fd = listen_socket(board, error);
    if (fd < 0) return nullptr;
    return std::unique_ptr<CliRefusal>(new CliRefusal(fd, cli_socket(board), std::move(reason), allowed));
}

CliRefusal::~CliRefusal() {
    close(fd_);
    unlink(path_.c_str());
}

// The reason fits the few bytes a new socket always takes, so it is written whole without waiting.
void CliRefusal::poll() {
    for (int fd; (fd = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC)) >= 0;) {
        if (same_user(fd, allowed_)) {
            FrameWriter off;
            off.add(uint32_t(Msg::Off), std::as_bytes(std::span(reason_)));
            off.flush(fd);
        }
        close(fd);
    }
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
        if (c.successor) answer_retired(LoadResult{0, 0, "the fresh code process ended while it loaded: " + c.what + "\n"});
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
        if (!same_user(fd, allowed_)) {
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
            if (!c.gone && c.view_request) view_answer(c);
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


// A compile or a retire at a time per client, a status any time; anything else, or a second request, drops the client.
void CliServer::take(uint64_t who, Client& c) {
    Frame f;
    while (!c.gone && c.reader.next(f)) {
        bool request = f.kind == uint32_t(Msg::Compile) || f.kind == uint32_t(Msg::Retire);
        if ((request && c.waiting) || c.view_request) return drop(c);
        if (f.kind == agent_view::kRead) {
            agent_view::Request read;
            if (!view_world_ || c.waiting || !agent_view::decode(f.body, read)) return drop(c);
            c.view_request = read;
            view_answer(c);
            return;
        } else if (f.kind == uint32_t(Msg::Compile)) {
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

void CliServer::view_answer(Client& c) {
    if (!view_world_ || !c.view_request) return;
    World& world = *view_world_;
    const agent_view::Request request = *c.view_request;
    if (request.wait && request.agent && !request.cursor) {
        const auto* current = world.get<agents::History>(request.agent);
        const agents::History history = current ? *current : agents::History{};
        if (world.has<agents::Identity>(request.agent) && history.last == request.after && history.input == request.input &&
            history.answered == request.answered && history.talking == request.talking && bool(history.words) == bool(request.words)) return;
    }
    const agent_view::Page page = agent_view::read(world, request.agent, request.cursor, request.after, 128, size_t(request.offset));
    if (page.waiting && page.entries.empty()) return;
    const auto body = agent_view::encode(agent_view::list(world), page);
    c.view_request.reset();
    send(c, Msg(agent_view::kPage), body);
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

} // namespace dv::code_process
