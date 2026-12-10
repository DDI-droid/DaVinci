// The Vulkan hook: its connect protocol, and the layer in real trees with a real Vulkan app (lavapipe on CI).
#include <doctest/doctest.h>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <variant>
#include <vector>

#include "davinci/process/hook.hpp"
#include "rig.hpp"

using namespace dv::process;
using namespace dv::process::test;

namespace {

Fd pair_end(int type, Fd& other) {
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, fds) == 0);
    other = Fd(fds[1]);
    return Fd(fds[0]);
}

void send_packet(int socket, const void* data, size_t size, const std::vector<int>& fds) {
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 2)] = {};
    iovec iov{const_cast<void*>(data), size};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }
    REQUIRE(::sendmsg(socket, &msg, MSG_NOSIGNAL) == ssize_t(size));
}

// Why accept refused what an app sent on the shared channel.
std::string refusal(const void* data, size_t size, const std::vector<int>& fds) {
    Fd app;
    Fd node = pair_end(SOCK_SEQPACKET, app);
    send_packet(app.get(), data, size, fds);
    std::string error;
    CHECK_FALSE(hook::accept(node.get(), &error));
    return error;
}

} // namespace

TEST_CASE("hook: accept takes a process's own connection, non-blocking; nothing waiting is no error") {
    Fd app, theirs;
    Fd node = pair_end(SOCK_SEQPACKET, app);
    Fd mine = pair_end(SOCK_SEQPACKET, theirs);
    std::string error;
    CHECK_FALSE(hook::accept(node.get(), &error));
    CHECK(error.empty());

    hook::Connect connect;
    send_packet(app.get(), &connect, sizeof(connect), {theirs.get()});
    auto connection = hook::accept(node.get(), &error);
    REQUIRE_MESSAGE(connection, error);
    CHECK((::fcntl(connection->get(), F_GETFL) & O_NONBLOCK) != 0);
    REQUIRE(::send(mine.get(), "f", 1, MSG_NOSIGNAL) == 1);
    char byte = 0;
    CHECK(::recv(connection->get(), &byte, 1, 0) == 1);
    CHECK(byte == 'f');
}

TEST_CASE("hook: accept refuses anything but a connect carrying one Unix packet socket") {
    hook::Connect connect;
    Fd a, b, c;
    Fd packets = pair_end(SOCK_SEQPACKET, a);
    Fd more = pair_end(SOCK_SEQPACKET, b);
    Fd stream = pair_end(SOCK_STREAM, c);
    int pipe_fds[2];
    REQUIRE(::pipe2(pipe_fds, O_CLOEXEC) == 0);
    Fd pipe_read(pipe_fds[0]), pipe_write(pipe_fds[1]);

    CHECK(refusal(&connect, sizeof(connect), {}) == "a connect message carries one fd");
    CHECK(refusal(&connect, sizeof(connect), {packets.get(), more.get()}) == "a connect message carries one fd");
    CHECK(refusal(&connect, sizeof(connect), {stream.get()}) == "a connection must be a Unix packet socket");
    CHECK(refusal(&connect, sizeof(connect), {pipe_read.get()}) == "a connection must be a Unix packet socket");
    display::Header frame{display::Kind::Frame, sizeof(hook::Connect)};
    CHECK(refusal(&frame, sizeof(frame), {packets.get()}) == "not a connect message");
    char longer[sizeof(connect) * 2] = {};
    std::memcpy(longer, &connect, sizeof(connect));
    CHECK(refusal(longer, sizeof(longer), {packets.get()}) == "connect message cut short");

    Fd gone;
    Fd node = pair_end(SOCK_SEQPACKET, gone);
    gone.reset();
    std::string error;
    CHECK_FALSE(hook::accept(node.get(), &error));
    CHECK(error == "the app closed the hook channel");
}

