#include "agent/compile_service.hpp"

#include <cstdlib>

#include "agent/wire.hpp"

namespace dv::agent {

namespace {

LoadResult load(AgentRuntime& rt, Engine& engine, const LoadRequest& req) {
    LoadResult r;
    for (size_t i = 0; i < req.sources.size(); ++i) {
        rt.turns().set_running(kLoadingSnippet | i);
        Compiled c = engine.compile(req.sources[i]);
        if (c.ok) {
            ++r.loaded;
            continue;
        }
        ++r.failed;
        r.diagnostics += c.diagnostics;
    }
    rt.turns().set_running(0);
    return r;
}

} // namespace

void serve_compiles(AgentRuntime& rt, Engine& engine) {
    Frame f;
    LoadRequest first;
    if (!recv_frame(rt.control(), f) || f.kind != uint32_t(Msg::Load) || !decode(f.body, first)) quit("the main process sent no Load first");
    rt.send(uint32_t(Msg::Ready), encode(load(rt, engine, first)));
    while (recv_frame(rt.control(), f)) {
        CompileRequest req;
        if (f.kind != uint32_t(Msg::Compile) || !decode(f.body, req)) quit("unexpected control frame %u", f.kind);
        Compiled c = engine.compile(req.source);
        rt.send(uint32_t(Msg::Compiled), encode(CompileResult{req.id, c.ok, c.diagnostics}));
    }
    std::_Exit(0);
}

} // namespace dv::agent
