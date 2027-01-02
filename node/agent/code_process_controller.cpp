#include "agent/code_process_controller.hpp"

#include "agent/agents.hpp"
#include "agent/work.hpp"
#include "davinci/lib/machines.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace dv::code_process {

CodeProcessController::CodeProcessController(SharedWorld& shared, World& w, Id board, HostSettings settings)
    : w_(w), board_(board), record_(w, board), components_(w), host_(shared, std::move(settings)), machines_(w, host_), telling_(w, host_), systems_(w, host_, telling_), observers_(w, host_, telling_) {
    std::optional<SessionState> saved = record_.read();
    // A saved session this node cannot read stays as it is, for whoever can; this run's session is not saved over it.
    if (saved) host_.set_session(std::move(*saved));
    else {
        std::fputs("agent session: the saved one cannot be read; it is kept, and this run's is not saved\n", stderr);
        host_.notice("the saved agent session cannot be read; it is kept as it is, and this run's session is not saved");
    }
    host_.set_components(&components_);
    machines_.all_behind();
    host_.on_session = [this, saving = saved.has_value()](const SessionState& s, SessionPart part) {
        if (saving) record_.write(s, part);
        if (part == SessionPart::Snippets) machines_.all_behind();
    };
    host_.runs_on_ipads = [this](const Registered& asked, uint16_t agent) { return machines_.snippets(asked, agent); };
    host_.on_registered = [this](const Registered& r, uint16_t agent) {
        const ProblemsTo told(w_, [&](const std::string& why) { host_.tell(agent, why); });
        carry_out(r, agent);
        // The next snippet in the queue is compiled for a board that runs this one.
        keep_session();
    };
    host_.on_asked = [this](const Registered& r, uint16_t agent) { carry_out(r, agent); };
    host_.on_new_code = [this](const std::set<uint64_t>& behaviors) { systems_.start_again(behaviors); };
    host_.on_loaded = [this](const LoadResult& r) {
        systems_.loaded(r.registered);
        observers_.loaded(r.registered);
        std::fprintf(stderr, "code process attached: %u snippets loaded, %u failed\n%s", r.loaded, r.failed, r.diagnostics.c_str());
    };
    host_.on_crash = [](const Crash& c) { std::fprintf(stderr, "code process %s\n", c.what.c_str()); };
    library_system(w, "dv.code_process", [this](World&) { poll(); });
    library_system(w, "dv.code_process.observers", [this](World&) {
        observers_.round();
        drawing_failures_.note_askers(w_);
        telling_.tell();
        keep_session();
    });
}

std::unique_ptr<CodeProcessController> CodeProcessController::open(SharedWorld& shared, World& w, Id board, const std::string& dir, HostSettings settings,
                                             std::string* error) {
    std::unique_ptr<CodeProcessController> controller(new CodeProcessController(shared, w, board, std::move(settings)));
    controller->cli_ = CliServer::listen(dir, controller->host_, error);
    if (!controller->cli_) return nullptr;
    controller->host_.start();
    return controller;
}

CodeProcessController::~CodeProcessController() {
    w_.remove_observer("dv.agents.board");
    w_.remove_observer("dv.agents.ipad");
    w_.remove_observer("dv.agents.message");
    w_.remove_observer("dv.agents.work");
    for (const char* name : {"dv.code_process", "dv.code_process.observers"}) w_.remove_system(name);
}

void CodeProcessController::poll() {
    if (!std::exchange(opened_, true)) open_systems();
    host_.wake();
    host_.poll();
    observers_.follow_types(components_.take_changed());
    drawing_failures_.tell_new(w_, host_);
    machines_.follow();
    machines_.tell_ended();
    cli_->poll();
    shown_.show(w_, host_, observers_.names(), !systems_.empty() || !observers_.empty(), last_agent_);
}

// In the first step, when all of DaVinci's own systems are there, also those added after this opened.
void CodeProcessController::open_systems() {
    if (w_.device() == 0) open_agents();
    systems_.open(host_.session());
    observers_.open(host_.session().observers);
    for (uint16_t agent : host_.session().authors_off) w_.enable_author(agent, false);
}

