#include "agent/host.hpp"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include "agent/async_process.hpp"
#include "agent/program.hpp"
#include "davinci/copy.hpp"

namespace dv::code_process {

namespace {

constexpr uint64_t kNsPerMs = 1000000;

// What starts `program`, with all that every program the board process starts is told.
std::vector<std::string> command(const std::string& program, const HostSettings& settings, const SharedWorld& world) {
    std::vector<std::string> c = {program, "--parent", std::to_string(getpid()), "--world", world_arg(world.place())};
    if (settings.core_dumps) c.push_back("--core-dumps");
    return c;
}

// Only what runs agents' code is limited: each agent's copy of the board counts with all the room it may ever take.
std::vector<std::string> code_command(const HostSettings& settings, const SharedWorld& world) {
    std::vector<std::string> c = command(settings.program, settings, world);
    if (settings.memory_limit) c.insert(c.end(), {"--memory", std::to_string(settings.memory_limit)});
    return c;
}

// Whether the board runs code of a snippet: what it registered, or a function of it that a turn handed in.
bool runs(const KeptSnippet& s, const std::set<uint64_t>& in_use) {
    const auto used = [&](uint64_t behavior) { return in_use.contains(behavior); };
    return !s.rests && (std::any_of(s.behaviors.begin(), s.behaviors.end(), used) || std::any_of(s.functions.begin(), s.functions.end(), used));
}

// Whether a snippet's code goes on: the board runs some of it, or it registered nothing and is there for others to use.
bool goes_on(const KeptSnippet& s, const std::set<uint64_t>& in_use) { return !s.rests && (s.behaviors.empty() || runs(s, in_use)); }

// What a new process loads.
std::vector<std::byte> code_of(const std::vector<KeptSnippet*>& snippets) {
    Writer all;
    for (const KeptSnippet* s : snippets) all.bytes(s->code.data(), s->code.size());
    return std::move(all.buf());
}

} // namespace

// One code process and the channels to it.
struct Host::Process {
    std::unique_ptr<ChildProcess> child;
    std::unique_ptr<Turns> turns;
    // Where it finds the session's code; -1 once that is written.
    int code_file = -1;
    // Which build it is, once it said so.
    std::string build;
    bool ready = false, wrong_build = false;
    uint64_t session_version = 0;
    LoadResult loaded;
    std::set<uint64_t> behaviors;
    // The load marker last seen while it loads, and since when.
    uint64_t load_marker = 0;
    Clock::time_point load_since = Clock::now();
    // The snippets it was told to load, so blame names one by its text, not by an index into a session that moved on.
    std::vector<std::string> loading;

