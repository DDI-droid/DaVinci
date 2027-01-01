#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <xxhash.h>

#include "agent_board.hpp"
#include "agent/wire.hpp"
#include "agent/behaviors.hpp"
#include "agent/program.hpp"
#include "agent/remote_systems.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/payloads.hpp"
#include "cross_source.hpp"

using namespace agent_board;

namespace {

class AgentChild {
public:
    AgentChild() {
        REQUIRE(board_);
        int ends[2];
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0);
        const std::string parent = std::to_string(getpid()), place = world_arg(board_->place());
        pid_ = fork();
        REQUIRE(pid_ >= 0);
        if (!pid_) {
            // Out of the way first, so that neither takes the other's number.
            const int world = fcntl(board_->fd(), F_DUPFD_CLOEXEC, 16), wire = fcntl(ends[1], F_DUPFD_CLOEXEC, 16);
            if (dup2(world, kWorldFd) < 0 || dup2(wire, kAgentSocketFd) < 0) _exit(126);
            execl(DV_AGENT_PROCESS_BIN, DV_AGENT_PROCESS_BIN, "--parent", parent.c_str(), "--world", place.c_str(), nullptr);
            _exit(127);
        }
        close(ends[1]);
        socket_ = ends[0];
        timeval wait{30, 0};
        REQUIRE(setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) == 0);
    }
    ~AgentChild() {
        if (socket_ >= 0) close(socket_);
        if (pid_ > 0) { kill(pid_, SIGKILL); waitpid(pid_, nullptr, 0); }
    }
    void select(uint8_t processor, uint32_t first_number = 1) {
        OpenRequest request;
        request.processor = processor;
        request.deadline_ms = 30000;
        request.first_number = first_number;
        request.reuse = true;
        REQUIRE(send_frame(socket_, uint32_t(Msg::Open), encode(request)));
    }
    CompiledCode compile(uint64_t id, const std::string& source) {
        REQUIRE(send_frame(socket_, uint32_t(Msg::Compile), encode(CompileRequest{id, 0, source})));
        Frame frame;
        do { REQUIRE(recv_frame(socket_, frame)); } while (frame.kind == uint32_t(Msg::Compiling));
        REQUIRE(frame.kind == uint32_t(Msg::Code));
        CompiledCode result;
        REQUIRE(decode(frame.body, result));
        return result;
    }
    void started() {
        const std::byte yes[]{std::byte{1}};
        REQUIRE(send_frame(socket_, uint32_t(Msg::Started), yes));
    }
private:
    // An agent process always has a board; this one stays empty.
    std::unique_ptr<SharedWorld> board_ = SharedWorld::create(0, test_place(), nullptr);
    pid_t pid_ = 0;
    int socket_ = -1;
};

} // namespace

