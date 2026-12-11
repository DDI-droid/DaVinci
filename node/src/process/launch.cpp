#include "davinci/process/launch.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <set>

#include "davinci/process/launcher.hpp"
#include "davinci/process/pad.hpp"

extern char** environ;

namespace dv::process {

namespace {

constexpr const char* kLayerPathVar = "VK_LAYER_PATH";
constexpr const char* kAddLayerPathVar = "VK_ADD_LAYER_PATH";
constexpr const char* kLayersEnableVar = "VK_LOADER_LAYERS_ENABLE";
constexpr char kPathSeparator = ':';
constexpr char kLayerListSeparator = ',';

// "NAME=value" entries with set, unset and append by name.
class Environment {
public:
    explicit Environment(std::vector<std::string> entries) : entries_(std::move(entries)) {}

    void apply(const std::string& entry) {
        auto eq = entry.find('=');
        if (eq == std::string::npos) unset(entry);
        else set(entry.substr(0, eq), entry.substr(eq + 1));
    }

    std::optional<std::string> get(const std::string& name) const {
        if (auto i = find(name); i != entries_.size()) return entries_[i].substr(name.size() + 1);
        return std::nullopt;
    }

    void set(const std::string& name, const std::string& value) {
        std::string entry = name + "=" + value;
        if (auto i = find(name); i != entries_.size()) entries_[i] = std::move(entry);
        else entries_.push_back(std::move(entry));
    }

    void unset(const std::string& name) {
        if (auto i = find(name); i != entries_.size()) entries_.erase(entries_.begin() + long(i));
    }

    void append(const std::string& name, const std::string& value, char separator) {
        auto old = get(name);
        set(name, old && !old->empty() ? *old + separator + value : value);
    }

    std::vector<std::string> take() { return std::move(entries_); }

private:
    size_t find(const std::string& name) const {
        for (size_t i = 0; i < entries_.size(); ++i) {
            const auto& e = entries_[i];
            if (e.size() > name.size() && e[name.size()] == '=' && e.compare(0, name.size(), name) == 0) return i;
        }
        return entries_.size();
    }

    std::vector<std::string> entries_;
};

void add_preload(Environment& env, const Preload& p) {
    if (p.kind == PreloadKind::Library) {
        env.append(kPreloadVar, p.path, kPathSeparator);
        return;
    }
    // The loader ignores the added path once VK_LAYER_PATH is set to something.
    auto replaced = env.get(kLayerPathVar);
    env.append(replaced && !replaced->empty() ? kLayerPathVar : kAddLayerPathVar, p.path, kPathSeparator);
    env.append(kLayersEnableVar, p.layer, kLayerListSeparator);
}

bool valid_name(const std::string& s) {
    return !s.empty() && s.find('=') == std::string::npos;
}

bool preload_variable(const std::string& name) {
    for (const char* v : {kPreloadVar, kLayerPathVar, kAddLayerPathVar, kLayersEnableVar}) {
        if (name == v) return true;
    }
    return false;
}

// davinci-launch's own variables carry the app's loader settings, so nothing else may set them.
bool reserved(const std::string& entry) {
    return entry.compare(0, std::strlen(kLauncherPrefix), kLauncherPrefix) == 0;
}

std::optional<std::string> invalid_channels(const std::vector<Channel>& channels) {
    std::set<std::string> names, variables;
    for (const auto& c : channels) {
        if (c.name.empty()) return "a channel has no name";
        if (!valid_name(c.env)) return "channel " + c.name + " has no valid variable";
        if (preload_variable(c.env) || reserved(c.env)) return "channel " + c.name + " would overwrite " + c.env;
        if (!names.insert(c.name).second) return "channel " + c.name + " appears twice";
        if (!variables.insert(c.env).second) return "two channels use the variable " + c.env;
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> invalid(const Limits& l) {
    if (!std::isfinite(l.cpus) || l.cpus < 0) return "cpus must be a finite number, zero or more";
    if (l.cpus > 0 && (l.cpus < kMinCpus || l.cpus > kMaxCpus)) {
        return "cpus must be between " + std::to_string(kMinCpus) + " and " + std::to_string(kMaxCpus);
    }
    if (l.cpu_weight > kCpuWeightMax) return "cpu_weight is above " + std::to_string(kCpuWeightMax);
    return std::nullopt;
}

bool is_device_path(const std::string& path) {
    constexpr const char* kDevPrefix = "/dev/";
    return path.compare(0, std::strlen(kDevPrefix), kDevPrefix) == 0 && path.size() > std::strlen(kDevPrefix) &&
           path.find("..") == std::string::npos && path.find_first_of(" \t\n") == std::string::npos;
}

std::optional<std::string> invalid(const LaunchSpec& spec) {
    if (spec.argv.empty() || spec.argv[0].empty()) return "argv is empty";
    for (const auto& e : spec.env) {
        if (reserved(e)) return "the variable " + e.substr(0, e.find('=')) + " is reserved for davinci-launch";
    }
    if (auto why = invalid_channels(spec.channels)) return why;
    for (const auto& p : spec.preload) {
        if (p.path.empty()) return "a preload has no path";
        if (p.kind == PreloadKind::VulkanLayer && p.layer.empty()) return "Vulkan layer " + p.path + " has no name";
    }
    for (const auto& kind : spec.pads) {
        if (!find_pad_kind(kind)) return "unknown pad kind " + kind;
    }
    for (const auto& device : spec.devices) {
        if (!is_device_path(device)) return "a device must be a path under /dev without .., spaces or newlines: " + device;
    }
    return invalid(spec.limits);
}

std::vector<std::string> build_environment(const LaunchSpec& spec, const std::vector<std::string>& base) {
    std::vector<std::string> kept;
    std::copy_if(base.begin(), base.end(), std::back_inserter(kept), [](const std::string& e) { return !reserved(e); });
    Environment env(std::move(kept));
    for (const auto& e : spec.env) env.apply(e);
    for (const auto& p : spec.preload) add_preload(env, p);
    for (size_t i = 0; i < spec.channels.size(); ++i) {
        env.set(spec.channels[i].env, std::to_string(kFirstChannelFd + int(i)));
    }
    return env.take();
}

std::vector<std::string> current_environment() {
    std::vector<std::string> out;
    for (char** e = environ; e && *e; ++e) out.emplace_back(*e);
    return out;
}

} // namespace dv::process
