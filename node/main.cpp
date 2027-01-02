// davinci-node: the node process, and the board processes it starts, each of which saves its board continuously, keeps each machine's tree in sync over QUIC and runs its agent code.
#include <fcntl.h>
#include <malloc.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/process/cgroup.hpp"
#include "davinci/process/processes.hpp"
#include "davinci/save.hpp"
#include "cluster.hpp"
#include "devices/devices.hpp"
#include "joined_node.hpp"
#include "node_process.hpp"
#include "pairing.hpp"
#include "short_slices.hpp"

#if DV_CODE_PROCESS
#include "agent/code_process_controller.hpp"
#include "agent/remote_systems.hpp"
#endif
#if DV_SHADER_COMPILER
#include "davinci/render/gpu_scene.hpp"
#include "render/slang_compiler.hpp"
#include "stream/node_render.hpp"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

#if DV_CODE_PROCESS
dv::code_process::RemoteSystems* g_remote = nullptr;
dv::net::Network* g_remote_network = nullptr;
std::string run_remote(dv::World&, const std::string& name, std::span<const std::byte>, const dv::ipad_code::Place& place, dv::Author author,
                       std::function<void(const std::string&)> ended) {
    return g_remote->add(g_remote_network->machine(), name, place, author, std::move(ended));
}
#endif

void on_signal(int) { g_stop = 1; }

struct Args {
    std::string board;
    uint64_t board_number = 0;
    uint16_t port = 7700;
    float rate = 60;
    bool all_interfaces = false;
    bool port_mapping = true;
    // The IPv4 address of this machine that goes into the pairing link, without the port; empty for the one its own traffic leaves from.
    std::string address;
    // The node's key and certificate as PEM files; by default the one pair this user has here for all their boards, made on first start.
    std::string key, cert;
    // A main node's pairing link, for a machine that joins it.
    std::string join;
    // For a board process: the socket to its node process, which it tells where it is reached, the cgroup it moves into, if it has one, the router's UPnP description, if known, and on a machine that has joined where the main node's board is reached.
    int tell = -1;
    std::string cgroup, upnp_root_url, main_node;
#if DV_CODE_PROCESS
    dv::code_process::HostSettings code_process;
    // Where the board's world is mapped, the same in the code process.
    uintptr_t world_address = dv::code_process::WorldPlace::kDefaultAddress;
#endif
};

constexpr const char* kUsage =
    "usage: davinci-node [--board DIR] [--port N] [--rate STEPS_PER_SECOND] [--all-interfaces [--address IPV4] [--no-port-mapping]] [--key PEM --cert PEM]\n"
    "                    [--code-process PROGRAM] [--code-process-turn-ms N] [--code-process-compile-ms N]\n"
    "                    [--code-process-memory-mb N] [--code-process-core-dumps] [--code-process-world-address HEX]\n"
    "       davinci-node --join LINK                            joins the main node this link is from; started again without it, joins that one again\n"
    "       davinci-node pair [--key PEM --cert PEM]            shows a link that pairs one more iPad or node with the main node that runs\n"
    "       davinci-node unpair [DEVICE] [--key PEM --cert PEM] takes a paired device off the list by its key or the start of it; alone, shows the list\n";
#if DV_CODE_PROCESS
constexpr uint64_t kNsPerMs = 1000000, kBytesPerMb = uint64_t(1) << 20;
#endif

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(2);
}

uint64_t number(const std::string& v, int base = 10) {
    std::string_view digits = v;
    if (base == 16 && digits.starts_with("0x")) digits.remove_prefix(2);
    uint64_t n = 0;
    auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n, base);
    if (digits.empty() || ec != std::errc() || end != digits.data() + digits.size()) usage();
    return n;
}

std::string link_address(const std::string& host) {
    if (dv::pairing::dialable(host)) return host;
    std::fprintf(stderr, "cannot put this into the pairing link: %s; name an IPv4 address of this machine that the iPad can reach, without a port\n", host.c_str());
    std::exit(2);
}

