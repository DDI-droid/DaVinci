// Hook-test Vulkan app: presents one colour headlessly, with a + behind it another in each frame, maybe starting a second process. Args: frames ms RRGGBB[+] [RRGGBB].
#include <spawn.h>
#include <sys/wait.h>

#include <chrono>
#include <cstring>
#include <thread>

#include "vk_app.hpp"

extern char** environ;

using namespace dv::process::test;

namespace {

constexpr VkExtent2D kExtent{64, 48};
constexpr int kReds = 256;

VkSurfaceKHR headless_surface(VkInstance instance) {
    auto create = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
    if (!create) vk_fail("no headless surface");
    VkHeadlessSurfaceCreateInfoEXT info{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    vk_check(create(instance, &info, nullptr, &surface), "vkCreateHeadlessSurfaceEXT");
    return surface;
}

pid_t start_second(char* self, char* frames, char* interval, char* colour) {
    char* argv[] = {self, frames, interval, colour, nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, self, nullptr, nullptr, argv, environ) != 0) vk_fail("cannot start the second process");
    return pid;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) vk_fail("usage: vk_present_probe frames interval_ms RRGGBB [RRGGBB]");
    int frames = std::atoi(argv[1]);
    auto interval = std::chrono::milliseconds(std::atoi(argv[2]));
    pid_t second = argc == 5 ? start_second(argv[0], argv[1], argv[2], argv[4]) : 0;
    VkApp app;
    app.open({VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME, headless_surface}, kExtent);
    VkClearColorValue colour = colour_of(argv[3]);
    const bool changes = std::strchr(argv[3], '+') != nullptr;
    for (int i = 0; i < frames; ++i) {
        if (changes) colour.float32[0] = float(i % kReds) / float(kReds - 1);
        app.present(colour);
        std::this_thread::sleep_for(interval);
    }
    app.close();
    int status = 0;
    if (second && (::waitpid(second, &status, 0) != second || !WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
        vk_fail("the second process failed");
    }
    return 0;
}
