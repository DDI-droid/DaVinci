// The process that runs the tests' snippets: a small world, the loader, and no LLVM.
#include <signal.h>
#include <sys/prctl.h>

#include <chrono>
#include <cstdlib>
#include <exception>
#include <map>
#include <span>

#include "api.hpp"
#include "compiler/loader.hpp"
#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "talk.hpp"

namespace {

using System = std::function<void(dv::World&)>;

// What the snippet starting now has registered, and what started ones did.
std::map<std::string, System> g_starting, g_systems;
std::map<std::string, dv::TypeDesc, std::less<>> g_layouts;

const dv::TypeDesc* layout_of(std::string_view cxx_name) {
    auto it = g_layouts.find(cxx_name);
    return it == g_layouts.end() ? nullptr : &it->second;
}

void start(dv::compiler::Loader& loader, dv::Reader& r, dv::Writer& answer) {
    dv::compiler::Code code;
    const size_t bytes = r.left();
    if (!decode(std::span(r.raw(bytes), bytes), code)) std::_Exit(2);
    g_starting.clear();
    const dv::compiler::Loader::Started started = loader.start(code);
    if (started.ok) {
        for (const dv::compiler::Record& record : code.records) g_layouts.emplace(record.cxx_name, record.desc);
        for (auto& [name, run] : g_starting) g_systems[name] = std::move(run);
    }
    answer.u8(started.ok);
    answer.str(started.what);
}

void call(const dv::compiler::Loader& loader, const std::string& name, dv::Writer& answer) {
    auto* function = reinterpret_cast<int64_t (*)()>(loader.symbol(name));
    std::string threw = function ? "" : "no such function";
    int64_t value = 0;
    try {
        if (function) value = function();
    } catch (const std::exception& e) {
        threw = e.what();
    }
    answer.put(value);
    answer.str(threw);
}

void run(dv::World& world, const std::string& name, dv::Writer& answer) {
    const int64_t began = std::chrono::steady_clock::now().time_since_epoch().count();
    auto system = g_systems.find(name);
    if (system != g_systems.end()) system->second(world);
    answer.u8(system != g_systems.end());
    answer.put(began);
}

} // namespace

void test::system(std::string name, std::function<void(dv::World&)> fn) { g_starting[std::move(name)] = std::move(fn); }

dv::Hash128 dv::code_process::shader(World&, const char*) { return {}; }

int main(int, char** argv) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    // As the node's own process for agents' code: a dump of the world would hold up the news of a crash by seconds.
    prctl(PR_SET_DUMPABLE, 0);
    const int socket = std::atoi(argv[1]);
    dv::set_compiled_layouts(layout_of);
    dv::World& world = *dv::World::create(0, size_t(1) << 32).release();
    dv::register_framework(world);
    const dv::Id root = world.create();
    for (int i = 0; i < 3; ++i) world.set(world.create(root), dv::Placement{});
    dv::compiler::Loader loader;

    std::vector<std::byte> message;
    while (test::receive_message(socket, message)) {
        dv::Reader r(message);
        dv::Writer answer;
        switch (test::Ask(r.u8())) {
        case test::Ask::Start: start(loader, r, answer); break;
        case test::Ask::Call: call(loader, r.str(), answer); break;
        case test::Ask::Run: run(world, r.str(), answer); break;
        case test::Ask::Files:
            for (const std::string& file : dv::compiler::exporting_files()) answer.str(file);
            break;
        }
        test::send_message(socket, answer.buf());
    }
    std::_Exit(0);
}