std::filesystem::path this_program() {
    std::error_code error;
    return std::filesystem::read_symlink("/proc/self/exe", error);
}

// A file that came with this program, beside it.
[[maybe_unused]] std::string beside(const std::string& name) { return (this_program().parent_path() / name).string(); }

Args parse(int argc, char** argv) {
    Args a;
#if DV_CODE_PROCESS
    // A build tree keeps each program in a directory of its own.
    const auto program = [](const char* name, const char* built) {
        const std::string here = beside(name);
        return access(here.c_str(), X_OK) == 0 ? here : std::string(built);
    };
    a.code_process.program = program("davinci-code-process", DV_CODE_PROCESS_PROGRAM);
    a.code_process.agent_program = program("davinci-agent-process", DV_AGENT_PROCESS_PROGRAM);
#endif
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", k.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (k == "--board") a.board = next();
        else if (k == "--board-number") a.board_number = number(next());
        else if (k == "--port") a.port = uint16_t(std::stoi(next()));
        else if (k == "--rate") a.rate = std::stof(next());
        else if (k == "--all-interfaces") a.all_interfaces = true;
        else if (k == "--address") a.address = link_address(next());
        else if (k == "--no-port-mapping") a.port_mapping = false;
        else if (k == "--key") a.key = next();
        else if (k == "--cert") a.cert = next();
        else if (k == "--join") a.join = next();
        else if (k == "--tell") a.tell = int(number(next()));
        else if (k == "--cgroup") a.cgroup = next();
        else if (k == "--upnp-root-url") a.upnp_root_url = next();
        else if (k == "--main-node") a.main_node = next();
#if DV_CODE_PROCESS
        else if (k == "--code-process") a.code_process.program = next();
        else if (k == "--code-process-turn-ms") a.code_process.wait.deadline_ns = number(next()) * kNsPerMs;
        else if (k == "--code-process-compile-ms") a.code_process.compile_deadline = std::chrono::milliseconds(number(next()));
        else if (k == "--code-process-memory-mb") a.code_process.memory_limit = number(next()) * kBytesPerMb;
        else if (k == "--code-process-core-dumps") a.code_process.core_dumps = true;
        else if (k == "--code-process-world-address") a.world_address = uintptr_t(number(next(), 16));
#endif
        else usage();
    }
    if (!a.address.empty() && !a.all_interfaces) {
        std::fputs("--address needs --all-interfaces, without which no iPad can reach the board\n", stderr);
        std::exit(2);
    }
    return a;
}

// Where this user's programs keep their data, by the XDG Base Directory rules.
std::string data_directory() {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && *data == '/') return data;
    const char* home = std::getenv("HOME");
    return std::string(home ? home : "") + "/.local/share";
}

// Writes a new file only its owner can read; true once all of it is written.
template <class Write> bool write_own_file(const std::string& path, Write&& write) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
    FILE* file = fd < 0 ? nullptr : fdopen(fd, "w");
    if (!file) return false;
    const bool whole = write(file);
    return std::fclose(file) == 0 && whole;
}

// A P-256 key and a self-signed certificate carrying it, the machine's identity on the network.
bool make_identity(const std::string& key_path, const std::string& cert_path) {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* certificate = X509_new();
    X509_NAME* subject = X509_NAME_new();
    bool written = false;
    if (key && certificate && subject) {
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
        X509_gmtime_adj(X509_getm_notBefore(certificate), 0);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 100L * 365 * 24 * 3600);
        X509_set_pubkey(certificate, key);
        if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("davinci-node"), -1, -1, 0) == 1 &&
            X509_set_subject_name(certificate, subject) == 1 && X509_set_issuer_name(certificate, subject) == 1 &&
            X509_sign(certificate, key, EVP_sha256()) > 0) {
            // The key takes its name last, so a start that ends early leaves none.
            const std::string unnamed = key_path + ".new";
            written = write_own_file(cert_path, [&](FILE* f) { return PEM_write_X509(f, certificate) == 1; }) &&
                      write_own_file(unnamed, [&](FILE* f) { return PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr) == 1; }) &&
                      std::rename(unnamed.c_str(), key_path.c_str()) == 0;
        }
    }
    X509_NAME_free(subject);
    X509_free(certificate);
    EVP_PKEY_free(key);
    return written;
}