TEST_CASE("cross processor placement gives each node its own library") {
    ScratchDir disk;
    AgentBoard board;
    auto saver = std::make_unique<save::Saver>(*board.world, disk.path, 1);
    REQUIRE(board.attach());
    World& w = *board.world;
#if defined(__aarch64__)
    constexpr ProcessorType host = ProcessorType::Arm64, foreign = ProcessorType::X64;
    constexpr unsigned host_machine = 183, foreign_machine = 62;
#else
    constexpr ProcessorType host = ProcessorType::X64, foreign = ProcessorType::Arm64;
    constexpr unsigned host_machine = 62, foreign_machine = 183;
#endif
    const auto machine = [&](ProcessorType processor) {
        const Id id = w.create(board.root);
        w.set(id, Node{});
        w.set(id, Processor{processor});
        w.set(id, TreeSystems{});
        return id;
    };
    const Id first = machine(host), second = machine(foreign);
    const Id end = w.create(board.root);
    w.set(end, Connection{.peer = second});
    w.set(end, ConnectionState{.status = ConnectionStatus::Up});
    board.step();
    const uint64_t before = board.code_process_controller->host().agent_process().compiles();
    const std::string source = std::string(kHeaders) + R"cpp(
static void cross_node(dv::World& w) { w.query<dv::StepRate>().each([](dv::Id, dv::StepRate& rate) { rate.hz += 1; }); }
)cpp" + "dv::code_process::system(dv::Machine{" + id_of(first) + "}, \"same cross system\", cross_node);\n" +
                               "dv::code_process::system(dv::Machine{" + id_of(second) + "}, \"same cross system\", cross_node);\n";
    const CompileResult put = board.compile(source);
    REQUIRE_MESSAGE(put.ok, put.diagnostics);
    const auto listed = [&](Id id) {
        for (const auto& s : tree_systems::list(*board.world, id).value_or(std::vector<tree_systems::Listed>{}))
            if (s.name == "same cross system") return s;
        return tree_systems::Listed{};
    };
    REQUIRE(board.step_until([&] { const auto s = listed(second); return bool(s.code) || s.crashed; }));
    const auto a = listed(first), b = listed(second);
    REQUIRE_MESSAGE(!b.crashed, b.why);
    REQUIRE(a.code);
    REQUIRE(b.code);
    CHECK(a.code != b.code);
    const auto elf_machine = [&](Hash128 hash) {
        const PayloadBytes* bytes = w.payloads().fetch(hash, w.step_number());
        REQUIRE(bytes);
        REQUIRE(bytes->size() >= 20);
        const auto* p = reinterpret_cast<const unsigned char*>(bytes->data());
        REQUIRE((p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F'));
        return unsigned(p[18]) | (unsigned(p[19]) << 8);
    };
    CHECK(elf_machine(a.code) == host_machine);
    CHECK(elf_machine(b.code) == foreign_machine);
    const auto& agent = board.code_process_controller->host().agent_process();
    const uint64_t requests = agent.compiles();
    CHECK(requests >= before + 2);
    w.set(end, ConnectionState{.status = ConnectionStatus::Down});
    for (int i = 0; i < 50; ++i) board.step();
    w.set(end, ConnectionState{.status = ConnectionStatus::Up});
    for (int i = 0; i < 1000; ++i) board.step();
    CHECK(board.code_process_controller->host().agent_process().compiles() == requests);
    CHECK(listed(second).code == b.code);
    restart_from_disk(board, saver, disk.path);
    REQUIRE(board.attach());
    for (int i = 0; i < 1000; ++i) board.step();
    CHECK(listed(second).code == b.code);
}

TEST_CASE("cross processor placement keeps the old version when a replacement fails") {
    AgentBoard board;
    REQUIRE(board.attach());
    World& w = *board.world;
#if defined(__aarch64__)
    constexpr ProcessorType foreign = ProcessorType::X64;
    const std::string fail_target = "#if defined(__x86_64__)\n#error deliberate_replacement_error\n#endif\n";
#else
    constexpr ProcessorType foreign = ProcessorType::Arm64;
    const std::string fail_target = "#if defined(__aarch64__)\n#error deliberate_replacement_error\n#endif\n";
#endif
    const Id node = w.create(board.root);
    w.set(node, Node{});
    w.set(node, Processor{foreign});
    w.set(node, TreeSystems{});
    board.step();
    const auto listed = [&] {
        for (const auto& s : tree_systems::list(w, node).value_or(std::vector<tree_systems::Listed>{}))
            if (s.name == "cross version") return s;
        return tree_systems::Listed{};
    };
    const std::string first = std::string(kHeaders) + "static void cross_first(dv::World&) {}\n" +
                              "dv::code_process::system(dv::Machine{" + id_of(node) + "}, \"cross version\", cross_first);\n";
    const CompileResult put = board.compile(first, 7);
    REQUIRE_MESSAGE(put.ok, put.diagnostics);
    REQUIRE(board.step_until([&] { const auto s = listed(); return bool(s.code) || s.crashed; }));
    const auto previous = listed();
    REQUIRE_MESSAGE((!previous.crashed && bool(previous.code)), previous.why);
    const std::string next = std::string(kHeaders) + fail_target + "static void cross_next(dv::World&) {}\n" +
                             "dv::code_process::replace_system(dv::Machine{" + id_of(node) + "}, \"cross version\", cross_next);\n";
    const CompileResult replace = board.compile(next, 9);
    REQUIRE_MESSAGE(replace.ok, replace.diagnostics);
    REQUIRE(board.step_until([&] { return listed().why.find("deliberate_replacement_error") != std::string::npos; }));
    CHECK(listed().code == previous.code);
    CHECK_FALSE(listed().crashed);
    CHECK(listed().author.agent == 7);
    const std::string corrected = std::string(kHeaders) + "static void cross_fixed(dv::World&) {}\n" +
                                  "dv::code_process::replace_system(dv::Machine{" + id_of(node) + "}, \"cross version\", cross_fixed);\n";
    const CompileResult fixed = board.compile(corrected, 9);
    REQUIRE_MESSAGE(fixed.ok, fixed.diagnostics);
    REQUIRE(board.step_until([&] { const auto s = listed(); return (s.code && s.code != previous.code) || s.crashed; }));
    CHECK_FALSE(listed().crashed);
    CHECK(listed().why.empty());
    CHECK(listed().code != previous.code);
    CHECK(listed().author.agent == 9);
}

TEST_CASE("cross processor failed replacements leave DaVinci's system and observer running") {
    AgentBoard board;
    REQUIRE(board.attach());
    World& w = *board.world;
#if defined(__aarch64__)
    constexpr ProcessorType foreign = ProcessorType::X64;
    const std::string fail_target = "#if defined(__x86_64__)\n#error deliberate_own_error\n#endif\n";
#else
    constexpr ProcessorType foreign = ProcessorType::Arm64;
    const std::string fail_target = "#if defined(__aarch64__)\n#error deliberate_own_error\n#endif\n";
#endif
    const Id node = w.create(board.root);
    w.set(node, Node{});
    w.set(node, Processor{foreign});
    w.set(node, TreeSystems{});
    tree_systems::Listed clock, order;
    clock.name = "dv.video.clock";
    order.name = "dv.order";
    order.phase = World::Phase::Observers;
    tree_systems::set_list(w, node, {clock, order});
    board.step();
    const std::string source = std::string(kHeaders) + "#include \"davinci/lib/routing.hpp\"\n" + fail_target + R"cpp(
static void own_clock_replacement(dv::World&) {}
static void own_order_replacement(dv::World&, dv::Id, const dv::input::Tap&) {}
)cpp" + "dv::code_process::replace_system(dv::Machine{" + id_of(node) + "}, \"dv.video.clock\", own_clock_replacement);\n" +
        "dv::code_process::on<dv::input::Tap>(dv::Machine{" + id_of(node) + "}, \"dv.order\", own_order_replacement);\n";
    const CompileResult put = board.compile(source, 7);
    REQUIRE_MESSAGE(put.ok, put.diagnostics);
    const auto listed = [&] { return tree_systems::list(w, node).value_or(std::vector<tree_systems::Listed>{}); };
    REQUIRE(board.step_until([&] {
        const auto all = listed();
        return std::count_if(all.begin(), all.end(), [](const auto& s) { return s.why.find("deliberate_own_error") != std::string::npos; }) == 2;
    }));
    const auto all = listed();
    for (const char* name : {"dv.video.clock", "dv.order"}) {
        const auto at = std::find_if(all.begin(), all.end(), [&](const auto& s) { return s.name == name; });
        REQUIRE(at != all.end());
        CHECK_FALSE(at->code);
        CHECK_FALSE(at->crashed);
        CHECK(at->runs());
        CHECK(at->why.find("deliberate_own_error") != std::string::npos);
    }
    auto remote = test_world(201);
    board::Library library(*remote);
    const Id root = library.open(), machine = remote->create(root);
    remote->set(machine, TreeSystems{});
    tree_systems::set_list(*remote, machine, all);
    tree_systems::Follower follower(*remote, nullptr);
    follower.follow(machine);
    CHECK(remote->has_system("dv.video.clock"));
    CHECK(remote->has_observer("dv.order"));
    const Id item = remote->create(root);
    remote->set(item, Placement{});
    video::Video v{}; v.duration = 1; v.anchor_position = 2; v.playing = 1; v.anchor_hz = 60;
    remote->set(item, v);
    remote->step();
    CHECK_FALSE(remote->get<video::Video>(item)->playing);
    CHECK(order::key_of(*remote->get<Placement>(item)) != 0);
}

TEST_CASE("cross processor placement shares one target compile across 64 node lists") {
    AgentBoard board;
    REQUIRE(board.attach());
    World& w = *board.world;
#if defined(__aarch64__)
    constexpr ProcessorType foreign = ProcessorType::X64;
#else
    constexpr ProcessorType foreign = ProcessorType::Arm64;
#endif
    std::vector<Id> nodes;
    for (int i = 0; i < 64; ++i) {
        const Id id = w.create(board.root);
        w.set(id, Node{});
        w.set(id, Processor{foreign});
        w.set(id, TreeSystems{});
        nodes.push_back(id);
    }
    board.step();
    const uint64_t before = board.code_process_controller->host().agent_process().compiles();
    const std::string source = std::string(kHeaders) + R"cpp(
static void many_nodes(dv::World&) {}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "many nodes", many_nodes); });
});
)cpp";
    const CompileResult put = board.compile(source);
    REQUIRE_MESSAGE(put.ok, put.diagnostics);
    const auto listed = [&](Id id) {
        for (const auto& s : tree_systems::list(w, id).value_or(std::vector<tree_systems::Listed>{}))
            if (s.name == "many nodes") return s;
        return tree_systems::Listed{};
    };
    REQUIRE(board.step_until([&] { const auto s = listed(nodes.front()); return bool(s.code) || s.crashed; }));
    REQUIRE_MESSAGE(!listed(nodes.front()).crashed, listed(nodes.front()).why);
    REQUIRE(board.step_until([&] {
        return std::all_of(nodes.begin(), nodes.end(), [&](Id id) { return bool(listed(id).code); });
    }));
    const Hash128 library = listed(nodes.front()).code;
    for (Id id : nodes) CHECK(listed(id).code == library);
    CHECK(board.code_process_controller->host().agent_process().compiles() == before + 2);
    const std::string more = std::string(kHeaders) + "static void another_node(dv::World&) {}\n" +
                             "dv::code_process::system(dv::Machine{" + id_of(nodes.front()) + "}, \"another node system\", another_node);\n";
    const CompileResult added = board.compile(more);
    REQUIRE_MESSAGE(added.ok, added.diagnostics);
    tree_systems::Listed another;
    REQUIRE(board.step_until([&] {
        for (const auto& s : tree_systems::list(*board.world, nodes.front()).value_or(std::vector<tree_systems::Listed>{}))
            if (s.name == "another node system") { another = s; return bool(s.code) || s.crashed; }
        return false;
    }));
    REQUIRE_MESSAGE(!another.crashed, another.why);
    REQUIRE(another.code);
    CHECK(board.code_process_controller->host().agent_process().compiles() == before + 4);
}

