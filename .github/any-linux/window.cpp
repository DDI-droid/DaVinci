#include <filesystem>

#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/lib/vulkan_hook.hpp"

// Starts a program with a window, which says how large its display is, an X11 launcher that leaves its window to another process, and a Vulkan program whose loader says that it has the hook.
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"dv_test_wayland_client", "show", "336699"};
    spec.display = {640, 360};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    spec.argv = {"dv_test_x11_client", "launcher", "336699"};
    spec.outlives_main = true;
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    dv::process::LaunchSpec vulkan;
    vulkan.argv = {"dv_vk_present_probe", "60000", "16", "336699"};
    vulkan.env = {"VK_LOADER_DEBUG=layer"};
    dv::process::hook::add(vulkan, std::filesystem::read_symlink("/proc/self/exe").parent_path() / "VkLayer_davinci_hook.json");
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, vulkan), dv::process::Wanted::Running});
});
