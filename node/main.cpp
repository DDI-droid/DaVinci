// davinci-node: the main node of a board; it saves the board continuously, keeps each machine's tree in sync over QUIC and runs its agent code.
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/save.hpp"
#include "pairing.hpp"

#if DV_BOARD_PROCESS
#include "agent/board_process_controller.hpp"
#endif
#if DV_SHADER_COMPILER
#include <fstream>
#include <iterator>
#include <optional>

#include "davinci/render/gpu_scene.hpp"
#include "render/slang_compiler.hpp"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

struct Args {
    std::string board = "board";
    uint16_t port = 7700;
    float rate = 60;
    bool all_interfaces = false;
    // The IPv4 address of this machine that goes into the pairing link, without the port; empty for the one its own traffic leaves from.
    std::string address;
    // The node's key and certificate as PEM files; by default the one pair this user has here for all their boards, made on first start.
    std::string key, cert;
#if DV_BOARD_PROCESS
    dv::board_process::HostSettings board_process;
    // Where the board's world is mapped, the same in the board process.
    uintptr_t world_address = dv::board_process::WorldPlace::kDefaultAddress;
#endif
};

constexpr const char* kUsage =
    "usage: davinci-node [--board DIR] [--port N] [--rate STEPS_PER_SECOND] [--all-interfaces [--address IPV4]] [--key PEM --cert PEM]\n"
    "                    [--board-process PROGRAM] [--board-process-turn-ms N] [--board-process-compile-ms N]\n"
    "                    [--board-process-memory-mb N] [--board-process-core-dumps] [--board-process-world-address HEX]\n";
#if DV_BOARD_PROCESS
constexpr uint64_t kNsPerMs = 1000000, kBytesPerMb = uint64_t(1) << 20;
#endif

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(2);
}

[[maybe_unused]] uint64_t number(const std::string& v, int base = 10) {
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

// A file that came with this program, beside it.
[[maybe_unused]] std::string beside(const std::string& name) {
    std::error_code error;
    return (std::filesystem::read_symlink("/proc/self/exe", error).parent_path() / name).string();
}

Args parse(int argc, char** argv) {
    Args a;
#if DV_BOARD_PROCESS
    // A build tree keeps the board process in a directory of its own.
    a.board_process.program = beside("davinci-board-process");
    if (access(a.board_process.program.c_str(), X_OK) != 0) a.board_process.program = DV_BOARD_PROCESS_PROGRAM;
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
        else if (k == "--port") a.port = uint16_t(std::stoi(next()));
        else if (k == "--rate") a.rate = std::stof(next());
        else if (k == "--all-interfaces") a.all_interfaces = true;
        else if (k == "--address") a.address = link_address(next());
        else if (k == "--key") a.key = next();
        else if (k == "--cert") a.cert = next();
#if DV_BOARD_PROCESS
        else if (k == "--board-process") a.board_process.program = next();
        else if (k == "--board-process-turn-ms") a.board_process.wait.deadline_ns = number(next()) * kNsPerMs;
        else if (k == "--board-process-compile-ms") a.board_process.compile_deadline = std::chrono::milliseconds(number(next()));
        else if (k == "--board-process-memory-mb") a.board_process.memory_limit = number(next()) * kBytesPerMb;
        else if (k == "--board-process-core-dumps") a.board_process.core_dumps = true;
        else if (k == "--board-process-world-address") a.world_address = uintptr_t(number(next(), 16));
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
    bool written = false;
    if (key && certificate) {
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
        X509_gmtime_adj(X509_getm_notBefore(certificate), 0);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 100L * 365 * 24 * 3600);
        X509_set_pubkey(certificate, key);
        X509_NAME* subject = X509_get_subject_name(certificate);
        X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("davinci-node"), -1, -1, 0);
        X509_set_issuer_name(certificate, subject);
        if (X509_sign(certificate, key, EVP_sha256()) > 0) {
            // The key takes its name last, so a start that ends early leaves none.
            const std::string unnamed = key_path + ".new";
            written = write_own_file(cert_path, [&](FILE* f) { return PEM_write_X509(f, certificate) == 1; }) &&
                      write_own_file(unnamed, [&](FILE* f) { return PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr) == 1; }) &&
                      std::rename(unnamed.c_str(), key_path.c_str()) == 0;
        }
    }
    X509_free(certificate);
    EVP_PKEY_free(key);
    return written;
}

// Prints the link an iPad pairs with, and its QR code on a terminal; without an address there is no link.
void show_link(const std::string& link) {
    if (link.empty()) std::printf("this machine has no network address, so no iPad can reach the board yet\n");
    else std::printf("pair an iPad with this main node, once for all its boards: %s\n", link.c_str());
    if (!link.empty() && isatty(STDOUT_FILENO)) std::fputs(dv::pairing::qr_code(link).c_str(), stdout);
    std::fflush(stdout);
}

#if DV_SHADER_COMPILER
// Compiles one of the library's scene shaders and stores it with its code; nothing, and why, on failure.
std::optional<dv::Hash128> scene_shader(dv::World& w, dv::render::SlangCompiler& compiler, const std::string& dir, const std::string& name,
                                        std::string* why) {
    const std::string path = dir + "/" + name + ".slang";
    std::ifstream file(path);
    if (!file) {
        *why = "cannot read " + path;
        return std::nullopt;
    }
    const std::string source{std::istreambuf_iterator<char>(file), {}};
    std::optional<dv::render::Compiled> compiled = compiler.compile(name, source, why);
    if (!compiled) return std::nullopt;
    return dv::render::store(w, *compiled);
}