TEST_CASE("hook: add puts the layer and its channel in a launch spec, never replacing the user's layers") {
    LaunchSpec s;
    s.argv = {"game"};
    hook::add(s, "/opt/davinci/VkLayer_davinci_hook.json");
    REQUIRE(s.preload.size() == 1);
    CHECK(s.preload[0].kind == PreloadKind::VulkanLayer);
    CHECK(s.preload[0].path == "/opt/davinci/VkLayer_davinci_hook.json");
    CHECK(s.preload[0].layer == hook::kLayerName);
    REQUIRE(s.channels.size() == 1);
    CHECK(s.channels[0].name == hook::kChannelName);
    CHECK(s.channels[0].env == hook::kChannelEnv);
    CHECK(s.channels[0].kind == ChannelKind::Packets);
    CHECK_FALSE(invalid(s));
    auto env = build_environment(s, {"VK_LOADER_LAYERS_ENABLE=VK_LAYER_USER_overlay"});
    CHECK(std::count(env.begin(), env.end(), "VK_LOADER_LAYERS_ENABLE=VK_LAYER_USER_overlay,VK_LAYER_DAVINCI_hook") == 1);
}

#if defined(DV_VK_PRESENT_PROBE) && defined(DV_VKHOOK_MANIFEST)
namespace {

constexpr int kFrames = 30;
constexpr int kFewFrames = 12;
constexpr const char* kFrameMs = "16";
constexpr const char* kNoWaitMs = "0";
constexpr const char* kColour = "336699";
constexpr const char* kSecondColour = "cc8844";
constexpr uint32_t kWidth = 64, kHeight = 48;
constexpr uint64_t kLinear = 0; // DRM_FORMAT_MOD_LINEAR
// lavapipe compiles its shaders at start, and slower under the sanitizers.
constexpr std::chrono::seconds kTreeTime{60};

struct Pixel {
    uint8_t b, g, r;
    bool operator==(const Pixel&) const = default;
};
constexpr Pixel kExpected{0x99, 0x66, 0x33};
constexpr Pixel kSecondExpected{0x44, 0x88, 0xcc};

// A device that can export dmabufs: lavapipe through udmabuf, or a GPU's render node.
// CI sets DV_REQUIRE_VKHOOK, so there one missing fails instead of skipping.
bool can_export() {
    if (::access("/dev/udmabuf", R_OK | W_OK) == 0 || std::filesystem::exists("/dev/dri/renderD128")) return true;
    REQUIRE_FALSE(std::getenv("DV_REQUIRE_VKHOOK"));
    MESSAGE("no /dev/udmabuf or render node: Vulkan hook tests skipped");
    return false;
}

LaunchSpec vk_app(Rig& r, std::vector<std::string> args, const char* log) {
    LaunchSpec s;
    s.argv = {DV_VK_PRESENT_PROBE};
    s.argv.insert(s.argv.end(), args.begin(), args.end());
    s.log = r.log_path(log);
    s.env = {"ASAN_OPTIONS=detect_leaks=0"};
    hook::add(s, DV_VKHOOK_MANIFEST);
    return s;
}

// The first pixel of a frame, read from its dmabuf as the CPU sees it.
Pixel first_pixel(const display::ReceivedFrame& f) {
    REQUIRE(f.frame.modifier == kLinear);
    size_t size = f.frame.offsets[0] + size_t(f.frame.strides[0]) * f.frame.height;
    int fd = f.fds[0].get();
    void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    REQUIRE(map != MAP_FAILED);
    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    const auto* p = static_cast<const uint8_t*>(map) + f.frame.offsets[0];
    Pixel pixel{p[0], p[1], p[2]};
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    ::munmap(map, size);
    return pixel;
}

struct Received {
    size_t connection;
    display::Frame frame;
    Pixel pixel;
};

struct Reading {
    bool give_back = true;                                     // return each frame with FrameDone
    size_t close_after = std::numeric_limits<size_t>::max();  // frames, then the node closes every connection
};

// The node's side of a tree's hook until the tree ends: connections as processes open them, and their frames.
struct HookReader {
    Rig& rig;
    Handle tree;
    Reading reading;
    std::vector<Fd> connections;
    std::vector<Received> frames;
    std::vector<std::string> errors;

    void run() {
        int channel = rig.sup->channel(tree, hook::kChannelName);
        REQUIRE(channel >= 0);
        auto deadline = std::chrono::steady_clock::now() + kTreeTime;
        while (!rig.find(tree, Event::Kind::Ended)) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            wait_readable(channel);
            while (auto c = hook::accept(channel)) connections.push_back(std::move(*c));
            drain();
            rig.sup->poll(0, rig.events);
        }
        drain();
    }

    void wait_readable(int channel) {
        std::vector<pollfd> fds{{channel, POLLIN, 0}};
        for (const Fd& c : connections) {
            if (c) fds.push_back({c.get(), POLLIN, 0});
        }
        ::poll(fds.data(), fds.size(), kPollMs);
    }

