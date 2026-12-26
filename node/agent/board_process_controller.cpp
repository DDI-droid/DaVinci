#include "agent/board_process_controller.hpp"

#include <cstdio>

#include "agent/turn_commands.hpp"

namespace dv::board_process {

BoardProcessController::BoardProcessController(SharedWorld& shared, World& w, Id board, HostSettings settings)
    : w_(w), record_(w, board), host_(shared, std::move(settings)), systems_(w, host_), observers_(w, host_) {
    std::optional<SessionState> saved = record_.read();
    // A saved session this node cannot read stays as it is, for whoever can; this run's session is not saved over it.
    if (saved) host_.set_session(std::move(*saved));
    else {
        std::fputs("agent session: the saved one cannot be read; it is kept, and this run's is not saved\n", stderr);
        host_.notice("the saved agent session cannot be read; it is kept as it is, and this run's session is not saved");
    }
    host_.on_session = [this, saving = saved.has_value()](const SessionState& s) {
        if (saving) record_.write(s);
    };
    host_.on_registered = [this](const Registered& r, uint16_t agent) {
        systems_.add(r.systems, agent);
        observers_.add(r.observers, agent);
    };
    host_.on_commands = [this, &w](std::span<const std::byte> commands) {
        CommandsApplied applied = apply_commands(w, commands);
        if (!applied.error.empty()) host_.notice("once-actions' commands stopped at " + applied.error);
    };
    host_.on_loaded = [this](const LoadResult& r) {
        systems_.loaded(r.registered.systems);
        observers_.loaded(r.registered.observers);
        std::fprintf(stderr, "board process attached: %u snippets loaded, %u failed\n%s", r.loaded, r.failed, r.diagnostics.c_str());
    };
    host_.on_crash = [](const Crash& c) { std::fprintf(stderr, "board process %s\n", c.what.c_str()); };
    library_system(w, "dv.code_process", [this](World&) { poll(); });
}

std::unique_ptr<BoardProcessController> BoardProcessController::open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                             std::string* error) {
    std::unique_ptr<BoardProcessController> controller(new BoardProcessController(shared, w, board, std::move(settings)));
    controller->cli_ = CliServer::listen(dir, controller->host_, error);
    if (!controller->cli_) return nullptr;
    controller->host_.start();
    return controller;
}

BoardProcessController::~BoardProcessController() { w_.remove_system("dv.code_process"); }

void BoardProcessController::poll() {
    host_.wake();
    host_.poll();
    cli_->poll();
}

} // namespace dv::board_process
