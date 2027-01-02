#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <sys/types.h>
#include <unistd.h>

#include "agent/host.hpp"
#include "agent/view_wire.hpp"
#include "agent/wire.hpp"

namespace dv::code_process {

// Limits on the Clang CLI's clients, so one local process that misbehaves cannot grow the node's memory.
struct CliLimits {
    // Clients at once, counting one whose request is still running after it left; more are closed as they arrive.
    size_t clients = 1024;
    // The biggest request a client may send; a bigger one closes it.
    size_t frame = size_t(64) << 20;
    // Answers queued for a client that does not read them; past this it is dropped.
    size_t pending = size_t(256) << 20;
    // Descriptors left for the node's own use (iPad links, code processes, app trees, files) beside the clients.
    size_t node_fds = 256;
};

// As Redis does: raises the soft fd limit to the hard one and returns how many clients fit, with why if fewer.
size_t fit_clients(const CliLimits& limits, std::string* why);

// The node's end of the Clang CLI: a Unix socket per board, in the board process so it outlasts the code process.
class CliServer {
public:
    // The socket for `board`, which only processes of user `allowed` may use; null with the reason when it cannot be made.
    static std::unique_ptr<CliServer> listen(const std::string& board, Host& host, std::string* error, uid_t allowed = geteuid(),
                                             CliLimits limits = {});
    ~CliServer();
    CliServer(const CliServer&) = delete;
    CliServer& operator=(const CliServer&) = delete;

    // Once a step: takes new connections and their requests, and writes answers; never blocks.
    void poll();
    void view(World& world) { view_world_ = &world; }
    const std::string& path() const { return path_; }
    size_t clients() const { return clients_.size(); }
    // The clients it serves at once: the limit asked for, or fewer where descriptors cannot hold them.
    size_t client_limit() const { return limits_.clients; }

private:
    struct Client {
        int fd;
        FrameReader reader;
        FrameWriter writer;
        // Its compile or retire is running; a client asks one thing at a time.
        bool waiting = false;
        std::optional<agent_view::Request> view_request;
        // Its socket is closed; it still counts until what it asked for is done.
        bool gone = false;
    };

    CliServer(int fd, std::string path, Host& host, uid_t allowed, CliLimits limits);
    void take(uint64_t who, Client& c);
    void view_answer(Client& c);
    void send(Client& c, Msg kind, std::span<const std::byte> body);
    void drop(Client& c);
    void answer(uint64_t compile, const CompileResult& r);
    void answer_retired(const LoadResult& r);

    int fd_;
    std::string path_;
    Host& host_;
    World* view_world_ = nullptr;
    uid_t allowed_;
    CliLimits limits_;
    uint64_t next_client_ = 1;
    std::map<uint64_t, Client> clients_;
    // Which client waits for which compile, and who waits for a retire.
    std::map<uint64_t, uint64_t> compiles_;
    std::vector<uint64_t> retires_;
};

// The Clang CLI's socket on a board that runs without agent code: each client of the node's user is told why, then closed.
class CliRefusal {
public:
    static std::unique_ptr<CliRefusal> listen(const std::string& board, std::string reason, std::string* error, uid_t allowed = geteuid());
    ~CliRefusal();
    CliRefusal(const CliRefusal&) = delete;
    CliRefusal& operator=(const CliRefusal&) = delete;

    // Once a step; never blocks.
    void poll();

private:
    CliRefusal(int fd, std::string path, std::string reason, uid_t allowed)
        : fd_(fd), path_(std::move(path)), reason_(std::move(reason)), allowed_(allowed) {}
    int fd_;
    std::string path_, reason_;
    uid_t allowed_;
};

} // namespace dv::code_process