void CodeProcessController::open_agents() {
    agents::install(w_);
    add_agent({});
    const auto check_ipad = [this](World& w, Id ipad) {
        if (ipad && w.has<IPad>(ipad) && machines::board_of(w, ipad)) add_agent(ipad);
    };
    std::vector<Id> boards;
    w_.query<const machines::Board>().each([&](Id id, const machines::Board&) { boards.push_back(id); });
    for (Id board : boards) check_ipad(w_, w_.parent(board));
    w_.on_add<machines::Board>("dv.agents.board", [check_ipad](World& w, Id board) { check_ipad(w, w.parent(board)); });
    w_.on_add<IPad>("dv.agents.ipad", check_ipad);
    std::vector<Id> works;
    w_.query<const agents::work::Work>().each([&](Id id, const agents::work::Work&) { works.push_back(id); });
    for (Id id : works) add_work(id);
    w_.on_add<agents::work::Work>("dv.agents.work", [this](World&, Id id) { add_work(id); });
}

void CodeProcessController::add_work(Id entity) {
    const auto* work = w_.get<agents::work::Work>(entity);
    if (!work || !w_.has<agents::Identity>(entity) || work->state == uint8_t(agents::work::Status::Stopped)) return;
    Id ancestor = entity;
    while (ancestor && ancestor != board_) ancestor = w_.parent(ancestor);
    if (!ancestor) return;
    const std::string name = "system_work_" + std::to_string(entity.v);
    if (w_.has_system(name)) return;
    const bool stopped = std::find(w_.stopped_systems().begin(), w_.stopped_systems().end(), name) != w_.stopped_systems().end();
    systems_.run_library_in_agent_process(name, "davinci.agent:" + std::to_string(entity.v));
    if (stopped) w_.stop_system(name);
}

void CodeProcessController::add_agent(Id ipad) {
    Id entity;
    w_.query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (w_.parent(id) == board_ && identity.ipad == ipad) entity = id;
    });
    const std::string agent_name = ipad ? "ipad_" + std::to_string(ipad.device()) + "_interaction_agent" : "main_board_agent";
    if (!entity) {
        agents::Identity identity{ipad};
        identity.hand = agents::next_hand(w_);
        if (!identity.hand) { w_.report("agent: no hand numbers remain"); return; }
        identity.replace_on_input = bool(ipad);
        std::snprintf(identity.name, sizeof(identity.name), "%s", agent_name.c_str());
        entity = w_.create(board_, identity);
        if (!entity) return;
    } else if (const auto* old = w_.get<agents::Identity>(entity); old && !old->hand) {
        auto identity = *old;
        identity.hand = agents::next_hand(w_);
        if (!identity.hand) { w_.report("agent: no hand numbers remain"); return; }
        w_.set(entity, identity);
    }
    const std::string name = "system_" + agent_name;
    if (!w_.has_system(name)) {
        const bool stopped = std::find(w_.stopped_systems().begin(), w_.stopped_systems().end(), name) != w_.stopped_systems().end();
        systems_.run_library_in_agent_process(name, "davinci.agent:" + std::to_string(entity.v));
        if (stopped) w_.stop_system(name);
    }
}

void CodeProcessController::carry_out(const Registered& asked, uint16_t agent) {
    last_agent_ = agent;
    kept_.reset();
    machines_.change(asked, agent);
    systems_.add(asked.systems, agent);
    observers_.add(asked.observers, agent);
}

// Saved in the step it changed in, so a board that opens again runs what this one ran.
void CodeProcessController::keep_session() {
    if (std::exchange(kept_, w_.systems_version()) == w_.systems_version()) return;
    systems_.forget_ended();
    host_.keep(systems_.kept(), observers_.kept(), w_.stopped_systems(), w_.stopped_observers(), w_.authors_off());
}

// A turn of its own, only when the list changed and there is agents' code to read it.
void ShownSystems::show(World& w_, Host& host_, const std::vector<std::string>& observers, bool active, uint16_t last_agent_) {
    if (!host_.attached() || !active) return;
    const std::pair<pid_t, uint64_t> now{host_.pid(), w_.systems_version()}, last = std::exchange(shown_, now);
    if (last == now) return;
    std::vector<std::byte> list = encode(World::Mirrored{w_.systems(), w_.library(), observers, w_.authors_off()});
    // The version also moves when a system's seconds start again, which the list doesn't show.
    if (last.first == now.first && list == shown_list_) return;
    const std::span<std::byte> message = host_.message();
    if (list.size() > message.size()) {
        if (!std::exchange(list_too_long_, true))
            host_.tell(last_agent_, "the list of systems is too long to show agents' code, which goes on seeing the last one that fitted: " + std::to_string(list.size()) +
                                        " bytes, and " + std::to_string(message.size()) + " fit");
        return;
    }
    list_too_long_ = false;
    std::memcpy(message.data(), list.data(), list.size());
    shown_list_ = std::move(list);
    host_.call(kShowSystems, shown_list_.size());
}

} // namespace dv::code_process
