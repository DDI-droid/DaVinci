#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <limits>

#include "davinci/process/display.hpp"
#include "davinci/process/launch.hpp"

using namespace dv::process;

namespace {

bool has(const std::vector<std::string>& env, const std::string& entry) {
    return std::find(env.begin(), env.end(), entry) != env.end();
}

bool names(const std::vector<std::string>& env, const std::string& name) {
    return std::any_of(env.begin(), env.end(), [&](const std::string& e) { return e.rfind(name + "=", 0) == 0; });
}

} // namespace

TEST_CASE("process: a spec needs a program, named channels with variables, and limits in range") {
    LaunchSpec s;
    CHECK(invalid(s));
    s.argv = {"true"};
    CHECK_FALSE(invalid(s));
    s.channels = {{"a", "A_FD"}, {"a", "B_FD"}};
    CHECK(invalid(s));
    s.channels = {{"a", ""}};
    CHECK(invalid(s));
    s.channels = {{"a", "A_FD"}};
    s.preload = {{PreloadKind::VulkanLayer, "/x/layer.json", ""}};
    CHECK(invalid(s));
    s.preload = {};
    s.limits.cpu_weight = kCpuWeightMax + 1;
    CHECK(invalid(s));
}

TEST_CASE("process: a display has both a width and a height, up to what the compositor makes") {
    LaunchSpec s;
    s.argv = {"true"};
    for (DisplaySize fits : {DisplaySize{}, DisplaySize{1, 1}, DisplaySize{display::kMaxDimension, display::kMaxDimension}}) {
        s.display = fits;
        CHECK_FALSE(invalid(s));
    }
    for (DisplaySize wrong : {DisplaySize{640, 0}, DisplaySize{0, 360}, DisplaySize{display::kMaxDimension + 1, 360}, DisplaySize{640, display::kMaxDimension + 1}}) {
        s.display = wrong;
        CHECK(invalid(s));
    }
}

TEST_CASE("process: channels may not share a variable or take one a preload writes") {
    LaunchSpec s;
    s.argv = {"true"};
    s.channels = {{"a", "SAME_FD"}, {"b", "SAME_FD"}};
    CHECK(invalid(s));
    for (const char* v : {"LD_PRELOAD", "VK_LAYER_PATH", "VK_ADD_LAYER_PATH", "VK_LOADER_LAYERS_ENABLE"}) {
        s.channels = {{"a", v}};
        CHECK(invalid(s));
    }
}

TEST_CASE("process: CPU limits are finite and within what cpu.max takes") {
    Limits l;
    CHECK_FALSE(invalid(l));
    for (double cpus : {0.001, -1.0, kMaxCpus * 2, std::nan(""), std::numeric_limits<double>::infinity()}) {
        l.cpus = cpus;
        CHECK(invalid(l));
    }
    l.cpus = kMinCpus;
    CHECK_FALSE(invalid(l));
}

TEST_CASE("process: the environment is the node's, then the spec's sets and unsets") {
    LaunchSpec s;
    s.argv = {"true"};
    s.env = {"KEEP=new", "GONE", "ADDED=1"};
    auto env = build_environment(s, {"KEEP=old", "GONE=x", "OTHER=y"});
    CHECK(has(env, "KEEP=new"));
    CHECK(has(env, "ADDED=1"));
    CHECK(has(env, "OTHER=y"));
    CHECK_FALSE(names(env, "GONE"));
}

TEST_CASE("process: SDL watches the tree's private input directory instead of udev") {
    LaunchSpec s;
    s.argv = {"true"};
    s.env = {"SDL_JOYSTICK_DISABLE_UDEV=0"};
    auto env = build_environment(s, {"SDL_JOYSTICK_DISABLE_UDEV=0"});
    CHECK(has(env, "SDL_JOYSTICK_DISABLE_UDEV=1"));
    CHECK(std::count_if(env.begin(), env.end(), [](const std::string& e) { return e.rfind("SDL_JOYSTICK_DISABLE_UDEV=", 0) == 0; }) == 1);
}

TEST_CASE("process: preloads add to what is set and never replace it") {
    LaunchSpec s;
    s.argv = {"true"};
    s.preload = {{PreloadKind::Library, "/lib/a.so", ""}, {PreloadKind::VulkanLayer, "/l/dv.json", "VK_LAYER_DV_capture"}};
    auto env = build_environment(s, {"LD_PRELOAD=/user.so", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_user"});
    CHECK(has(env, "LD_PRELOAD=/user.so:/lib/a.so"));
    CHECK(has(env, "VK_ADD_LAYER_PATH=/l/dv.json"));
    CHECK(has(env, "VK_LOADER_LAYERS_ENABLE=VK_LAYER_user,VK_LAYER_DV_capture"));

    SUBCASE("a replaced search path is extended instead, since the loader then ignores the added one") {
        auto e = build_environment(s, {"VK_LAYER_PATH=/user/layers"});
        CHECK(has(e, "VK_LAYER_PATH=/user/layers:/l/dv.json"));
        CHECK_FALSE(names(e, "VK_ADD_LAYER_PATH"));
    }

    SUBCASE("an empty replaced search path stays empty, so the loader's own paths still count") {
        auto e = build_environment(s, {"VK_LAYER_PATH="});
        CHECK(has(e, "VK_LAYER_PATH="));
        CHECK(has(e, "VK_ADD_LAYER_PATH=/l/dv.json"));
    }
}

TEST_CASE("process: each channel's variable names its fd number in the app, in spec order") {
    LaunchSpec s;
    s.argv = {"true"};
    s.channels = {{"wayland", "WAYLAND_SOCKET", ChannelKind::Stream}, {"hook", "DV_HOOK_FD"}};
    auto env = build_environment(s, {"WAYLAND_SOCKET=99"});
    CHECK(has(env, "WAYLAND_SOCKET=" + std::to_string(kFirstChannelFd)));
    CHECK(has(env, "DV_HOOK_FD=" + std::to_string(kFirstChannelFd + 1)));
}

TEST_CASE("process: davinci-launch variables are reserved, from the spec and from the node alike") {
    LaunchSpec s;
    s.argv = {"true"};
    s.env = {"DAVINCI_LAUNCH_LD_PRELOAD=/x.so"};
    CHECK(invalid(s));
    s.env = {};
    s.channels = {{"a", "DAVINCI_LAUNCH_LD_PRELOAD"}};
    CHECK(invalid(s));
    s.channels = {};
    auto env = build_environment(s, {"DAVINCI_LAUNCH_LD_PRELOAD=/x.so", "KEEP=1"});
    CHECK_FALSE(names(env, "DAVINCI_LAUNCH_LD_PRELOAD"));
    CHECK(has(env, "KEEP=1"));
}
