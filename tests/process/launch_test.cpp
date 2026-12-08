#include <doctest/doctest.h>

#include <algorithm>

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
}

TEST_CASE("process: each channel's variable names its fd number in the app, in spec order") {
    LaunchSpec s;
    s.argv = {"true"};
    s.channels = {{"wayland", "WAYLAND_SOCKET", ChannelKind::Stream}, {"hook", "DV_HOOK_FD"}};
    auto env = build_environment(s, {"WAYLAND_SOCKET=99"});
    CHECK(has(env, "WAYLAND_SOCKET=" + std::to_string(kFirstChannelFd)));
    CHECK(has(env, "DV_HOOK_FD=" + std::to_string(kFirstChannelFd + 1)));
}