TEST_CASE("cross processor placement keeps a target compile error on that system") {
    AgentBoard board;
    REQUIRE(board.attach());
    World& w = *board.world;
#if defined(__aarch64__)
    constexpr ProcessorType host = ProcessorType::Arm64, foreign = ProcessorType::X64;
    const std::string fail_target = "#if defined(__x86_64__)\n#error deliberate_target_error\n#endif\n";
#else
    constexpr ProcessorType host = ProcessorType::X64, foreign = ProcessorType::Arm64;
    const std::string fail_target = "#if defined(__aarch64__)\n#error deliberate_target_error\n#endif\n";
#endif
    const auto machine = [&](ProcessorType processor) {
        const Id id = w.create(board.root);
        w.set(id, Node{});
        w.set(id, Processor{processor});
        w.set(id, TreeSystems{});
        return id;
    };
    const Id first = machine(host), second = machine(foreign);
    board.step();
    const std::string source = std::string(kHeaders) + fail_target + R"cpp(
static void error_node(dv::World& w) { w.query<dv::StepRate>().each([](dv::Id, dv::StepRate& r) { r.hz += 1; }); }
)cpp" + "dv::code_process::system(dv::Machine{" + id_of(first) + "}, \"cross error\", error_node);\n" +
                               "dv::code_process::system(dv::Machine{" + id_of(second) + "}, \"cross error\", error_node);\n";
    const CompileResult put = board.compile(source);
    REQUIRE_MESSAGE(put.ok, put.diagnostics);
    const auto listed = [&](Id id) {
        for (const auto& s : tree_systems::list(w, id).value_or(std::vector<tree_systems::Listed>{}))
            if (s.name == "cross error") return s;
        return tree_systems::Listed{};
    };
    REQUIRE(board.step_until([&] { return listed(second).crashed; }));
    const auto local = listed(first), target = listed(second);
    CHECK(local.code);
    CHECK_FALSE(local.crashed);
    CHECK_MESSAGE(target.why.find("deliberate_target_error") != std::string::npos, target.why);
}

