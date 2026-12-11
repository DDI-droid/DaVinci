#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// What to run for a DaVinciProcess, as plain data that can be saved with the board.
namespace dv::process {

// Caps on a process tree; zero leaves a resource unlimited.
struct Limits {
    uint64_t memory_max = 0;  // bytes; a capped tree gets no swap, and past the cap the OOM killer acts inside it
    uint64_t memory_high = 0; // bytes; past it the tree is throttled, never killed
    double cpus = 0;          // CPU time as a number of whole CPUs, such as 1.5
    uint32_t cpu_weight = 0;  // share against the other trees, 1 to 10000
    uint32_t pids_max = 0;
    bool operator==(const Limits&) const = default;
};

enum class ChannelKind : uint8_t { Stream, Packets };

// An extra socket handed to the app. The app reads its fd number from `env`; the node finds its end by `name`.
struct Channel {
    std::string name;
    std::string env;
    ChannelKind kind = ChannelKind::Packets;
};

enum class PreloadKind : uint8_t { Library, VulkanLayer };

// Loaded into the app before it starts: a shared library, or a Vulkan layer by manifest path and layer name.
struct Preload {
    PreloadKind kind = PreloadKind::Library;
    std::string path;
    std::string layer;
};

struct LaunchSpec {
    std::vector<std::string> argv;  // argv[0] is looked up in the app's own PATH
    std::vector<std::string> env;   // "NAME=value" sets and "NAME" unsets, over the node's environment
    std::string cwd;                // empty: the node's
    std::string log;                // stdout and stderr appended here; empty: the node's
    std::vector<Preload> preload;
    std::vector<Channel> channels;
    std::vector<std::string> pads;  // one pad slot per entry, by kind name, made before the app starts
    std::vector<std::string> devices; // host device nodes or directories the tree also sees, such as /dev/kvm
    Limits limits;
    bool outlives_main = false;     // the tree keeps running after its main process exits
    uint32_t stop_grace_ms = 10000; // from SIGTERM to SIGKILL when the tree is stopped
};

// Channels take the app's fd numbers from here on, in spec order.
constexpr int kFirstChannelFd = 3;
constexpr uint32_t kCpuWeightMax = 10000;
constexpr uint64_t kCpuPeriodUs = 100000;
// The kernel's smallest cpu.max quota is 1 ms, a hundredth of the period.
constexpr double kMinCpus = 0.01;
constexpr double kMaxCpus = 65536;

// Whether a path can name a host device for a tree: under /dev, with no .. and nothing that would split a line.
bool is_device_path(const std::string& path);

// Why a spec or a set of limits cannot be applied, or nothing.
std::optional<std::string> invalid(const LaunchSpec& spec);
std::optional<std::string> invalid(const Limits& limits);

// The app's environment: base, then spec.env, then what preloads and channels add, appended and never replacing.
std::vector<std::string> build_environment(const LaunchSpec& spec, const std::vector<std::string>& base);

// The node's own environment, as "NAME=value" entries.
std::vector<std::string> current_environment();

} // namespace dv::process
