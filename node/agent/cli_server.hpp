#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <sys/types.h>
#include <unistd.h>

#include "agent/host.hpp"
#include "agent/wire.hpp"

namespace dv::agent {

// Limits on the Clang CLI's clients, so one local process that misbehaves cannot grow the node's memory.
struct CliLimits {
    // Clients at once, counting one whose request is still running after it left; more are closed as they arrive.
    size_t clients = 16;
    // The biggest request a client may send; a bigger one closes it.
    size_t frame = size_t(64) << 20;
    // Answers queued for a client that does not read them; past this it is dropped.
    size_t pending = size_t(256) << 20;
};

// The node's end of the Clang CLI: a Unix socket per board, in the main process so it outlasts any agent process.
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
    const std::string& path() const { return path_; }
    size_t clients() const { return clients_.size(); }

private:
    struct Client {
        int fd;
        FrameReader reader;
        FrameWriter writer;
        // Its compile or retire is running; a client asks one thing at a time.
        bool waiting = false;
        // Its socket is closed; it still counts until what it asked for is done.
        bool gone = false;
    };

    CliServer(int fd, std::string path, Host& host, uid_t allowed, CliLimits limits);
    bool allowed(int client) const;
    void take(uint64_t who, Client& c);
    void send(Client& c, Msg kind, std::span<const std::byte> body);
    void drop(Client& c);
    void answer(uint64_t compile, const CompileResult& r);
    void answer_retired(const LoadResult& r);

    int fd_;
    std::string path_;
    Host& host_;
    uid_t allowed_;
    CliLimits limits_;
    uint64_t next_client_ = 1;
    std::map<uint64_t, Client> clients_;
    // Which client waits for which compile, and who waits for a retire.
    std::map<uint64_t, uint64_t> compiles_;
    std::vector<uint64_t> retires_;
};

} // namespace dv::agent