TEST_CASE("cross processor sessions stay warm and keep names apart") {
    AgentChild process;
#if defined(__aarch64__)
    constexpr uint8_t foreign = 1;
#else
    constexpr uint8_t foreign = 2;
#endif
    process.select(0);
    CompiledCode own = process.compile(1, "int own_only = 40;\n");
    REQUIRE_MESSAGE(own.ok, own.diagnostics);
    process.started();
    process.select(dv::compiler::kHostProcessor);
    const CompiledCode same = process.compile(6, "extern \"C\" long same_value() { return own_only; }\n");
    if (dv::compiler::kHostProcessor == 2 && dv::compiler::has_lse()) CHECK_FALSE(same.ok);
    else {
        REQUIRE_MESSAGE(same.ok, same.diagnostics);
        process.started();
    }
    process.select(foreign);
    CompiledCode other = process.compile(2, "int foreign_only = 2;\n");
    REQUIRE_MESSAGE(other.ok, other.diagnostics);
    compiler::Code foreign_code;
    REQUIRE(compiler::decode(other.code, foreign_code));
    CHECK(foreign_code.processor == foreign);
    CHECK(other.target_build.size() == 40);
    process.started();
    process.select(0);
    own = process.compile(3, "extern \"C\" long value() { return own_only; }\n");
    REQUIRE_MESSAGE(own.ok, own.diagnostics);
    process.started();
    own = process.compile(4, "int invalid = foreign_only;\n");
    CHECK_FALSE(own.ok);
    CHECK(own.diagnostics.find("foreign_only") != std::string::npos);
    process.select(foreign);
    other = process.compile(5, "extern \"C\" long foreign_value() { return foreign_only; }\n");
    REQUIRE_MESSAGE(other.ok, other.diagnostics);
}

