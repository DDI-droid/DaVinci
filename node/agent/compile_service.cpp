#include "agent/compile_service.hpp"

#include <cstdlib>

#include "agent/behaviors.hpp"
#include "agent/compiled_types.hpp"
#include "agent/once.hpp"
#include "agent/wire.hpp"

namespace dv::agent {

namespace {

// Compiles one snippet; its structs' layouts and the behaviors it registered are kept only if it compiled, the layouts
// first, so the event types its observers hear are described, and a behavior that runs finds them.
Compiled compile_registering(Engine& engine, std::string_view source, Registered& registered) {
    Behaviors::Scope registering(source);
    Compiled c = engine.compile(source);
    if (!c.ok) {
        Behaviors::get().drop();
        return c;
    }
    keep_records(c.records);
    Registered now = Behaviors::get().commit();
    for (SystemEntry& s : now.systems) registered.systems.push_back(std::move(s));
    for (ObserverEntry& o : now.observers) registered.observers.push_back(std::move(o));
    return c;
}

LoadResult load(AgentRuntime& rt, Engine& engine, const LoadRequest& req) {
    OnceQueue::Scope replay(OnceQueue::kReplay, nullptr);
    LoadResult r;
    for (size_t i = 0; i < req.sources.size(); ++i) {
        rt.turns().set_compiling(kLoadingSnippet | i);
        Compiled c = compile_registering(engine, req.sources[i], r.registered);
        if (c.ok) {
            ++r.loaded;
            continue;
        }
        ++r.failed;
        r.diagnostics += c.diagnostics;
    }
    rt.turns().set_compiling(0);
    return r;
}

} // namespace

void serve_compiles(AgentRuntime& rt, Engine& engine) {
    AgentRuntime::as_thread(Faulted::Compile);
    Frame f;
    LoadRequest first;
    if (!recv_frame(rt.control(), f) || f.kind != uint32_t(Msg::Load) || !decode(f.body, first)) quit("the main process sent no Load first");
    LoadResult loaded = load(rt, engine, first);
    rt.turns().set_resident(resident_bytes());
    rt.send(uint32_t(Msg::Ready), encode(loaded));
    bool damaged = false;
    while (recv_frame(rt.control(), f)) {
        CompileRequest req;
        if (f.kind != uint32_t(Msg::Compile) || !decode(f.body, req)) quit("unexpected control frame %u", f.kind);
        CompileResult result{req.id};
        // A damaged session compiles nothing more; the main process sends these on to the fresh one.
        if (damaged) {
            result.not_compiled = true;
            rt.send(uint32_t(Msg::Compiled), encode(result));
            continue;
        }
        rt.turns().set_compiling(kCompilingSnippet | req.id);
        Compiled c;
        {
            OnceQueue::Scope scope(req.id, &result.output);
            c = compile_registering(engine, req.source, result.registered);
        }
        rt.turns().set_compiling(0);
        if (!c.ok) OnceQueue::get().drop(req.id);
        result.ok = c.ok;
        result.diagnostics = c.diagnostics;
        result.once = uint32_t(OnceQueue::get().queued(req.id));
        result.damaged = c.damaged;
        damaged = c.damaged;
        rt.turns().set_resident(resident_bytes());
        rt.send(uint32_t(Msg::Compiled), encode(result));
    }
    std::_Exit(0);
}

} // namespace dv::agent
