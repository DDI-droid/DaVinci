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

// The node's end of the Clang CLI: a Unix socket per board, in the main process so it outlasts any agent process.
class CliServer {
public:
    // The socket for `board`, which only processes of user `allowed` may use; null with the reason when it cannot be made.
    static std::unique_ptr<CliServer> listen(const std::string& board, Host& host, std::string* error, uid_t allowed = geteuid());
    ~CliServer();
    CliServer(const CliServer&) = delete;
    CliServer& operator=(const CliServer&) = delete;

    // Once a step: takes new connections and their requests, and writes answers; never blocks.
    void poll();
    const std::string& path() const { return path_; }

private:
    struct Client {
        int fd;
        FrameReader reader;
        FrameWriter writer;
    };

    CliServer(int fd, std::string path, Host& host, uid_t allowed);
    bool allowed(int client) const;
    void take(uint64_t who, Client& c);
    void answer(uint64_t compile, const CompileResult& r);
    void answer_retired(const LoadResult& r);

    int fd_;
    std::string path_;
    Host& host_;
    uid_t allowed_;
    uint64_t next_client_ = 1;
    std::map<uint64_t, Client> clients_;
    // Which client waits for which compile, and who waits for a retire.
    std::map<uint64_t, uint64_t> compiles_;
    std::vector<uint64_t> retires_;
};

} // namespace dv::agent