// Finds the key every board on this machine goes by: the pair named, or else the one this user has here, made on first start.
bool find_key(Args& args) {
    if (args.key.empty() != args.cert.empty()) usage();
    if (!args.key.empty()) return true;
    const std::string own = data_directory() + "/davinci";
    std::error_code made;
    std::filesystem::create_directories(own, made);
    args.key = own + "/node.key";
    args.cert = own + "/node.crt";
    if (access(args.key.c_str(), R_OK) == 0 || make_identity(args.key, args.cert)) return true;
    std::fprintf(stderr, "cannot make the main node's key in %s; name another with --key and --cert\n", own.c_str());
    return false;
}

// A file of the main node's own, beside its key.
std::string beside_key(const Args& args, const std::string& name) { return (std::filesystem::path(args.key).parent_path() / name).string(); }

// Without its list, a main node would turn every paired iPad away, and a change would lose the others.
bool can_read(dv::pairing::Paired& paired, const Args& args) {
    if (paired.read_now()) return true;
    std::fprintf(stderr, "cannot read the list of paired devices %s: %s\n", beside_key(args, dv::node_process::kPaired).c_str(), std::strerror(errno));
    return false;
}

int pair(const Args& args) {
    const std::optional<std::string> link = dv::pairing::ask_for_link(beside_key(args, dv::node_process::kSocket));
    if (link && !link->empty()) {
        dv::pairing::show_code(*link);
        return 0;
    }
    std::fputs(link ? "this machine has no network address, so no iPad can reach its main node yet\n"
                    : "no main node that iPads can reach runs here; start davinci-node with --all-interfaces\n", stderr);
    return 1;
}

