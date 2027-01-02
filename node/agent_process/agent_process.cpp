#include "agent_process/agent_process.hpp"

#include <unistd.h>

#include <array>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "agent/agents.hpp"
#include "agent/file_worker.hpp"
#include "agent/tools.hpp"
#include "agent/async_process.hpp"
#include "agent/program.hpp"
#include "agent/protocol.hpp"
#include "agent/wire.hpp"
#include "agent_process/shaders.hpp"
#include "compiler/compiler.hpp"
#include "compiler/target.hpp"
#include "davinci/copy.hpp"

namespace dv::agent_process {

namespace {

using namespace code_process;

constexpr const char* kHeaders = "include";
constexpr const char* kClangHeaders = "headers/clang";
constexpr const char* kShaders = "shaders";

// The programs CI hands out carry Clang's headers, DaVinci's and its shaders beside them; a build tree reads its LLVM's and the source's.
std::string beside_program(const char* name) {
    char program[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", program, sizeof(program));
    const std::string path(program, size_t(n > 0 ? n : 0));
    return path.substr(0, path.rfind('/') + 1) + name;
}

compiler::Settings settings_for(const OpenRequest& request) {
    compiler::Settings s;
    s.processor = static_cast<compiler::TargetProcessor>(request.processor);
    const std::string clang = beside_program(kClangHeaders), davinci = beside_program(kHeaders), shaders = beside_program(kShaders);
    s.resource_dir = access(clang.c_str(), R_OK) == 0 ? clang : DV_CLANG_RESOURCE_DIR;
    s.include_dirs = access(davinci.c_str(), R_OK) == 0 ? std::vector{davinci} : std::vector<std::string>{DV_CORE_INCLUDE_DIR, DV_NODE_INCLUDE_DIR};
    s.shader = shader_compiler(access(shaders.c_str(), R_OK) == 0 ? std::vector{shaders} : std::vector<std::string>{DV_SHADERS_DIR, DV_HARFBUZZ_DIR});
    s.exports = request.exports;
    const bool other = compiler::processor_of(s.processor) != compiler::kHostProcessor;
    if (other) {
        const std::string root = s.resource_dir + "/../targets/" + compiler::target_for(s.processor).directory;
        s.exports = {root + "/exports", root + "/lib/libstdc++.so.6", root + "/lib/libgcc_s.so.1", root + "/sysroot/lib64/libc.so.6",
                     root + "/sysroot/lib64/libm.so.6", root + "/sysroot/lib64/libpthread.so.0", root + "/sysroot/lib64/librt.so.1",
                     root + "/sysroot/lib64/libdl.so.2", root + "/sysroot/lib64/libresolv.so.2", root + "/sysroot/lib64/libutil.so.1"};
    }
    s.deadline = std::chrono::milliseconds(request.deadline_ms);
    s.first_number = request.first_number;
    return s;
}

// The board's one session.
class Session {
public:
    void open(const OpenRequest& request) {
        exports_ = request.exports;
        deadline_ = request.deadline_ms;
        std::string error;
        const compiler::Settings settings = settings_for(request);
        target_build_.clear();
        if (compiler::processor_of(settings.processor) != compiler::kHostProcessor) {
            const std::string path = settings.resource_dir + "/../targets/" + compiler::target_for(settings.processor).directory + "/exports";
            std::ifstream in(path);
            std::string magic, build;
            std::getline(in, magic);
            std::getline(in, build);
            if (magic == "DV_EXPORTS_V2" && build.starts_with("build ")) target_build_ = build.substr(6);
            if (target_build_.size() != 40 || target_build_.find_first_not_of("0123456789abcdef") != std::string::npos) {
                problem_ = "the target code process's build identity is unavailable";
                compiler_.reset();
                return;
            }
        }
        compiler_ = compiler::Compiler::open(settings, &error);
        if (!compiler_ && compiler::processor_of(settings.processor) != compiler::kHostProcessor) {
            problem_ = "cannot open the target compiler: " + error;
            return;
        }
        if (!compiler_) quit("no compiler: %s", error.c_str());
        compiler_->on_compile = [] { send_frame(kAgentSocketFd, uint32_t(Msg::Compiling), {}); };
    }

    bool matches(const OpenRequest& request) const {
        return compiler_ && exports_ == request.exports && deadline_ == request.deadline_ms && compiler_->next_number() >= request.first_number;
    }

    void know(std::span<const std::byte> bytes) {
        compiler::Code code;
        if (!compiler_) return;
        if (!compiler::decode(bytes, code)) return check("a snippet's saved code is broken");
        std::string problem = compiler_->know({&code, 1});
        // One that isn't loaded is of no use then, and that's all.
        if (!code.library.empty()) check(std::move(problem));
    }

    void started(bool ok) {
        if (compiler_) check(compiler_->started(ok));
    }

    // The snippet, and all that uses what it changes.
    CompiledCode compile(const CompileRequest& request) {
        compiler::Compiled c;
        if (compiler_) c = compiler_->compile(request.source, request.components, true);
        if (c.lost) check(std::move(c.diagnostics));
        if (!compiler_)
            return {request.id, false, "DaVinci compiles the board's code again first, so this was not compiled; send it again: " + problem_ + "\n", {}, true};
        CompiledCode answer{request.id, c.ok, std::move(c.diagnostics)};
        answer.target_build = target_build_;
        answer.next_number = compiler_->next_number();
        answer.unfit = std::move(c.unfit);
        if (!c.ok) return answer;
        answer.code = compiler::encode(c.code);
        answer.first = encoded(c.first);
        answer.changed = std::move(c.changed);
        if (!answer.changed.empty()) add_again(answer, request.running);
        return answer;
    }

    // Snippets for another build.
    CompiledCode again(const AgainRequest& request) {
        CompiledCode answer{request.id, bool(compiler_)};
        answer.target_build = target_build_;
        if (!compiler_) answer.diagnostics = problem_;
        if (compiler_) add_again(answer, request.snippets);
        started(true);
        return answer;
    }

private:
    static std::vector<std::vector<std::byte>> encoded(const std::vector<compiler::Code>& codes) {
        std::vector<std::vector<std::byte>> all;
        for (const compiler::Code& code : codes) all.push_back(compiler::encode(code));
        return all;
    }

    void add_again(CompiledCode& answer, const std::vector<uint32_t>& snippets) {
        compiler::Again made = compiler_->again(snippets);
        answer.users = encoded(made.codes);
        answer.changed.insert(answer.changed.end(), made.changed.begin(), made.changed.end());
        answer.unfit = std::move(made.unfit);
        answer.next_number = compiler_->next_number();
    }

    // A compiler that couldn't take something in is of no more use.
    void check(std::string problem) {
        if (problem.empty()) return;
        problem_ = std::move(problem);
        compiler_.reset();
    }

    std::unique_ptr<compiler::Compiler> compiler_;
    std::string problem_, target_build_;
    std::vector<std::string> exports_;
    uint32_t deadline_ = 0;
};

class Sessions {
public:
    void open(const OpenRequest& request) {
        size_t target = request.processor ? request.processor : compiler::kHostProcessor;
        if (!request.processor && compiler::kHostProcessor == 2 && compiler::has_lse()) target = 3;
        auto& slot = sessions_[target];
        if (!request.reuse || !slot || !slot->matches(request)) {
            slot = std::make_unique<Session>();
            slot->open(request);
        }
        current_ = slot.get();
    }
    Session& current() { return current_ ? *current_ : empty_; }

private:
    std::array<std::unique_ptr<Session>, 4> sessions_;
    Session empty_;
    Session* current_ = nullptr;
};

std::string directory_from_hex(const char* hex) {
    std::string result;
    const auto digit = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    while (*hex) {
        if (!hex[1]) return {};
        const int high = digit(hex[0]), low = digit(hex[1]);
        if (high < 0 || low < 0 || (high == 0 && low == 0)) return {};
        result += char(high * 16 + low);
        hex += 2;
    }
    return result;
}

// Each on a thread and a copy of its own, beside the compiler; how it ended is said beside the copy.
void run(const RunRequest& what, const Systems& systems, const agents::ModelFactory& model) {
    std::thread([what, &systems, &model] {
        run_agent_copy(what.place, [&]() -> World::SystemFn {
            constexpr const char* tools_prefix = "davinci.tools:";
            if (what.system.starts_with(tools_prefix)) {
                const char* first = what.system.c_str() + std::char_traits<char>::length(tools_prefix);
                char* end = nullptr;
                const Id entity{std::strtoull(first, &end, 10)};
                const Id boundary{end && *end == ':' ? std::strtoull(end + 1, &end, 10) : 0};
                const std::string directory = end && *end == ':' ? directory_from_hex(end + 1) : std::string{};
                return [entity, boundary, directory](World& w) { agents::tools(w, entity, boundary, directory); };
            }
            constexpr const char* prefix = "davinci.agent:";
            if (what.system.starts_with(prefix)) {
                const Id entity{std::strtoull(what.system.c_str() + std::char_traits<char>::length(prefix), nullptr, 10)};
                return [entity, &model](World& w) { agents::loop(w, entity, model); };
            }
            return systems.at(what.system);
        });
    }).detach();
}

void answer(Sessions& sessions, const Systems& systems, const agents::ModelFactory& model, agents::ModelRoutes* routes, const Frame& f) {
    Session& session = sessions.current();
    const std::span<const std::byte> body = f.body;
    OpenRequest open;
    CompileRequest compile;
    AgainRequest again;
    RunRequest what;
    if (f.kind == uint32_t(Msg::MakerSetup)) {
        if (routes && !agents::decode_model_routes(body, *routes)) quit("invalid maker setup");
    }
    else if (f.kind == uint32_t(Msg::Open) && decode(body, open)) sessions.open(open);
    else if (f.kind == uint32_t(Msg::Know)) session.know(body);
    else if (f.kind == uint32_t(Msg::Started) && body.size() == 1) session.started(body[0] != std::byte(0));
    else if (f.kind == uint32_t(Msg::Compile) && decode(body, compile)) send_frame(kAgentSocketFd, uint32_t(Msg::Code), encode(session.compile(compile)));
    else if (f.kind == uint32_t(Msg::Again) && decode(body, again)) send_frame(kAgentSocketFd, uint32_t(Msg::Code), encode(session.again(again)));
    else if (f.kind == uint32_t(Msg::Run) && decode(body, what)) run(what, systems, model);
    else quit("unexpected frame %u", f.kind);
}

} // namespace

void run_agent_process(int argc, char** argv, const Systems& systems, const agents::ModelFactory& model, agents::ModelRoutes* routes) {
    if (argc == 3 && std::strcmp(argv[1], "--davinci-file-worker") == 0) {
        const int result = agents::file_worker(argv[2]);
        std::cout.flush();
        std::_Exit(result);
    }
    const ProgramArgs args = parse_program_args(argc, argv);
    map_board(args.place);
    begin_program(args);
    Sessions sessions;
    for (Frame f; recv_frame(kAgentSocketFd, f);) answer(sessions, systems, model, routes, f);
    std::_Exit(0);
}

} // namespace dv::agent_process