TEST_CASE("cross processor reused session honors a higher starting number") {
    AgentChild process;
    process.select(0);
    const CompiledCode first = process.compile(1, "int first_number_test = 1;\n");
    REQUIRE_MESSAGE(first.ok, first.diagnostics);
    process.started();
    process.select(0, 500);
    const CompiledCode later = process.compile(2, "int later_number_test = 2;\n");
    REQUIRE_MESSAGE(later.ok, later.diagnostics);
    CHECK(later.next_number > 500);
}

TEST_CASE("cross processor a missing target build identity is reported without ending the agent") {
    const char* root = std::getenv("DV_TEST_TARGETS");
    REQUIRE(root);
#if defined(__aarch64__)
    constexpr uint8_t target = 1;
    const std::string path = std::string(root) + "/x64/exports";
#else
    constexpr uint8_t target = 2;
    const std::string path = std::string(root) + "/arm64/exports";
#endif
    REQUIRE(std::filesystem::exists(path));
    struct Restore {
        std::string from, to;
        ~Restore() { std::error_code error; std::filesystem::remove(to, error); std::filesystem::rename(from, to, error); }
    };
    std::filesystem::rename(path, path + ".held");
    const Restore restore{path + ".held", path};
    std::ofstream(path) << "DV_EXPORTS_V2\nbuild \n";
    AgentChild process;
    process.select(target);
    const CompiledCode refused = process.compile(1, "int target_identity_test = 1;\n");
    CHECK_FALSE(refused.ok);
    CHECK_MESSAGE(refused.diagnostics.find("build identity") != std::string::npos, refused.diagnostics);
    process.select(0);
    const CompiledCode native = process.compile(2, "int still_running = 1;\n");
    CHECK_MESSAGE(native.ok, native.diagnostics);
}