int unpair(const Args& args, const std::string& device) {
    dv::pairing::Paired paired(beside_key(args, dv::node_process::kPaired));
    if (!can_read(paired, args)) return 1;
    std::vector<dv::pairing::Device> found = paired.list();
    std::erase_if(found, [&](const dv::pairing::Device& d) { return !d.key.starts_with(device); });
    if (device.empty() || found.size() > 1) {
        for (const dv::pairing::Device& d : found) std::printf("%s %s, paired on %s\n", d.kind.c_str(), d.key.c_str(), d.since.c_str());
        std::puts(found.empty() ? "no device is paired" : "to take one off: davinci-node unpair, then its key or the start of it");
        return device.empty() ? 0 : 1;
    }
    if (found.empty()) {
        std::fprintf(stderr, "no paired device's key starts with %s\n", device.c_str());
        return 1;
    }
    if (!paired.remove(found.front().key)) {
        std::fprintf(stderr, "cannot change the list of paired devices %s: %s\n", beside_key(args, dv::node_process::kPaired).c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("%s %s is no longer paired; it needs a new code to come back\n", found.front().kind.c_str(), found.front().key.c_str());
    return 0;
}

#if DV_SHADER_COMPILER
// The scene everything on a board is drawn with, by the iPads and by this node: its shader records.
struct Scene {
    dv::Hash128 cull, draw;
};

// Names what every iPad draws with, compiled when this program was built, on their board entities; nothing, and why, on failure.
std::optional<Scene> share_scene(dv::World& w, std::string* why) {
    std::vector<dv::Hash128> records;
    for (const char* name : {"/scene_cull", "/scene", "/video", "/model"}) {
        std::optional<dv::render::Compiled> shader = dv::render::read_compiled(beside("shaders") + name, why);
        if (!shader) return std::nullopt;
        records.push_back(dv::render::store(w, *shader));
    }
    *why = dv::render::share_scene(w, records[0], records[1], records[2], records[3]);
    return why->empty() ? std::optional(Scene{records[0], records[1]}) : std::nullopt;
}
#endif

// Makes this program a board process: it stops when it is asked to and when its node process is gone, as nobody would look after it.
void become_board_process(const Args& args) {
    if (!args.cgroup.empty()) {
        const std::optional<dv::process::Cgroup> own = dv::process::Cgroup::open(args.cgroup);
        if (!own || !own->move_in(getpid())) std::fprintf(stderr, "cannot move the board process into its cgroup %s: %s\n", args.cgroup.c_str(), std::strerror(errno));
    }
    fcntl(args.tell, F_SETFD, FD_CLOEXEC);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    // A closed terminal; nohup has it ignored before the start, and it stays so.
    if (std::signal(SIGHUP, on_signal) == SIG_IGN) std::signal(SIGHUP, SIG_IGN);
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    // What one step frees serves the next, up to the allocator's own largest limits, instead of going back to the kernel.
    mallopt(M_MMAP_THRESHOLD, 32 << 20);
    mallopt(M_TRIM_THRESHOLD, 64 << 20);
    // The node process starts it with its stops held back, so none was lost until now.
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
}

// Tells the node process the port of this address, and where that is reached from outside, or stops if that is gone.
void tell_where(int node_process, const std::string& address, const std::optional<std::string>& outside) {
    const std::string port = address.substr(address.rfind(':') + 1), text = outside ? port + " " + *outside : port;
    if (send(node_process, text.data(), text.size(), MSG_NOSIGNAL) < 0) g_stop = 1;
}

// Where the main node's board is reached from now on, if the node process has said so.
std::optional<std::string> told_where(int node_process) {
    std::array<char, 1024> text;
    const ssize_t size = recv(node_process, text.data(), text.size(), MSG_DONTWAIT);
    return size > 0 ? std::optional(std::string(text.data(), size_t(size))) : std::nullopt;
}

dv::net::QuicConfig network_as(const Args& args) {
    dv::net::QuicConfig quic;
    quic.limits = dv::net::default_limits();
    quic.identity = {args.cert, args.key};
    return quic;
}

// Whether the network has started; says why it hasn't.
bool started(const std::string& error) {
    if (!error.empty()) std::fprintf(stderr, "cannot start the network: %s\n", error.c_str());
    return error.empty();
}

// Steps the world at its rate until a stop is asked for, and does the rest after each step.
void keep_stepping(dv::World& world, const std::function<float()>& rate, const std::function<void()>& rest) {
    // Steps begin on time also while agents' systems keep every core busy.
    dv::ask_for_short_slices();
    auto next = std::chrono::steady_clock::now();
    while (!g_stop) {
        world.step();
        rest();
        next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / std::max(1.0f, rate())));
        const auto now = std::chrono::steady_clock::now();
        if (next < now) next = now;
        std::this_thread::sleep_until(next);
    }
}

