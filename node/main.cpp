// davinci-node: the node process, and the board process it starts, which saves the board continuously, keeps each machine's tree in sync over QUIC and runs its agent code.
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
#include "davinci/process/processes.hpp"
#include "davinci/save.hpp"
#include "devices/devices.hpp"
#include "node_process.hpp"
#include "pairing.hpp"
#include "short_slices.hpp"

#if DV_CODE_PROCESS
#include "agent/code_process_controller.hpp"
#endif
#if DV_SHADER_COMPILER
#include <iterator>

#include "davinci/render/gpu_scene.hpp"
#include "render/slang_compiler.hpp"
#include "stream/node_render.hpp"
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
#if DV_CODE_PROCESS
    dv::code_process::HostSettings code_process;
    // Where the board's world is mapped, the same in the code process.
    uintptr_t world_address = dv::code_process::WorldPlace::kDefaultAddress;
#endif
};

constexpr const char* kUsage =
    "usage: davinci-node [--board DIR] [--port N] [--rate STEPS_PER_SECOND] [--all-interfaces [--address IPV4]] [--key PEM --cert PEM]\n"
    "                    [--code-process PROGRAM] [--code-process-turn-ms N] [--code-process-compile-ms N]\n"
    "                    [--code-process-memory-mb N] [--code-process-core-dumps] [--code-process-world-address HEX]\n"
    "       davinci-node pair [--key PEM --cert PEM]            shows a link that pairs one more iPad with the main node that runs\n"
    "       davinci-node unpair [DEVICE] [--key PEM --cert PEM] takes a paired device off the list by its key or the start of it; alone, shows the list\n";
#if DV_CODE_PROCESS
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
        else if (k == "--port") a.port = uint16_t(std::stoi(next()));
        else if (k == "--rate") a.rate = std::stof(next());
        else if (k == "--all-interfaces") a.all_interfaces = true;
        else if (k == "--address") a.address = link_address(next());
        else if (k == "--key") a.key = next();
        else if (k == "--cert") a.cert = next();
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

// What a board process tells the node process: the port it listens on, and the link iPads find it by as it changes.
constexpr std::string_view kPort = "port ", kLink = "link ";

// The devices paired with every board that goes by this key, and the socket its running main node hands out new codes on.
constexpr const char *kPaired = "paired", *kSocket = "node.sock";

// Prints a link that pairs an iPad, and its QR code on a terminal.
void show_code(const std::string& link) {
    std::printf("pair an iPad with this main node, once for all its boards, within 15 minutes: %s\n", link.c_str());
    if (isatty(STDOUT_FILENO)) std::fputs(dv::pairing::qr_code(link).c_str(), stdout);
}

void show_link(const std::string& link) {
    if (link.empty()) std::puts("this machine has no network address, so no iPad can reach the board yet");
    else if (link.find("&code=") != std::string::npos) show_code(link);
    else std::printf("iPads that are paired with this main node find it at %s\nto pair another, once for all its boards: davinci-node pair\n", link.c_str());
    std::fflush(stdout);
}

// Without its list, a main node would turn every paired iPad away, and a change would lose the others.
bool can_read(dv::pairing::Paired& paired, const Args& args) {
    if (paired.read_now()) return true;
    std::fprintf(stderr, "cannot read the list of paired devices %s: %s\n", beside_key(args, kPaired).c_str(), std::strerror(errno));
    return false;
}

int pair(const Args& args) {
    const std::optional<std::string> link = dv::pairing::ask_for_link(beside_key(args, kSocket));
    if (link && !link->empty()) {
        show_code(*link);
        return 0;
    }
    std::fputs(link ? "this machine has no network address, so no iPad can reach its main node yet\n"
                    : "no main node that iPads can reach runs here; start davinci-node with --all-interfaces\n", stderr);
    return 1;
}

int unpair(const Args& args, const std::string& device) {
    dv::pairing::Paired paired(beside_key(args, kPaired));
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
        std::fprintf(stderr, "cannot change the list of paired devices %s: %s\n", beside_key(args, kPaired).c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("%s %s is no longer paired; it needs a new code to come back\n", found.front().kind.c_str(), found.front().key.c_str());
    return 0;
}

#if DV_SHADER_COMPILER
// Compiles one of the library's shaders and stores it with its code; nothing, and why, on failure.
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

// The scene everything on a board is drawn with, by the iPads and by this node: its shader records.
struct Scene {
    dv::Hash128 cull, draw;
};

// Compiles what every iPad draws with, from the shaders beside this program, and names it on their board entities; nothing, and why, on failure.
std::optional<Scene> share_scene(dv::World& w, std::string* why) {
    const std::string dir = beside("shaders");
    dv::render::SlangCompiler compiler({dir});
    const std::optional<dv::Hash128> cull = scene_shader(w, compiler, dir, "scene_cull", why);
    const std::optional<dv::Hash128> draw = cull ? scene_shader(w, compiler, dir, "scene", why) : std::nullopt;
    const std::optional<dv::Hash128> video = draw ? scene_shader(w, compiler, dir, "video", why) : std::nullopt;
    const std::optional<dv::Hash128> model = video ? scene_shader(w, compiler, dir, "model", why) : std::nullopt;
    if (!model) return std::nullopt;
    *why = dv::render::share_scene(w, *cull, *draw, *video, *model);
    return why->empty() ? std::optional(Scene{*cull, *draw}) : std::nullopt;
}
#endif

// The board process: it opens the board, which it owns until it is asked to stop.
int run_board(const Args& args, const dv::node_process::Tell& tell) {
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
    pairing::Paired paired(beside_key(args, kPaired));
    if (!can_read(paired, args)) return 1;
    net::QuicConfig quic;
    quic.limits = net::default_limits();
    quic.identity.key_file = args.key;
    quic.identity.certificate_file = args.cert;
    quic.accept_peer = net::Network::peer_hook(paired);
    quic.listen = {(args.all_interfaces ? std::string("0.0.0.0:") : std::string("127.0.0.1:")) + std::to_string(args.port)};
    net::QuicStack stack(std::move(quic));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "cannot start the network: %s\n", stack.error().c_str());
        return 1;
    }
    // The main node's own element comes first, before the board's root.
    net::NetworkConfig network_config;
    network_config.main = true;
    network_config.paired = &paired;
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
    process::TakeFrames frames;