TEST_CASE("cross processor session selection survives the wire") {
    OpenRequest sent;
    sent.exports = {"target-exports"};
    sent.deadline_ms = 1000;
    sent.first_number = 7;
    sent.processor = 2;
    sent.reuse = true;
    OpenRequest got;
    REQUIRE(decode(encode(sent), got));
    CHECK(got.processor == sent.processor);
    CHECK(got.reuse == sent.reuse);
    CHECK(got.exports == sent.exports);
    CHECK(got.first_number == sent.first_number);
}

TEST_CASE("cross processor library starts and its system runs in the real code process") {
    const char* file = std::getenv("DV_CROSS_CODE");
    REQUIRE(file);
    std::ifstream in(file, std::ios::binary);
    REQUIRE(in);
    const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(bytes.empty());
    std::vector<std::byte> encoded;
    for (unsigned char c : bytes) encoded.push_back(std::byte(c));
    dv::compiler::Code code;
    REQUIRE(dv::compiler::decode(encoded, code));
    REQUIRE(code.source == kCrossSource);

    HostSettings settings = test_settings();
    const char* program = std::getenv("DV_CROSS_PROCESS");
    settings.program = program ? program : DV_CODE_PROCESS_BIN;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    const auto result = board.compile(kCrossSource);
    REQUIRE_MESSAGE(result.ok, result.diagnostics);
    Host& host = board.code_process_controller->host();
    SessionState session = host.session();
    REQUIRE(session.snippets.size() == 1);
    REQUIRE(session.snippets[0].id == code.id);
    session.snippets[0].code = encoded;
    host.set_session(std::move(session));
    const pid_t old = host.pid();
    REQUIRE(kill(old, SIGKILL) == 0);
    REQUIRE(board.step_until([&] { return host.attached() && host.pid() && host.pid() != old; }));
    REQUIRE(host.session().snippets[0].code == encoded);
    const float before = board.count();
    REQUIRE(board.step_until([&] { return board.count() > before; }));

    const std::string build = host.session().build;
    std::ifstream expected_file(std::string(file) + ".build");
    std::string expected;
    REQUIRE(std::getline(expected_file, expected));
    const std::string actual = build.ends_with(" with LSE") ? build.substr(0, build.size() - 9) : build;
    REQUIRE_MESSAGE(actual == expected, "the target artifact names a different code-process build");
    board.code_process_controller.reset();
    World& w = *board.world;
    const Id node = w.create(board.root);
    w.set(node, Node{});
    w.set(node, TreeSystems{});
    const Hash128 library = w.payloads().put(code.library.data(), code.library.size(), w.step_number());
    const uint64_t seed = XXH3_64bits(code.source.data(), code.source.size());
    code.source.assign(9, '\0');
    std::memcpy(code.source.data() + 1, &seed, sizeof(seed));
    code.library.clear();
    code.ipad = {};
    code.edits.clear();
    code.declares.clear();
    code.lines.clear();
    code.names.clear();
    code.shaders.clear();
    code.used_shaders.clear();
    for (auto* records : {&code.records, &code.used_records})
        for (auto& record : *records) record.desc.source.clear();
    Writer metadata;
    metadata.str(build);
    const auto encoded_metadata = dv::compiler::encode(code);
    metadata.bytes(encoded_metadata.data(), encoded_metadata.size());
    tree_systems::Listed system;
    system.name = "cross";
    system.code = library;
    system.snippet = code.id;
    system.behavior = behavior_of(kCrossSource, "cross");
    system.since = w.step_number();
    system.native = std::move(metadata.buf());
    system.libraries.push_back(library);
    tree_systems::set_list(w, node, {system});
    RemoteSystems remote(*board.shared, w, settings);
    std::string ended;
    REQUIRE(remote.add(node, "cross", {}, {}, [&](const std::string& why) { ended = why; }).empty());
    const float at = board.count();
    REQUIRE_MESSAGE(board.step_until([&] { remote.poll(); return board.count() > at || !ended.empty(); }), ended);
    CHECK_MESSAGE(ended.empty(), ended);
    CHECK(board.count() > at);
}
