// The process that runs agents' code: it holds no Clang, maps the board's world and loads what another process compiled.
#include <dlfcn.h>
#include <signal.h>
#include <sys/prctl.h>

#include <exception>

#include "agent/behaviors.hpp"
#include "agent/compiled_types.hpp"
#include "agent/once.hpp"
#include "agent/turn_commands.hpp"
#include "davinci/framework.hpp"
#include "loader.hpp"

namespace {

using namespace code;
using namespace dv::board_process;

std::unique_ptr<Loader> make_loader(Way way, const std::string& path) {
    if (way == Way::Library) return library_loader();
    if (way == Way::Today) return today_loader(path);
    void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) fail(dlerror());
    return std::unique_ptr<Loader>(reinterpret_cast<MakeLoader>(dlsym(library, kMakeLoader))());
}

// Runs what may throw; what it threw, or nothing.
template <class F> std::string thrown_by(F&& run) {
    try {
        run();
        return {};
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "something that is no std::exception";
    }
}

// Links the snippet's code, runs its top-level code and keeps what it registered, as today's compile thread does.
std::string load(Loader& loader, CompiledCode& code, uint64_t* linked, std::vector<SystemEntry>* systems) {
    Behaviors::Scope registering(code.source);
    OnceQueue::Scope replay(OnceQueue::kReplay, nullptr);
    std::string error;
    Loader::Start* start = loader.load(code, &error);
    *linked = now_ns();
    if (start) error = thrown_by(start);
    if (!error.empty()) {
        Behaviors::get().drop();
        return error;
    }
    loader.started();
    keep_records(code.records);
    for (SystemEntry& s : Behaviors::get().commit().systems) systems->push_back(std::move(s));
    return {};
}

void send(uint32_t kind, const Writer& w) {
    if (!send_frame(kSocketFd, kind, w.buf())) std::_Exit(0);
}

void send_memory(uint32_t kind) {
    Writer w;
    w.put(memory_now());
    w.u64(now_ns());
    send(kind, w);
}

} // namespace

int main(int argc, char** argv) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (argc != 4) fail("usage: run_code WAY LOADER WORLD_ADDRESS");
    Way way = Way(std::atoi(argv[1]));
    std::string error;
    WorldPlace place{uintptr_t(std::strtoull(argv[3], nullptr, 16)), kReserve};
    std::unique_ptr<SharedWorld> shared = SharedWorld::map(kSharedFd, place, &error);
    if (!shared) fail(error);
    std::unique_ptr<dv::World> world = shared->make_world();
    TurnCommands commands(*world);
    use_compiled_layouts();
    Loader& loader = *make_loader(way, argv[2]).release();
    send_memory(kReady);

    Frame f;
    while (recv_frame(kSocketFd, f)) {
        uint64_t received = now_ns();
        Reader r(f.body);
        Writer out;
        if (f.kind == kLoad) {
            // Every snippet's code in one message; the answer comes when all of it has run.
            uint64_t linked = 0;
            std::vector<SystemEntry> systems;
            std::string why;
            for (uint64_t n = r.var(); n && why.empty(); --n) {
                CompiledCode code = get_code(r);
                why = load(loader, code, &linked, &systems);
            }
            out.str(why);
            out.u64(received);
            out.u64(linked);
            out.u64(now_ns());
            out.var(systems.size());
            for (const SystemEntry& s : systems) {
                out.str(s.name);
                out.u64(s.behavior);
            }
        } else if (f.kind == kRun) {
            uint64_t behavior = r.u64();
            world->rebind_types();
            uint64_t began = now_ns();
            bool found = false;
            std::string threw = thrown_by([&] { found = Behaviors::get().run_system(behavior, *world); });
            out.str(!found && threw.empty() ? "no such system" : threw);
            out.u64(began);
            put_bytes(out, commands.take());
        } else if (f.kind == kCall) {
            auto* function = reinterpret_cast<int64_t (*)()>(loader.symbol(r.str()));
            int64_t value = 0;
            std::string threw = function ? thrown_by([&] { value = function(); }) : "no such function";
            out.u64(uint64_t(value));
            out.str(threw);
        } else if (f.kind == kTime) {
            std::string name = r.str();
            auto* loop = reinterpret_cast<void (*)(dv::World&)>(name.starts_with("dv_snippet_") ? loader.symbol(name) : dlsym(RTLD_DEFAULT, name.c_str()));
            uint32_t rounds = loop ? r.u32() : 0;
            world->rebind_types();
            out.u32(rounds);
            for (uint32_t i = 0; i < rounds; ++i) {
                uint64_t from = now_ns();
                loop(*world);
                out.u64(now_ns() - from);
            }
        } else if (f.kind == kMemory) {
            send_memory(kMemory);
            continue;
        }
        send(f.kind, out);
    }
    std::_Exit(0);
}