    ~Process() {
        if (code_file >= 0) close(code_file);
    }
    bool alive() const { return child->alive(); }
    // It said which build it is, and has no code yet.
    bool waits() const { return !build.empty() && code_file >= 0; }
};

Host::Host(SharedWorld& world, HostSettings settings)
    : world_(world), settings_(std::move(settings)), restarts_(settings_.restart),
      agent_(world, command(settings_.agent_program, settings_, world), settings_.restart, settings_.compile_deadline, session_, settings_.makers) {
    agent_.on_compiled = [this](CompiledCode code) { compiled(std::move(code)); };
    agent_.on_recompiled = [this](CompiledCode all) { recompiled(std::move(all)); };
    agent_.on_target_compiled = [this](uint8_t processor, CompiledCode all) { target_compiled(processor, std::move(all)); };
    agent_.on_crash = [this](const std::string& how) { notice("the agent process " + how); };
}

Host::~Host() { stop(); }

void Host::start() {
    if (state_ != CodeProcessState::Stopped) return;
    restarts_.reset();
    state_ = CodeProcessState::Waiting;
    if (settings_.with_agent) agent_.start();
    poll();
}

void Host::stop() {
    agent_.stop();
    now_.reset();
    next_.reset();
    dying_.clear();
    state_ = CodeProcessState::Stopped;
}

std::unique_ptr<Host::Process> Host::spawn() {
    auto p = std::make_unique<Process>();
    std::string error;
    p->turns = Turns::create(settings_.turn_bytes, settings_.wait, &error, settings_.threads);
    DV_CHECK(p->turns, "code process: %s", error.c_str());
    p->code_file = memfd_create("davinci-code", MFD_CLOEXEC);
    DV_CHECK(p->code_file >= 0, "code process: no file for its code (%s)", std::strerror(errno));
    const int files[] = {world_.fd(), p->turns->fd(), p->code_file};
    ++starts_;
    p->child = ChildProcess::start(code_command(settings_, world_), files, &error);
    if (p->child) return p;
    Crash crash;
    crash.what = error;
    notice(error);
    if (on_crash) on_crash(crash);
    return nullptr;
}

void Host::read(Process& p) {
    for (Frame f; p.child->next(f);) {
        if (Hello hello; f.kind == uint32_t(Msg::Hello) && p.build.empty() && decode(f.body, hello)) meet(p, hello);
        if (f.kind == uint32_t(Msg::Ready)) {
            p.ready = decode(f.body, p.loaded);
            if (p.ready) p.behaviors = p.loaded.registered.behaviors();
            if (p.ready && !p.loaded.diagnostics.empty()) notice("loading the session, " + std::to_string(p.loaded.failed) + " snippets failed:\n" + p.loaded.diagnostics);
            if (p.ready && &p == now_.get()) attach();
        }
        if (CompileResult r; f.kind == uint32_t(Msg::Compiled) && decode(f.body, r)) started(std::move(r));
    }
}

// Code compiled for its build is loaded; for any other the sources are compiled again first, while the board steps.
void Host::meet(Process& p, const Hello& hello) {
    p.build = hello.build;
    rest_finished();
    if (!settings_.with_agent) {
        p.session_version = session_version_;
        const std::string actual = session_.build.starts_with("portable:") && p.build.ends_with(" with LSE") ? p.build.substr(0, p.build.size() - 9) : p.build;
        const std::string expected = session_.build.starts_with("portable:") ? session_.build.substr(9) : session_.build;
        if (!expected.empty() && actual != expected) {
            p.wrong_build = true;
            const std::string why = "this node runs another version of DaVinci";
            notice(why);
            if (on_wrong_build) on_wrong_build(why);
            return;
        }
        return load(p);
    }
    if (p.build == session_.build && session_.processor == compiler::kHostProcessor) {
        agent_.open(hello.exports);
        load(p);
    } else if (!agent_.recompiling()) {
        next_build_ = p.build;
        // The compiler is a new one, so what the last one was asked for goes to it.
        if (under_way_) under_way_->code.reset();
        agent_.recompile(hello.exports);
        if (under_way_) agent_.compile(request());
    }
}

void Host::load(Process& p) {
    p.session_version = session_version_;
    p.loading.clear();
    const std::vector<KeptSnippet*> snippets = to_load(true);
    for (const KeptSnippet* s : snippets) p.loading.push_back(s->source);
    const std::vector<std::byte> all = code_of(snippets);
    const bool whole = write(p.code_file, all.data(), all.size()) == ssize_t(all.size());
    DV_CHECK(whole, "code process: the session's code could not be written (%s)", std::strerror(errno));
    close(std::exchange(p.code_file, -1));
    p.load_since = Clock::now();
    p.child->send(Msg::Load, {});
}

// Every snippet that is loaded has its code for this build, or an author who is told that it doesn't compile any more.
void Host::recompiled(CompiledCode all) {
    set_codes(std::move(all.users));
    for (const compiler::Unfit& u : all.unfit) {
        KeptSnippet* s = snippet(u.id);
        if (!s) continue;
        s->code.clear();
        tell(s->agent, "a snippet no longer compiles, so nothing of it runs:\n" + u.diagnostics + "It was:\n" + s->source);
    }
    session_.build = next_build_;
    session_.processor = compiler::kHostProcessor;
    if (!session_.snippets.empty()) session_changed(SessionPart::Snippets);
    // The running one has the code from before, so its successor takes over at once.
    if (next_ && now_ && !now_->waits()) become_running(std::move(next_));
    for (Process* p : {now_.get(), next_.get()})
        if (p && p->waits()) load(*p);
}

void Host::wake() {
    if (had_turn_ && attached()) now_->turns->wake();
    had_turn_ = false;
}

void Host::poll() {
    std::erase_if(dying_, [](const std::unique_ptr<Process>& p) { return !p->alive(); });
    answer_ran();
    if (settings_.with_agent) agent_.poll();
    if (state_ == CodeProcessState::Waiting && restarts_.due()) restart();
    if (now_) pump_running();
    take_over();
    if (next_) pump_successor();
    // The successor loads the session once the snippet under way has its answer.
    if (retiring_ && !next_ && !under_way_ && now_) {
        next_ = spawn();
        retiring_ = next_ != nullptr;
    }
    go_on();
    start_target();
}

void Host::restart() {
    if (auto p = spawn()) return become_running(std::move(p));
    restarts_.ended(Clock::now());
}

void Host::attach() {
    state_ = CodeProcessState::Attached;
    if (set_behaviors(now_->loaded.registered)) session_changed(SessionPart::Snippets);
    if (on_loaded) on_loaded(now_->loaded);
}

// Its frames; it attaches once loaded, and its end or a snippet that takes too long to start is handled.
void Host::pump_running() {
    bool open = now_->child->pump();
    read(*now_);
    if (!open || !now_->alive()) ended(false, Ending::Died);
    else if (load_overdue(*now_)) ended(false, Ending::LoadOverdue);
}

// It takes over once loaded, or is ended if it died or hung while loading.
void Host::pump_successor() {
    bool open = next_->child->pump();
    read(*next_);
    // It may have taken over already, to load code the running one can't go on from.
    if (!next_) return;
    if (next_->wrong_build) {
        retiring_ = next_->session_version != session_version_;
        next_.reset();
        return;
    }
    bool alive = open && next_->alive();
    bool overdue = alive && load_overdue(*next_);
    if (!alive || overdue) successor_ended(overdue);
    else if (next_->ready) become_running(std::move(next_));
}

// The first snippet still waiting for this run-once code; the same text sent twice has the same behaviors.
Host::Awaiting* Host::awaiting(uint64_t behavior) {
    for (Awaiting& a : awaiting_once_)
        for (const SystemEntry& s : a.result.registered.systems)
            if (a.left && s.awaited() && s.behavior == behavior) return &a;
    return nullptr;
}

bool Host::once_ran(uint64_t behavior, const std::string& output) {
    Awaiting* a = awaiting(behavior);
    if (!a) return false;
    a->result.output += output;
    --a->left;
    return true;
}

bool Host::once_failed(uint64_t behavior) {
    Awaiting* a = awaiting(behavior);
    if (!a) return false;
    a->result.ok = false;
    a->result.diagnostics += "compiled, but its run-once code did not finish: the code process " + last_end_ + "\n";
    --a->left;
    return true;
}

// In the step after the last of its once() code ran, so the answer finds what that made as the board shows it.
void Host::answer_ran() {
    std::vector<CompileResult> done;
    std::erase_if(awaiting_once_, [&](Awaiting& a) {
        if (!a.left) done.push_back(std::move(a.result));
        return !a.left;
    });
    for (const CompileResult& r : done)
        if (on_compiled) on_compiled(r);
}

bool Host::ready_for_system(uint64_t behavior) const {
    return attached() && (settings_.with_agent || !behavior || now_->behaviors.contains(behavior));
}

pid_t Host::pid() const { return now_ ? now_->child->pid() : 0; }

// Killed and reaped at once, or left to finish the core dump the node keeps and reaped later: the step never waits.
std::string Host::finish(std::unique_ptr<Process>& p, Faulted faulted, int& status) {
    status = 0;
    if (settings_.core_dumps && faulted != Faulted::None) {
        dying_.push_back(std::move(p));
        return std::string("faulted on its ") + (faulted == Faulted::Load ? "load" : "turn") + " thread; its core dump is being written";
    }
    status = p->child->end();
    p.reset();
    return exit_text(status);
}

std::span<std::byte> Host::message(uint32_t thread) { return now_->turns->thread(thread).message(); }

uint32_t Host::answer_kind() const { return answered_ ? answered_->answer_kind() : kUnknownCall; }

// Nothing after a turn that did not end with an answer: its process may be gone, or another may run.
std::span<const std::byte> Host::answer() const {
    if (!answered_) return {};
    if (in_parts_) return whole_answer_;
    return answered_->answer();
}

bool Host::disabled(uint64_t behavior) const {
    return std::find(session_.disabled.begin(), session_.disabled.end(), behavior) != session_.disabled.end();
}

void Host::disable(uint64_t behavior) {
    if (disabled(behavior)) return;
    session_.disabled.push_back(behavior);
    session_changed(SessionPart::Disabled);
}

AsyncStart Host::asynchronous(uint64_t behavior) {
    return [this, behavior](const CopyStart& copy) -> std::unique_ptr<AsyncRun> {
        // An attached code process means that the code was compiled for this build of the program.
        if (!ready_for_system(behavior)) return nullptr;
        const std::vector<std::byte> code = code_of(with_needs([&](const KeptSnippet& s) { return runs(s, {behavior}); }));
        return run_in_own_process(world_, settings_.program, std::to_string(behavior), copy, code);
    };
}

StatusReport Host::look(uint16_t agent) {
    StatusReport s{uint8_t(state_), pid(), starts_, {}, {}, now_ ? now_->turns->resident() : 0};
    for (const KeptSnippet& k : session_.snippets) s.session.snippets.push_back({k.source, k.agent, {}});
    s.session.disabled = session_.disabled;
    uint64_t& from = seen_notices_[agent];
    for (const Notice& n : notices_)
        if (n.seq >= from) s.notices.push_back(n.text);
    from = next_notice_;
    return s;
}

void Host::notice(const std::string& text) { tell(0, text); }

void Host::tell(uint16_t agent, const std::string& text) {
    const std::string_view line(text.data(), text.size() - text.ends_with('\n'));
    notices_.push_back(Notice{next_notice_++, agent, (agent ? "for agent " + std::to_string(agent) + ": " : "") + std::string(line)});
    const auto theirs = [&](const Notice& n) { return n.agent == agent; };
    if (size_t(std::count_if(notices_.begin(), notices_.end(), theirs)) > settings_.notices_kept)
        notices_.erase(std::find_if(notices_.begin(), notices_.end(), theirs));
}

void Host::session_changed(SessionPart part) {
    if (on_session) on_session(session_, part);
}

void Host::keep(std::vector<KeptSystem> systems, std::vector<KeptObserver> observers, std::vector<std::string> gone, std::vector<std::string> gone_observers,
                std::vector<uint16_t> authors_off) {
    if (session_.systems == systems && session_.observers == observers && session_.gone == gone && session_.gone_observers == gone_observers && session_.authors_off == authors_off) return;
    session_.systems = std::move(systems);
    session_.observers = std::move(observers);
    session_.gone = std::move(gone);
    session_.gone_observers = std::move(gone_observers);
    session_.authors_off = std::move(authors_off);
    session_changed(SessionPart::Systems);
}

std::string Host::describe(Ending why, int status) const {
    switch (why) {
    case Ending::TurnOverdue: return "ran past the turn deadline of " + std::to_string(settings_.wait.deadline_ns / kNsPerMs) + " ms and was ended";
    case Ending::Broken: return "broke the turn protocol and was ended";
    case Ending::Oversize: return "answered a turn with more than " + std::to_string(settings_.answer_limit) + " bytes and was ended";
    case Ending::LoadOverdue:
        return "ran past the compile deadline of " + std::to_string(settings_.compile_deadline.count()) + " ms and was ended";
    case Ending::Died: break;
    }
    return exit_text(status);
}

bool Host::load_overdue(Process& p) {
    Clock::time_point now = Clock::now();
    if (p.ready) return &p == now_.get() && under_way_ && under_way_->sent && now - *under_way_->sent > settings_.compile_deadline;
    if (p.waits()) return false;
    uint64_t marker = p.turns->loading();
    if (marker != p.load_marker) {
        p.load_marker = marker;
        p.load_since = now;
    }
    return now - p.load_since > settings_.compile_deadline;
}

// A new running process; the one it replaces is killed.
void Host::become_running(std::unique_ptr<Process> p) {
    now_ = std::move(p);
    retiring_ = !settings_.with_agent && now_->code_file < 0 && now_->session_version != session_version_;
    state_ = CodeProcessState::Starting;
    if (now_->ready) attach();
}

Waited Host::call(uint32_t kind, size_t bytes) {
    start(0, kind, bytes);
    uint32_t thread = 0;
    return wait(thread);
}

void Host::start(uint32_t thread, uint32_t kind, size_t bytes) {
    DV_CHECK(attached(), "code process: a turn needs an attached code process");
    Turns& turns = now_->turns->thread(thread);
    had_turn_ = true;
    turns.set_begun(0);
    turns.start(kind, bytes, Turns::clock_ns() + settings_.wait.deadline_ns);
    out_.push_back(&turns);
}

Waited Host::wait(uint32_t& thread) {
    Process& p = *now_;
    while (!out_.empty()) {
        answered_ = nullptr;
        size_t which = 0;
        const Waited first = Turns::wait(out_, which, [&p] { return p.alive(); });
        Turns& turns = *out_[which];
        out_.erase(out_.begin() + ptrdiff_t(which));
        thread = turns.index();
        const std::optional<Ending> failed = take_answer(p, turns, first);
        if (!failed) {
            answered_ = &turns;
            return Waited::Answered;
        }
        if (!failed_) failed_ = {thread, *failed};
    }
    const auto [whose, why] = *std::exchange(failed_, std::nullopt);
    thread = whose;
    return ended(true, why, thread);
}

// One deadline for the whole turn, however many parts its answer takes, and a limit on how big it grows.
std::optional<Host::Ending> Host::take_answer(Process& p, Turns& turns, Waited w) {
    in_parts_ = w == Waited::Answered && turns.answer_continues();
    whole_answer_.clear();
    while (w == Waited::Answered) {
        if (!in_parts_) return std::nullopt;
        const std::span<const std::byte> part = turns.answer();
        whole_answer_.insert(whole_answer_.end(), part.begin(), part.end());
        if (!turns.answer_continues()) return std::nullopt;
        if (whole_answer_.size() > settings_.answer_limit) return Ending::Oversize;
        w = turns.call(kContinueCall, 0, [&p] { return p.alive(); }, turns.until());
    }
    return w == Waited::Overdue ? Ending::TurnOverdue : w == Waited::Broken ? Ending::Broken : Ending::Died;
}

uint64_t Host::compile(std::string source, uint16_t agent) {
    uint64_t id = next_compile_++;
    held_.push_back(Pending{id, std::move(source), agent});
    go_on();
    return id;
}

void Host::go_on() {
    if (!under_way_ && !held_.empty() && !retiring_ && !agent_.at_work()) {
        under_way_ = UnderWay{std::move(held_.front()), {}, {}, {}};
        held_.pop_front();
        agent_.compile(request());
    }
    if (!under_way_ || !under_way_->code || under_way_->sent || !attached()) return;
    const CompiledCode& code = *under_way_->code;
    now_->child->send(Msg::Start, encode(StartRequest{under_way_->what.id, code.code, code.first, code.users}));
    under_way_->sent = Clock::now();
}

void Host::compiled(CompiledCode code) {
    if (code.ok) {
        under_way_->code = std::move(code);
        return;
    }
    // Without a build that counts, the next code process has everything compiled again, and then this snippet.
    if (code.lost) {
        session_.build.clear();
        retire();
        if (!std::exchange(under_way_->what.waited, true)) {
            held_.push_front(std::move(under_way_->what));
            under_way_.reset();
            return;
        }
    }
    failed(code.diagnostics + (code.unfit.empty() ? "" : misfits(code.unfit)));
}

// The code process's answer for the snippet under way.
void Host::started(CompileResult r) {
    if (!under_way_ || !under_way_->sent || r.id != under_way_->what.id) return;
    if (!r.ok) return failed(under_way_->code->diagnostics + r.diagnostics, r.output);
    under_way_->started = std::move(r);
}

// Between two steps the board's components get their new fields, and all that has started runs in place of what it replaces; or nothing changes.
void Host::take_over() {
    if (!under_way_ || !under_way_->started || !attached()) return;
    if (const std::string why = why_not(); !why.empty()) return failed(why, under_way_->started->output);
    compiler::Code code;
    compiler::decode(under_way_->code->code, code);
    // The board got a component since it was sent.
    if (components_ && components_->differ(code.records, under_way_->code->changed)) {
        agent_.started(false);
        under_way_ = UnderWay{std::move(under_way_->what), {}, {}, {}};
        return agent_.compile(request());
    }
    if (call(kTakeOver, 0) == Waited::Answered) taken_over(code);
}

// The board goes on with it, and so does its session.
void Host::taken_over(const compiler::Code& code) {
    UnderWay done = std::move(*under_way_);
    under_way_.reset();
    CompileResult r = std::move(*done.started);
    r.diagnostics = std::move(done.code->diagnostics);
    if (components_) components_->change(done.code->changed);
    agent_.started(true);
    const bool only_new = done.code->first.empty() && done.code->users.empty();
    std::set<uint64_t> changed = set_codes(std::move(done.code->first));
    set_code(session_.snippets.emplace_back(KeptSnippet{std::move(done.what.source), done.what.agent}), code, std::move(done.code->code));
    changed.merge(set_codes(std::move(done.code->users)));
    set_behaviors(r.registered);
    tell_unused(done.code->unfit);
    if (r.once) awaiting_once_.push_back({r, r.once});
    if (!r.registered.empty() && on_registered) on_registered(r.registered, done.what.agent);
    if (on_new_code) on_new_code(changed);
    session_changed(only_new ? SessionPart::LastSnippet : SessionPart::Snippets);
    if (!r.once && on_compiled) on_compiled(r);
}

// What registered nothing is there for others to use, so its author hears that it no longer is.
void Host::tell_unused(const std::vector<compiler::Unfit>& unfit) {
    for (const compiler::Unfit& u : unfit)
        if (const KeptSnippet* s = snippet(u.id); s && s->behaviors.empty())
            tell(s->agent, "a snippet that nothing uses doesn't fit the board's components any more, so it isn't loaded:\n" + u.diagnostics + "It is:\n" + s->source);
}

// Only code that the board goes on running is in the way: what doesn't fit, and what lost its library as if nothing ran it.
std::string Host::why_not() {
    const CompiledCode& code = *under_way_->code;
    std::set<uint64_t> used = in_use(under_way_->started->registered, under_way_->what.agent);
    // One that crashed is off until its code is handed in again.
    std::erase_if(used, [&](uint64_t behavior) { return disabled(behavior); });
    const auto running = [&](uint32_t id) {
        const KeptSnippet* s = snippet(id);
        return s && runs(*s, used);
    };
    const auto left_out = [&](const std::vector<std::byte>& bytes) {
        compiler::Code user;
        return compiler::decode(bytes, user) && user.library.empty() && running(user.id);
    };
    if (std::any_of(code.unfit.begin(), code.unfit.end(), [&](const compiler::Unfit& u) { return running(u.id); })) return misfits(code.unfit);
    if (std::any_of(code.users.begin(), code.users.end(), left_out)) return "the board began to run code that uses what this changes, so nothing was changed; send it again\n";
    return components_ ? components_->why_not(code.changed) : std::string();
}

std::string Host::misfits(const std::vector<compiler::Unfit>& unfit) const {
    std::string all = "code on the board doesn't fit this, so nothing was changed; send this together with code that replaces what doesn't fit:\n";
    for (const compiler::Unfit& u : unfit)
        for (const KeptSnippet& s : session_.snippets)
            if (s.id == u.id) all += "of agent " + std::to_string(s.agent) + ":\n" + u.diagnostics + "It is:\n" + s.source;
    return all;
}

void Host::set_session(SessionState s) {
    if (!settings_.with_agent) {
        ++session_version_;
        for (KeptSnippet& next : s.snippets) {
            if (!next.id) continue;
            const auto old = std::find_if(session_.snippets.begin(), session_.snippets.end(), [&](const KeptSnippet& k) {
                return k.id == next.id && k.source == next.source;
            });
            if (old == session_.snippets.end()) continue;
            if (next.behaviors.empty()) next.behaviors = old->behaviors;
            if (next.functions.empty()) next.functions = old->functions;
        }
    }
    session_ = std::move(s);
    targets_ = {};
    revisions_.clear();
    uint32_t last = 0;
    for (const KeptSnippet& k : session_.snippets) last = std::max(last, k.id);
    for (KeptSnippet& k : session_.snippets) {
        if (!k.id) k.id = ++last;
        compiler::Code code;
        if (compiler::decode(k.code, code)) revisions_[k.id] = code.number;
    }
}

const std::vector<std::byte>* Host::target_code(uint8_t processor, uint32_t snippet, std::string& why) {
    if (!processor || processor >= targets_.size()) { why = "unknown processor"; return nullptr; }
    Target& target = targets_[processor];
    const auto source = revisions_.find(snippet), compiled = target.revisions.find(snippet);
    if (source == revisions_.end()) { why = "the source snippet is unavailable"; return nullptr; }
    if (compiled == target.revisions.end() || compiled->second != source->second) { target.requested.insert(snippet); return nullptr; }
    if (const auto at = target.code.find(snippet); at != target.code.end()) return &at->second;
    if (const auto at = target.errors.find(snippet); at != target.errors.end()) why = at->second;
    else why = "the compiler did not produce this library";
    return nullptr;
}

std::string Host::target_build(uint8_t processor) const {
    return processor < targets_.size() && !targets_[processor].build.empty() ? "portable:" + targets_[processor].build : std::string();
}

void Host::start_target() {
    if (!settings_.with_agent || !attached() || retiring_ || under_way_ || !held_.empty() || agent_.at_work()) return;
    for (uint8_t processor = 1; processor < targets_.size(); ++processor) {
        Target& target = targets_[processor];
        if (target.requested.empty()) continue;
        std::vector<std::vector<std::byte>> known;
        for (const KeptSnippet& snippet : session_.snippets) {
            const auto previous = target.code.find(snippet.id);
            const auto revision = target.revisions.find(snippet.id), source = revisions_.find(snippet.id);
            if (previous != target.code.end() && revision != target.revisions.end() && source != revisions_.end() && revision->second == source->second) {
                known.push_back(previous->second);
            } else {
                compiler::Code code;
                if (!compiler::decode(without_library(snippet), code)) continue;
                code.processor = processor;
                known.push_back(compiler::encode(code));
            }
        }
        const std::vector<uint32_t> requested(target.requested.begin(), target.requested.end());
        if (agent_.compile_for(processor, known, requested)) {
            target.compiling_ids = std::exchange(target.requested, {});
            target.compiling_revisions = revisions_;
        }
        break;
    }
}

void Host::target_compiled(uint8_t processor, CompiledCode all) {
    Target& target = targets_[processor];
    if (all.lost) { target.requested.insert(target.compiling_ids.begin(), target.compiling_ids.end()); return; }
    if (!all.target_build.empty() && !target.build.empty() && target.build != all.target_build) {
        target.code.clear();
        target.errors.clear();
        target.revisions.clear();
    }
    if (!all.target_build.empty()) target.build = all.target_build;
    std::string error = all.ok ? std::string() : all.diagnostics;
    if (all.ok && target.build.empty()) error = "the target code process's build identity is unavailable";
    for (uint32_t id : target.compiling_ids) {
        target.code.erase(id);
        target.errors[id] = error.empty() ? "the compiler did not produce this library" : error;
        target.revisions[id] = target.compiling_revisions[id];
    }
    for (const auto& unfit : all.unfit) {
        target.code.erase(unfit.id);
        target.errors[unfit.id] = unfit.diagnostics;
        target.revisions[unfit.id] = target.compiling_revisions[unfit.id];
    }
    for (auto& bytes : all.users) {
        compiler::Code code;
        if (!compiler::decode(bytes, code) || code.processor != processor || !compiler::library_processor_problem(code).empty() || code.library.empty()) continue;
        target.code[code.id] = std::move(bytes);
        target.errors.erase(code.id);
        target.revisions[code.id] = target.compiling_revisions[code.id];
    }
    for (auto it = target.requested.begin(); it != target.requested.end();) {
        const auto source = revisions_.find(*it), done = target.revisions.find(*it);
        if (source != revisions_.end() && done != target.revisions.end() && source->second == done->second) it = target.requested.erase(it);
        else ++it;
    }
    target.compiling_ids.clear();
    target.compiling_revisions.clear();
}

// What the agent process compiles the snippet under way for.
CompileRequest Host::request() const {
    CompileRequest r{0, under_way_->what.agent, under_way_->what.source, {}, {}};
    if (components_) r.components = components_->all();
    const std::set<uint64_t> used = in_use();
    for (const KeptSnippet& s : session_.snippets)
        if (!s.code.empty() && goes_on(s, used)) r.running.push_back(s.id);
    return r;
}

KeptSnippet* Host::snippet(uint32_t id) {
    const auto s = std::find_if(session_.snippets.begin(), session_.snippets.end(), [&](const KeptSnippet& each) { return each.id == id; });
    return s == session_.snippets.end() ? nullptr : &*s;
}

std::set<uint64_t> Host::in_use(const Registered& asked, uint16_t agent) const {
    std::set<uint64_t> used;
    const std::set<uint32_t> elsewhere = runs_on_ipads ? runs_on_ipads(asked, agent) : std::set<uint32_t>();
    for (const KeptSnippet& s : session_.snippets) {
        if (!elsewhere.contains(s.id)) continue;
        used.insert(s.behaviors.begin(), s.behaviors.end());
        used.insert(s.functions.begin(), s.functions.end());
    }
    for (const KeptSystem& k : session_.systems) {
        const auto replaces = [&](const SystemEntry& s) { return s.ask == SystemEntry::Ask::Replace && !s.machine && s.name == k.name; };
        if (std::none_of(asked.systems.begin(), asked.systems.end(), replaces)) used.insert({k.behavior, k.queries});
    }
    for (const KeptObserver& k : session_.observers) {
        const auto replaces = [&](const ObserverEntry& o) { return agent == k.agent && !o.machine && o.name == k.entry.name; };
        if (std::none_of(asked.observers.begin(), asked.observers.end(), replaces)) used.insert(k.entry.behavior);
    }
    return used;
}

void Host::set_code(KeptSnippet& s, const compiler::Code& code, std::vector<std::byte> bytes) {
    s.id = code.id;
    revisions_[s.id] = code.number;
    s.needs = code.needs;
    s.rests = code.library.empty();
    s.code = std::move(bytes);
}

std::set<uint64_t> Host::set_codes(std::vector<std::vector<std::byte>> codes) {
    std::set<uint64_t> behaviors;
    for (std::vector<std::byte>& bytes : codes) {
        compiler::Code code;
        KeptSnippet* s = compiler::decode(bytes, code) ? snippet(code.id) : nullptr;
        if (!s) continue;
        set_code(*s, code, std::move(bytes));
        behaviors.insert(s->behaviors.begin(), s->behaviors.end());
        behaviors.insert(s->functions.begin(), s->functions.end());
    }
    return behaviors;
}

bool Host::set_behaviors(const Registered& registered) {
    bool other = false;
    for (const Brought& b : registered.snippets) {
        KeptSnippet* s = snippet(b.snippet);
        if (!s || (s->behaviors == b.behaviors && s->functions == b.functions && s->on_ipads == b.on_ipads)) continue;
        s->behaviors = b.behaviors;
        s->functions = b.functions;
        s->on_ipads = b.on_ipads;
        other = true;
    }
    return other;
}

void Host::rest(KeptSnippet& s) {
    s.code = without_library(s);
    s.rests = true;
    agent_.know(s.code);
}

// A code process that starts leaves out what has finished or was replaced and nothing uses, unless something is compiled that could use it.
void Host::rest_finished() {
    if (!settings_.with_agent || agent_.at_work()) return;
    const std::vector<KeptSnippet*> needed = to_load(false);
    const std::set<const KeptSnippet*> stay(needed.begin(), needed.end());
    bool any = false;
    for (KeptSnippet& s : session_.snippets) {
        if (s.rests || stay.contains(&s)) continue;
        rest(s);
        any = true;
    }
    if (any) session_changed(SessionPart::Snippets);
}

std::vector<KeptSnippet*> Host::to_load(bool finished_too) {
    const std::set<uint64_t> used = in_use();
    return with_needs([&](const KeptSnippet& s) { return finished_too || goes_on(s, used); });
}

std::vector<KeptSnippet*> Host::with_needs(const std::function<bool(const KeptSnippet&)>& wanted) {
    std::vector<KeptSnippet*> order;
    std::set<const KeptSnippet*> seen;
    const std::function<void(KeptSnippet&)> add = [&](KeptSnippet& s) {
        if (s.rests || !seen.insert(&s).second) return;
        for (uint32_t id : s.needs)
            if (KeptSnippet* needed = snippet(id)) add(*needed);
        order.push_back(&s);
    };
    for (KeptSnippet& s : session_.snippets)
        if (wanted(s)) add(s);
    return order;
}

void Host::failed(const std::string& why, const std::string& output) {
    const uint64_t id = under_way_->what.id;
    if (under_way_->code) agent_.started(false);
    under_way_.reset();
    if (on_compiled) on_compiled(CompileResult{id, false, why, output});
}

void Host::retire() {
    if (now_) retiring_ = true;
}

// The snippet that was starting goes to the next one, unless it is to blame. Returns why it ended.
Waited Host::ended(bool in_turn, Ending why, uint32_t thread) {
    Crash c;
    c.in_turn = in_turn;
    answered_ = nullptr;
    const std::unique_ptr<Turns> all = std::move(now_->turns);
    const Turns* const turns = &all->thread(thread);
    c.loading = all->loading();
    c.faulted = turns->faulted();
    Clock::time_point started = now_->child->started();
    std::vector<std::string> loading = std::move(now_->loading);
    if (c.faulted != Faulted::None) why = Ending::Died;
    c.what = finish(now_, c.faulted, c.status);
    // A turn past its deadline goes on until the process is killed.
    c.running = turns->running();
    begun_ = turns->begun();
    // A process that died of its own signal crashed, even if a deadline came while it was still dying.
    if (why != Ending::Died && !(WIFSIGNALED(c.status) && WTERMSIG(c.status) == SIGKILL)) why = Ending::Died;
    c.overdue = why == Ending::TurnOverdue;
    c.broken = why == Ending::Broken || why == Ending::Oversize;
    c.load_overdue = why == Ending::LoadOverdue;
    if (why != Ending::Died) c.what = describe(why, c.status);
    blame(c, loading);
    last_end_ = c.what;
    if (under_way_) {
        under_way_->sent.reset();
        under_way_->started.reset();
    }
    if (on_crash) on_crash(c);
    Waited as_turn = why == Ending::TurnOverdue ? Waited::Overdue : c.broken ? Waited::Broken : Waited::Gone;
    if (next_) {
        become_running(std::move(next_));
        return as_turn;
    }
    restarts_.ended(started);
    state_ = CodeProcessState::Waiting;
    return as_turn;
}

void Host::successor_ended(bool overdue) {
    const uint64_t loaded_version = next_->session_version;
    Crash c;
    c.successor = true;
    c.running = next_->turns->running();
    c.loading = next_->turns->loading();
    c.faulted = next_->turns->faulted();
    std::vector<std::string> loading = std::move(next_->loading);
    c.load_overdue = overdue && c.faulted == Faulted::None;
    c.what = finish(next_, c.faulted, c.status);
    if (c.load_overdue) c.what = describe(Ending::LoadOverdue, c.status);
    const size_t snippets_before = session_.snippets.size();
    blame(c, loading);
    retiring_ = !settings_.with_agent && (loaded_version != session_version_ || session_.snippets.size() < snippets_before);
    if (on_crash) on_crash(c);
}

namespace {

// Faults code raises on itself; a kill or exit from outside (the OOM killer, an admin) blames nothing.
bool own_fault(int status) {
    if (!WIFSIGNALED(status)) return false;
    switch (WTERMSIG(status)) {
    case SIGSEGV:
    case SIGBUS:
    case SIGILL:
    case SIGFPE:
    case SIGABRT:
    case SIGTRAP:
    case SIGSYS: return true;
    default: return false;
    }
}

enum class Culprit : uint8_t { None, Turn, Load };

Culprit culprit(const Crash& c) {
    if (c.overdue || c.broken) return Culprit::Turn;
    if (c.load_overdue) return Culprit::Load;
    if (c.faulted != Faulted::None) return c.faulted == Faulted::Load ? Culprit::Load : Culprit::Turn;
    if (!own_fault(c.status)) return Culprit::None;
    if (c.running && !c.loading) return Culprit::Turn;
    if (c.loading && !c.running) return Culprit::Load;
    return Culprit::None;
}

} // namespace

// Never restart into the same failure: the behavior that ran is disabled, a snippet that crashed as it started goes.
void Host::blame(const Crash& c, const std::vector<std::string>& loaded) {
    notice("the code process " + c.what);
    switch (culprit(c)) {
    case Culprit::None: return;
    case Culprit::Turn:
        // What runs once never runs again, so there is nothing to disable.
        if (!c.running || (c.running & kOnceAction) || disabled(c.running)) return;
        disable(c.running);
        notice("behavior " + std::to_string(c.running) + " is disabled: the code process ended while it ran");
        return;
    case Culprit::Load: break;
    }
    // One past its deadline is to blame even if the code process never marked it.
    const bool starting = under_way_ && under_way_->sent && ((c.loading & kStartingSnippet) || (c.load_overdue && !c.loading));
    if (starting) return failed("the code process ended while compiling it: " + c.what + "\n");
    const uint64_t which = c.loading & kMarkerValue;
    if (!(c.loading & kLoadingSnippet) || which >= loaded.size()) return;
    auto it = std::find_if(session_.snippets.begin(), session_.snippets.end(), [&](const KeptSnippet& s) { return s.source == loaded[size_t(which)]; });
    if (it == session_.snippets.end()) return;
    tell(it->agent, "a snippet left the session: the code process ended while loading it:\n" + it->source);
    session_.snippets.erase(it);
    // What uses it has to be compiled without it.
    session_.build.clear();
    session_changed(SessionPart::Snippets);
}

} // namespace dv::code_process