// The board process on a machine that has joined a main node: it keeps this machine's tree of the board as the main node has it, and saves it here beside what the main node doesn't have yet.
int run_joined_board(const Args& args) {
    using namespace dv;
    const std::string dir = args.board + "/world";
#if DV_CODE_PROCESS
    std::string why;
    code_process::WorldPlace place;
    place.address = args.world_address;
    auto shared = code_process::SharedWorld::create(kLocalDevice, place, &why);
    if (!shared) std::fprintf(stderr, "cannot place this node's code process world: %s\n", why.c_str());
    const auto make_world = [&] {
        std::unique_ptr<World> made = shared ? shared->make_world() : World::create(kLocalDevice);
#else
    const auto make_world = [] {
        std::unique_ptr<World> made = World::create(kLocalDevice);
#endif
        // Core dumps leave the world out: its terabyte of addresses would hold up the next start.
        Arena* arena = made->store().arena;
        madvise(arena, arena->reserved(), MADV_DONTDUMP);
        return made;
    };
    save::Loaded loaded = save::load(dir, make_world);
    std::error_code ignored;
    if (!loaded.error.empty()) {
        std::fprintf(stderr, "cannot load this machine's copy of the board in %s: %s; the main node sends another\n", dir.c_str(), loaded.error.c_str());
        std::filesystem::remove_all(dir, ignored);
        loaded = {};
    }
    std::filesystem::create_directories(dir, ignored);
    const std::unique_ptr<World> world = loaded.world ? std::move(loaded.world) : make_world();
    world->set_threads(threads_for_systems());
    world->payloads().backing = save::payload_reader(dir);
    register_framework(*world);

    net::QuicConfig quic = network_as(args);
    quic.board = args.board_number;
    quic.accept_peer = net::Network::peer_hook(false);
    if (args.all_interfaces) quic.listen = node_process::listen_at(true, args.port);
    net::QuicStack stack(std::move(quic));
    if (!started(stack.error())) return 1;
    net::NetworkConfig network_config;
    network_config.main_endpoint = args.main_node;
    net::Network network(*world, stack, network_config);
    if (!started(network.error())) return 1;
    // Before the library, which leaves the board's own entities to the main node then.
    sync::SyncConfig sync_config;
    sync_config.board = loaded.board_id;
    sync_config.session_file = args.board + "/session";
    sync_config.timing.steps_per_second = args.rate;
#if DV_CODE_PROCESS
    std::unique_ptr<code_process::RemoteSystems> remote;
    if (shared) {
        remote = std::make_unique<code_process::RemoteSystems>(*shared, *world, args.code_process);
        g_remote = remote.get();
        g_remote_network = &network;
        sync_config.run_code = &run_remote;
    }
#endif
    sync::TreeSync tree_sync(*world, network, sync_config);
    board::Library library(*world);
    library.open();
    process::Windows windows;
#if DV_SHADER_COMPILER
    stream::ProgramPictures program_pictures(beside("shaders"));
    windows = program_pictures.windows();
#endif
#if DV_CODE_PROCESS
    process::Processes processes(*world, {}, shared.get(), windows);
#else
    process::Processes processes(*world, {}, nullptr, windows);
#endif
    device::Devices devices(*world, library.picking());
    wires::Wires event_wires(*world, network);
    streams::Streams record_streams(*world, network);
#if DV_SHADER_COMPILER
    stream::NodeRender node_render(*world, library.order(), record_streams, beside("shaders"), {}, {}, program_pictures);
#endif
    // Which board this is, the first join says.
    std::optional<save::Saver> saver;
    const auto save_once_joined = [&] {
        if (!saver && tree_sync.board()) saver.emplace(*world, dir, tree_sync.board(), save::Config{}, std::move(loaded.journals));
    };
    save_once_joined();
    const auto rate = [&] {
        const StepRate* own = world->alive(network.machine()) ? world->get<StepRate>(network.machine()) : nullptr;
        return own && own->hz > 0 ? own->hz : args.rate;
    };
    keep_stepping(*world, rate, [&] {
        if (const auto at = told_where(args.tell)) network.open_board_at(*at);
#if DV_CODE_PROCESS
        if (remote) remote->poll();
#endif
        save_once_joined();
    });
    // Before its programs, which may take their time to end.
    saver.reset();
    return 0;
}

// The board process: it opens the board, which it owns until it is asked to stop.
int run_board(const Args& args) {
    using namespace dv;
    // Core dumps leave out shared memory: the world's terabyte of addresses would hold up the next start.
    std::ofstream("/proc/self/coredump_filter") << "0x31";
#if DV_CODE_PROCESS
    // The board's world sits in memory the code process maps too; where it cannot, the board runs without agent code.
    std::string why;
    code_process::WorldPlace place;
    place.address = args.world_address;
    auto shared = code_process::SharedWorld::create(0, place, &why);
    // Said loudly: in the log now, and to every Clang CLI client while the board runs.
    std::string agent_off;
    if (!shared) {
        agent_off = "agent code is off on this board: its world cannot be placed for the code process: " + why +
                    "; start davinci-node with --code-process-world-address HEX for a free, 2 MB aligned address in range";
        std::fprintf(stderr, "%s\n", agent_off.c_str());
    }
    auto make_world = [&] { return shared ? shared->make_world() : World::create(0); };
#else
    auto make_world = [] { return World::create(0); };
#endif
    save::Loaded loaded = save::load(args.board, make_world);
    if (!loaded.error.empty()) {
        std::fprintf(stderr, "cannot load the board in %s: %s\n", args.board.c_str(), loaded.error.c_str());
        return 1;
    }
    if (!loaded.warning.empty()) std::fprintf(stderr, "board in %s: %s\n", args.board.c_str(), loaded.warning.c_str());
    std::unique_ptr<World> world = std::move(loaded.world);
    uint64_t board_id = loaded.board_id;
    bool fresh = !world;
    if (!world) {
        world = make_world();
        std::random_device rd;
        board_id = (uint64_t(rd()) << 32) ^ rd();
        std::printf("new board %016llx in %s\n", (unsigned long long)board_id, args.board.c_str());
    } else {
        std::printf("loaded board %016llx at step %llu from %s\n", (unsigned long long)board_id, (unsigned long long)loaded.step,
                    args.board.c_str());
    }

    world->set_threads(threads_for_systems());
    std::string dir = args.board;
    world->payloads().backing = save::payload_reader(dir);
    register_framework(*world);

    std::error_code made;
    std::filesystem::create_directories(dir, made);
    pairing::Paired paired(beside_key(args, dv::node_process::kPaired));
    if (!can_read(paired, args)) return 1;
    net::QuicConfig quic = network_as(args);
    quic.board = args.board_number;
    quic.accept_peer = net::Network::peer_hook(paired);
    quic.listen = node_process::listen_at(args.all_interfaces, args.port);
    quic.port_mapping.enabled = args.all_interfaces && args.port_mapping;
    quic.port_mapping.upnp_root_url = args.upnp_root_url;
    net::QuicStack stack(std::move(quic));
    if (!started(stack.error())) return 1;
    // The main node's own element comes first, before the board's root.
    net::NetworkConfig network_config;
    network_config.main = true;
    network_config.paired = &paired;
    net::Network network(*world, stack, network_config);
    if (!started(network.error())) return 1;
    board::Library library(*world);
    Id root = library.open();
    if (fresh || !world->has<StepRate>(root)) world->set(root, StepRate{args.rate});
    auto rate = [&] {
        const StepRate* r = world->get<StepRate>(root);
        return r && r->hz > 0 ? r->hz : args.rate;
    };
    sync::SyncConfig sync_config;
    sync_config.main = true;
    sync_config.board = board_id;
    sync_config.timing.steps_per_second = rate();
    process::Windows windows;
#if DV_SHADER_COMPILER
    stream::ProgramPictures program_pictures(beside("shaders"));
    windows = program_pictures.windows();
#endif
    // Outlives the saver, so programs get their grace once the save is closed.
#if DV_CODE_PROCESS
    process::Processes processes(*world, {}, shared.get(), windows);
#else
    process::Processes processes(*world, {}, nullptr, windows);
#endif
    device::Devices devices(*world, library.picking());
    save::Saver saver(*world, args.board, board_id, {}, std::move(loaded.journals));
    sync::TreeSync tree_sync(*world, network, sync_config);
    wires::Wires event_wires(*world, network);
    streams::Streams record_streams(*world, network);
#if DV_SHADER_COMPILER
    std::string shader_error;
    const std::optional<Scene> scene = share_scene(*world, &shader_error);
    if (!scene) {
        std::fprintf(stderr, "cannot read the scene the iPads draw with: %s\n", shader_error.c_str());
        return 1;
    }
    stream::NodeRender node_render(*world, library.order(), record_streams, beside("shaders"), scene->cull, scene->draw, program_pictures);
#else
    std::fprintf(stderr, "this davinci-node is built without Slang, so iPads get no scene and draw nothing\n");
#endif
#if DV_CODE_PROCESS
    std::unique_ptr<code_process::CodeProcessController> code_process_controller;
    std::unique_ptr<code_process::CliRefusal> refusal;
    if (shared) code_process_controller = code_process::CodeProcessController::open(*shared, *world, root, args.board, args.code_process, &why);
    else refusal = code_process::CliRefusal::listen(args.board, agent_off, &why);
    if (!code_process_controller && !refusal) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return 1;
    }
    if (refusal) library_system(*world, "dv.code_process", [&refusal](World&) { refusal->poll(); });
#endif
    const std::string listening = stack.local_addresses().front();
    std::printf("listening on %s#%s, %.0f steps a second, run %016llx\n", listening.c_str(), stack.key().c_str(), double(rate()), (unsigned long long)tree_sync.run());
    std::fflush(stdout);
    std::optional<std::string> outside = stack.external_address();
    tell_where(args.tell, listening, outside);
    std::vector<std::string> told_peers;
    auto next_peers = std::chrono::steady_clock::now();

    keep_stepping(*world, rate, [&] {
        if (const auto now = stack.external_address(); now != outside) tell_where(args.tell, listening, outside = now);
        const auto now = std::chrono::steady_clock::now();
        if (now < next_peers) return;
        next_peers = now + std::chrono::seconds(1);
        const auto peers = network.connected_peers();
        int sent = 0;
        const auto tell = [&](const std::string& message) {
            if (sent == 32) return false;
            if (::send(args.tell, message.data(), message.size(), MSG_NOSIGNAL) >= 0) { ++sent; return true; }
            if (errno != EAGAIN && errno != EWOULDBLOCK) g_stop = 1;
            return false;
        };
        for (auto at = told_peers.begin(); at != told_peers.end();) {
            if (std::binary_search(peers.begin(), peers.end(), *at)) { ++at; continue; }
            if (!tell("peer- " + *at)) return;
            at = told_peers.erase(at);
        }
        for (const auto& key : peers) {
            if (std::find(told_peers.begin(), told_peers.end(), key) != told_peers.end()) continue;
            if (!tell("peer+ " + key)) return;
            told_peers.push_back(key);
        }
    });
    saver.flush();
    std::printf("stopped at step %llu\n", (unsigned long long)world->step_number());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // A word before the options is a command, and unpair's next word its device.
    const auto word = [&]() -> std::string {
        if (argc < 2 || argv[1][0] == '-') return {};
        --argc;
        return *++argv;
    };
    const std::string command = word(), device = command == "unpair" ? word() : std::string();
    if (!command.empty() && command != "pair" && command != "unpair" && command != "board") usage();
    Args args = parse(argc, argv);
    if (!find_key(args)) return 1;
    if (command == "pair") return pair(args);
    if (command == "unpair") return unpair(args, device);
    if (command == "board") {
        become_board_process(args);
        return args.main_node.empty() ? run_board(args) : run_joined_board(args);
    }
    // A board process has this one's options, and then its own.
    std::vector<std::string> start_board{this_program().string(), "board"};
    start_board.insert(start_board.end(), argv + 1, argv + argc);
    const dv::node_process::Settings settings{.folder = std::filesystem::absolute(args.key).parent_path().string(),
                                              .identity = {args.cert, args.key},
                                              .port = args.port,
                                              .all_interfaces = args.all_interfaces,
                                              .port_mapping = args.all_interfaces && args.port_mapping,
                                              .address = args.address,
                                              .board = args.board,
                                              .command = std::move(start_board)};
    const std::string joined = beside_key(args, dv::node_process::kJoined);
    const std::optional<dv::pairing::Invited> invited = dv::pairing::read_link(args.join);
    if (!args.join.empty() && !invited) {
        std::fputs("--join needs the link that a main node shows: davinci-node --join 'davinci://join?...'\n", stderr);
        return 2;
    }
    if (!invited && access(joined.c_str(), F_OK) != 0) return dv::node_process::run(settings);
    if (args.board.empty()) return dv::node_process::run_joined(settings, invited);
    std::fprintf(stderr, "a machine that has joined a main node runs that one's boards, and opens none of its own; to make it a main node again, remove %s\n", joined.c_str());
    return 2;
}