    void drain() {
        for (size_t i = 0; i < connections.size(); ++i) {
            std::string error;
            while (connections[i]) {
                auto m = display::receive(connections[i].get(), &error);
                if (!m) break;
                auto* f = std::get_if<display::ReceivedFrame>(&*m);
                REQUIRE(f);
                frames.push_back({i, f->frame, first_pixel(*f)});
                if (reading.give_back) give_back(connections[i].get(), f->frame.sequence);
                if (frames.size() >= reading.close_after) {
                    for (Fd& c : connections) c.reset();
                    return;
                }
            }
            if (!error.empty()) {
                errors.push_back(error);
                connections[i].reset();
            }
        }
    }

    static void give_back(int connection, uint64_t sequence) {
        display::FrameDone done;
        done.sequence = sequence;
        ::send(connection, &done, sizeof(done), MSG_NOSIGNAL | MSG_DONTWAIT);
    }

    const ExitStatus& status() const { return rig.find(tree, Event::Kind::Ended)->status; }
};

HookReader read_tree(Rig& r, const LaunchSpec& s, Reading reading = {}) {
    HookReader reader{r, r.launch(s), reading, {}, {}, {}};
    reader.run();
    INFO(slurp(s.log));
    CHECK(reader.status() == ExitStatus{});
    for (const std::string& e : reader.errors) CHECK(e == display::kClosed);
    return reader;
}

} // namespace

TEST_CASE("hook: each frame the app presents reaches the node through display::receive, with its pixels") {
    if (!can_export()) return;
    Rig r;
    HookReader reader = read_tree(r, vk_app(r, {std::to_string(kFrames), kFrameMs, kColour}, "frames.log"));
    CHECK(reader.connections.size() == 1);
    CHECK(reader.frames.size() > display::kMaxFramesInFlight);
    uint64_t last = 0;
    for (const Received& got : reader.frames) {
        CHECK(got.frame.width == kWidth);
        CHECK(got.frame.height == kHeight);
        CHECK(got.frame.format == display::fourcc('X', 'R', '2', '4'));
        CHECK(got.pixel == kExpected);
        CHECK(got.frame.sequence > last);
        last = got.frame.sequence;
    }
}

TEST_CASE("hook: a node that returns no frame gets at most a ring of them, and the app never waits for it") {
    if (!can_export()) return;
    Rig r;
    Reading keep{.give_back = false};
    HookReader reader = read_tree(r, vk_app(r, {std::to_string(kFewFrames), kNoWaitMs, kColour}, "held.log"), keep);
    CHECK(reader.frames.size() >= 1);
    CHECK(reader.frames.size() <= display::kMaxFramesInFlight);
}

TEST_CASE("hook: each process in the tree opens its own connection, so its frames and FrameDone stay its own") {
    if (!can_export()) return;
    Rig r;
    auto s = vk_app(r, {std::to_string(kFrames), kFrameMs, kColour, kSecondColour}, "two.log");
    HookReader reader = read_tree(r, s);
    REQUIRE(reader.connections.size() == 2);
    std::vector<Pixel> seen(2);
    std::vector<size_t> counts(2);
    for (const Received& got : reader.frames) {
        if (counts[got.connection]++ == 0) seen[got.connection] = got.pixel;
        CHECK(got.pixel == seen[got.connection]);
    }
    CHECK(counts[0] > display::kMaxFramesInFlight);
    CHECK(counts[1] > display::kMaxFramesInFlight);
    bool both = (seen[0] == kExpected && seen[1] == kSecondExpected) || (seen[0] == kSecondExpected && seen[1] == kExpected);
    CHECK(both);
}

TEST_CASE("hook: an app whose node closed its connection keeps presenting and exits normally") {
    if (!can_export()) return;
    Rig r;
    Reading close{.close_after = 1};
    HookReader reader = read_tree(r, vk_app(r, {std::to_string(kFrames), kFrameMs, kColour}, "closed.log"), close);
    CHECK(reader.frames.size() == 1);
}

TEST_CASE("hook: without its channel the layer only passes calls through") {
    if (!can_export()) return;
    Rig r;
    auto s = vk_app(r, {std::to_string(kFewFrames), kNoWaitMs, kColour}, "alone.log");
    s.channels.clear();
    Handle h = r.launch(s);
    INFO(slurp(s.log));
    CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{});
}
#endif