#if DV_SHADER_COMPILER
    stream::ProgramPictures program_pictures(beside("shaders"));
    frames = [&](Id program, bool hook, process::Fd channel) { program_pictures.read({program, hook}, std::move(channel)); };
#endif
    // Outlives the saver, so programs get their grace once the save is closed.
#if DV_CODE_PROCESS
    process::Processes processes(*world, {}, shared.get(), frames);
#else
    process::Processes processes(*world, {}, nullptr, frames);
#endif
    device::Devices devices(*world, library.picking());
    save::Saver saver(*world, args.board, board_id);
    sync::TreeSync tree_sync(*world, network, sync_config);
    wires::Wires event_wires(*world, network);
    streams::Streams record_streams(*world, network);
#if DV_SHADER_COMPILER
    std::string shader_error;
    const std::optional<Scene> scene = share_scene(*world, &shader_error);
    if (!scene) {
        std::fprintf(stderr, "cannot compile the scene the iPads draw with: %s\n", shader_error.c_str());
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
    const std::vector<std::string> addresses = stack.local_addresses();
    std::printf("listening on %s#%s, %.0f steps a second, run %016llx\n", addresses.empty() ? "nowhere" : addresses.front().c_str(), stack.key().c_str(),
                double(rate()), (unsigned long long)tree_sync.run());
    std::fflush(stdout);
    const std::string port = addresses.empty() ? std::string() : addresses.front().substr(addresses.front().rfind(':') + 1);
    if (!port.empty()) tell(std::string(kPort) + port);
    std::unique_ptr<pairing::Invitation> invitation;
    if (args.all_interfaces && !addresses.empty()) {
        // A code goes to a terminal, never to a log.
        const bool terminal = isatty(STDOUT_FILENO);
        if (terminal && paired.list().empty()) paired.new_code();
        const auto show = [&tell, &paired, &stack, terminal](const std::string& address) {
            const std::string code = terminal ? paired.code() : std::string();
            tell(std::string(kLink) + (address.empty() ? std::string() : pairing::link(address, stack.key(), code)));
        };
        invitation = std::make_unique<pairing::Invitation>(*world, paired, stack.key(), beside_key(args, kSocket),
                                                           [&addresses] { return pairing::reachable(addresses.front()); }, show,
                                                           args.address.empty() ? std::string() : args.address + ":" + port);
    } else {
        std::printf("only this machine reaches the board; to pair an iPad, start davinci-node with --all-interfaces\n");
    }
    std::fflush(stdout);

    // Steps begin on time also while agents' systems keep every core busy.
    dv::ask_for_short_slices();
    auto next = std::chrono::steady_clock::now();
    while (!g_stop) {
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

} // namespace

int main(int argc, char** argv) {
    // A word before the options is a command, and unpair's next word its device.
    const auto word = [&]() -> std::string {
        if (argc < 2 || argv[1][0] == '-') return {};
        --argc;
        return *++argv;
    };
    const std::string command = word(), device = command == "unpair" ? word() : std::string();
    if (!command.empty() && command != "pair" && command != "unpair") usage();
    Args args = parse(argc, argv);
    if (!find_key(args)) return 1;
    if (command == "pair") return pair(args);
    if (command == "unpair") return unpair(args, device);
    // For the board process, which starts with them.
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    // A closed terminal; nohup has it ignored before the start, and it stays so.
    if (std::signal(SIGHUP, on_signal) == SIG_IGN) std::signal(SIGHUP, SIG_IGN);
    std::string shown;
    return dv::node_process::run([&args](const dv::node_process::Tell& tell) { return run_board(args, tell); }, [&args, &shown](const std::string& told) {
        // The next board process listens where this one did, and a link is shown once.
        if (told.starts_with(kPort)) args.port = uint16_t(std::stoi(told.substr(kPort.size())));
        else if (told != shown) show_link((shown = told).substr(kLink.size()));
    });
}
