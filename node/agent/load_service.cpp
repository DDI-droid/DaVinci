#include "agent/load_service.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <functional>
#include <stdexcept>

#include "agent/behaviors.hpp"
#include "agent/compiled_types.hpp"
#include "agent/once.hpp"
#include "agent/shaders.hpp"
#include "agent/wire.hpp"
#include "compiler/loader.hpp"

namespace dv::code_process {

namespace {

using compiler::Loader;

// What the board process left in the file, whose memory is then given back.
std::vector<std::byte> take_code_file() {
    struct stat file{};
    if (fstat(kCodeFd, &file) != 0) quit("the board process gave no file with the session's code");
    std::vector<std::byte> bytes(size_t(file.st_size));
    for (size_t at = 0; at < bytes.size();) {
        const ssize_t n = pread(kCodeFd, bytes.data() + at, bytes.size() - at, off_t(at));
        if (n <= 0) quit("the session's code cannot be read");
        at += size_t(n);
    }
    close(kCodeFd);
    return bytes;
}

// The functions of started code that can be a system's or an observer's, each by its name.
std::vector<std::pair<std::string, PlainCode>> functions_of(const Loader& loader, const compiler::Code& code) {
    std::vector<std::pair<std::string, PlainCode>> all;
    for (const compiler::Function& f : code.functions)
        if (void* at = loader.symbol(f.symbol)) all.emplace_back(f.name, PlainCode{at, f.takes});
    return all;
}

// By the behaviors that the functions have here, which commit() gave them.
OnIPads on_ipads(const Loader& loader, const compiler::Code& code) {
    OnIPads all;
    for (const compiler::IPadSystem& s : code.ipad.systems) {
        const uint64_t behavior = s.symbol.empty() ? 0 : Behaviors::get().behavior(loader.symbol(s.symbol));
        if (behavior || s.symbol.empty()) all.emplace_back(s.name, behavior);
    }
    return all;
}

Brought brought(uint32_t snippet, const Registered& registered, OnIPads there) {
    Brought b{snippet, {}, registered.functions, std::move(there)};
    for (const SystemEntry& s : registered.systems)
        if (s.behavior) b.behaviors.push_back(s.behavior);
    for (const ObserverEntry& o : registered.observers) b.behaviors.push_back(o.behavior);
    return b;
}

// Loads one snippet's code and runs its top-level code; what that registered is kept only if it ran through.
Loader::Started start(Loader& loader, std::span<const std::byte> bytes, Registered& registered) {
    compiler::Code code;
    if (!compiler::decode(bytes, code)) return {false, "its saved code is broken"};
    // Only the compiler has a use for it.
    if (code.library.empty()) return {true, {}};
    Behaviors::Scope registering(code.source);
    Loader::Started started = loader.start(code);
    if (!started.ok) {
        Behaviors::get().drop();
        return started;
    }
    keep_records(code.records);
    keep_records(code.used_records);
    keep_shaders(std::move(code.shaders));
    keep_shaders(std::move(code.used_shaders));
    Registered now = Behaviors::get().commit(functions_of(loader, code));
    registered.snippets.push_back(brought(code.id, now, on_ipads(loader, code)));
    for (SystemEntry& s : now.systems) registered.systems.push_back(std::move(s));
    for (ObserverEntry& o : now.observers) registered.observers.push_back(std::move(o));
    registered.functions.insert(registered.functions.end(), now.functions.begin(), now.functions.end());
    return started;
}

// Calls next(i) before snippet i runs.
LoadResult load_session(Loader& loader, const std::function<void(uint64_t)>& next) {
    const std::vector<std::byte> all = take_code_file();
    OnceQueue::Scope replay(OnceQueue::kReplay, nullptr);
    LoadResult result;
    Reader r(all);
    for (uint64_t i = 0; !r.done(); ++i) {
        const auto [code, size] = r.bytes();
        // It didn't compile for this build, as its author knows.
        if (!size) {
            ++result.failed;
            continue;
        }
        next(i);
        const Loader::Started started = start(loader, {code, size}, result.registered);
        if (!started.ok) result.diagnostics += "snippet " + std::to_string(i + 1) + ": " + started.what + "\n";
        ++(started.ok ? result.loaded : result.failed);
    }
    Behaviors::get().take_over();
    return result;
}

// A new snippet, and the board's that start again with it, of which the board already has all they registered. None of it runs before the turn that says so.
CompileResult start_one(CodeProcessRuntime& rt, Loader& loader, const StartRequest& req) {
    CompileResult result{req.id, true};
    Registered known;
    const auto run = [&](std::span<const std::byte> code, Registered& registered) {
        if (!result.ok) return;
        const Loader::Started started = start(loader, code, registered);
        result.ok = started.ok;
        if (!started.ok) result.diagnostics = "compiled, but it did not start: " + started.what + "\n";
    };
    const auto run_again = [&](const std::vector<std::vector<std::byte>>& codes) {
        OnceQueue::Scope replay(OnceQueue::kReplay, nullptr);
        for (const std::vector<std::byte>& code : codes) run(code, known);
    };
    Behaviors::get().forget_kept();
    rt.turns().set_loading(kStartingSnippet | req.id);
    run_again(req.first);
    {
        OnceQueue::Scope scope(req.id, &result.output);
        run(req.code, result.registered);
        result.once = uint32_t(OnceQueue::get().queued(req.id));
    }
    run_again(req.users);
    rt.turns().set_loading(0);
    if (!result.ok) return {req.id, false, result.diagnostics, result.output};
    for (Brought& b : known.snippets) result.registered.snippets.push_back(std::move(b));
    return result;
}

} // namespace

World::SystemFn load_system(const std::string& behavior) {
    // What it loads is used until the process ends.
    static Loader loader;
    const LoadResult loaded = load_session(loader, [](uint64_t) {});
    return [behavior = std::strtoull(behavior.c_str(), nullptr, 10), why = "its code doesn't load\n" + loaded.diagnostics](World& copy) {
        OnceQueue::get().print_on(copy);
        if (!Behaviors::get().run(behavior, copy)) throw std::runtime_error(why);
    };
}

void serve_loads(CodeProcessRuntime& rt) {
    CodeProcessRuntime::as_thread(Faulted::Load, rt.turns());
    // First of all, so that none of agents' own libraries are on the list.
    rt.send(uint32_t(Msg::Hello), encode(Hello{compiler::build(), compiler::exporting_files()}));
    Loader loader;
    Frame f;
    if (!recv_frame(rt.control(), f) || f.kind != uint32_t(Msg::Load)) quit("the board process sent no Load first");
    const LoadResult loaded = load_session(loader, [&](uint64_t i) { rt.turns().set_loading(kLoadingSnippet | i); });
    rt.turns().set_loading(0);
    rt.turns().set_resident(resident_bytes());
    rt.send(uint32_t(Msg::Ready), encode(loaded));
    while (recv_frame(rt.control(), f)) {
        StartRequest req;
        if (f.kind != uint32_t(Msg::Start) || !decode(f.body, req)) quit("unexpected control frame %u", f.kind);
        const CompileResult result = start_one(rt, loader, req);
        rt.turns().set_resident(resident_bytes());
        rt.send(uint32_t(Msg::Compiled), encode(result));
    }
    std::_Exit(0);
}

} // namespace dv::code_process
