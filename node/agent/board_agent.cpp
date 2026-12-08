#include "agent/board_agent.hpp"

#include <cstdio>

namespace dv::agent {

BoardAgent::BoardAgent(SharedWorld& shared, World& w, Id board, HostSettings settings) : record_(w, board), host_(shared, std::move(settings)) {
    host_.set_session(record_.read());
    host_.on_session = [this](const SessionState& s) { record_.write(s); };
    host_.on_loaded = [](const LoadResult& r) {
        std::fprintf(stderr, "agent process attached: %u snippets loaded, %u failed\n%s", r.loaded, r.failed, r.diagnostics.c_str());
    };
    host_.on_crash = [](const Crash& c) { std::fprintf(stderr, "agent process %s\n", c.what.c_str()); };
}

std::unique_ptr<BoardAgent> BoardAgent::open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                             std::string* error) {
    std::unique_ptr<BoardAgent> a(new BoardAgent(shared, w, board, std::move(settings)));
    a->cli_ = CliServer::listen(dir + "/" + kCliSocketName, a->host_, error);
    if (!a->cli_) return nullptr;
    a->host_.start();
    return a;
}

void BoardAgent::poll() {
    host_.poll();
    cli_->poll();
}

} // namespace dv::agent