// Compiles the scene every iPad draws its elements with, from the shaders beside this program, and names it on their board elements.
bool share_scene(dv::World& w, std::string* why) {
    const std::string dir = beside("shaders");
    dv::render::SlangCompiler compiler({dir});
    const std::optional<dv::Hash128> cull = scene_shader(w, compiler, dir, "scene_cull", why);
    const std::optional<dv::Hash128> draw = cull ? scene_shader(w, compiler, dir, "scene", why) : std::nullopt;
    if (!draw) return false;
    *why = dv::render::share_scene(w, *cull, *draw);
    return why->empty();
}
#endif

} // namespace

int main(int argc, char** argv) {
    using namespace dv;
    Args args = parse(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

#if DV_BOARD_PROCESS
    // The board's world sits in memory the board process maps too; where it cannot, the board runs without agent code.
    std::string why;
    board_process::WorldPlace place;
    place.address = args.world_address;
    auto shared = board_process::SharedWorld::create(0, place, &why);
    // Said loudly: in the log now, and to every Clang CLI client while the board runs.
    std::string agent_off;
    if (!shared) {
        agent_off = "agent code is off on this board: its world cannot be placed for the board process: " + why +
                    "; start davinci-node with --board-process-world-address HEX for a free, 2 MB aligned address in range";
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

    std::string dir = args.board;
    world->payloads().backing = save::payload_reader(dir);
    world->payloads().local = world->payloads().backing;
    register_framework(*world);

    std::error_code made;
    std::filesystem::create_directories(dir, made);
    if (args.key.empty() != args.cert.empty()) usage();
    if (args.key.empty()) {
        const std::string own = data_directory() + "/davinci";
        std::filesystem::create_directories(own, made);
        args.key = own + "/node.key";
        args.cert = own + "/node.crt";
        if (access(args.key.c_str(), R_OK) != 0 && !make_identity(args.key, args.cert)) {
            std::fprintf(stderr, "cannot make the main node's key in %s; name another with --key and --cert\n", own.c_str());
            return 1;
        }
    }
    net::QuicConfig quic;
    quic.limits = net::default_limits();
    quic.identity.key_file = args.key;
    quic.identity.certificate_file = args.cert;
    quic.accept_peer = net::Network::peer_hook(true);
    quic.listen = {(args.all_interfaces ? std::string("0.0.0.0:") : std::string("127.0.0.1:")) + std::to_string(args.port)};
    net::QuicStack stack(std::move(quic));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "cannot start the network: %s\n", stack.error().c_str());
        return 1;
    }
    // The main node's own element comes first, before the board's root.
    net::NetworkConfig network_config;
    network_config.main = true;
    net::Network network(*world, stack, network_config);
    if (!network.error().empty()) {
        std::fprintf(stderr, "cannot start the network: %s\n", network.error().c_str());
        return 1;
    }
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
    save::Saver saver(*world, args.board, board_id);
    sync::TreeSync tree_sync(*world, network, sync_config);
#if DV_SHADER_COMPILER
    std::string shader_error;
    if (!share_scene(*world, &shader_error)) {
        std::fprintf(stderr, "cannot compile the scene the iPads draw with: %s\n", shader_error.c_str());
        return 1;
    }
#else
    std::fprintf(stderr, "this davinci-node is built without Slang, so iPads get no scene and draw nothing\n");
#endif
#if DV_BOARD_PROCESS
    std::unique_ptr<board_process::BoardProcessController> board_process_controller;
    std::unique_ptr<board_process::CliRefusal> refusal;
    if (shared) board_process_controller = board_process::BoardProcessController::open(*shared, *world, root, args.board, args.board_process, &why);
    else refusal = board_process::CliRefusal::listen(args.board, agent_off, &why);
    if (!board_process_controller && !refusal) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return 1;
    }
#endif
    const std::vector<std::string> addresses = stack.local_addresses();
    std::printf("listening on %s#%s, %.0f steps a second, run %016llx\n", addresses.empty() ? "nowhere" : addresses.front().c_str(), stack.key().c_str(),
                double(rate()), (unsigned long long)tree_sync.run());
    std::unique_ptr<pairing::Invitation> invitation;
    if (args.all_interfaces && !addresses.empty()) {
        const std::string port = addresses.front().substr(addresses.front().rfind(':'));
        invitation = std::make_unique<pairing::Invitation>(*world, stack.key(), [&addresses] { return pairing::reachable(addresses.front()); }, show_link,
                                                           args.address.empty() ? std::string() : args.address + port);
    } else {
        std::printf("only this machine reaches the board; to pair an iPad, start davinci-node with --all-interfaces\n");
    }
    std::fflush(stdout);

    auto next = std::chrono::steady_clock::now();
    while (!g_stop) {
#if DV_BOARD_PROCESS
        if (board_process_controller) board_process_controller->poll();
        if (refusal) refusal->poll();
#endif
        if (invitation) invitation->poll();
        world->step();
        float hz = std::max(1.0f, rate());
        next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / hz));
        auto now = std::chrono::steady_clock::now();
        if (next < now) next = now;
        std::this_thread::sleep_until(next);
    }
    saver.flush();
    std::printf("stopped at step %llu\n", (unsigned long long)world->step_number());
    return 0;
}
