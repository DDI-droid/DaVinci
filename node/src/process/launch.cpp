#include "davinci/process/launch.hpp"

#include <set>

extern char** environ;

namespace dv::process {

namespace {

constexpr const char* kPreloadVar = "LD_PRELOAD";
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
    env.append(env.get(kLayerPathVar) ? kLayerPathVar : kAddLayerPathVar, p.path, kPathSeparator);
    env.append(kLayersEnableVar, p.layer, kLayerListSeparator);
}

bool valid_name(const std::string& s) {
    return !s.empty() && s.find('=') == std::string::npos;
}

} // namespace

std::optional<std::string> invalid(const LaunchSpec& spec) {
    if (spec.argv.empty() || spec.argv[0].empty()) return "argv is empty";
    std::set<std::string> names;
    for (const auto& c : spec.channels) {
        if (c.name.empty()) return "a channel has no name";
        if (!valid_name(c.env)) return "channel " + c.name + " has no valid variable";
        if (!names.insert(c.name).second) return "channel " + c.name + " appears twice";
    }
    for (const auto& p : spec.preload) {
        if (p.path.empty()) return "a preload has no path";
        if (p.kind == PreloadKind::VulkanLayer && p.layer.empty()) return "Vulkan layer " + p.path + " has no name";
    }
    if (spec.limits.cpus < 0) return "cpus is negative";
    if (spec.limits.cpu_weight > kCpuWeightMax) return "cpu_weight is above 10000";
    return std::nullopt;
}

std::vector<std::string> build_environment(const LaunchSpec& spec, const std::vector<std::string>& base) {
    Environment env(base);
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
