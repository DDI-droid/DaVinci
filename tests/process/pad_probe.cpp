// What a tree sees of gamepads, as games look: pad_probe list | hold | press.
#include <SDL.h>
#include <dirent.h>
#include <libudev.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr const char* kInputDir = "/dev/input";
constexpr Uint32 kPressWaitMs = 10000;
constexpr Uint32 kPollMs = 5;

void print_input_nodes() {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(kInputDir)) {
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') names.emplace_back(e->d_name);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (const auto& n : names) std::printf("node %s\n", n.c_str());
}

// libudev's view: input devices whose database entry marks them a joystick.
void print_udev_joysticks() {
    udev* u = udev_new();
    udev_enumerate* e = u ? udev_enumerate_new(u) : nullptr;
    if (!e) return;
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_property(e, "ID_INPUT_JOYSTICK", "1");
    udev_enumerate_scan_devices(e);
    std::vector<std::string> nodes;
    for (udev_list_entry* item = udev_enumerate_get_list_entry(e); item; item = udev_list_entry_get_next(item)) {
        udev_device* dev = udev_device_new_from_syspath(u, udev_list_entry_get_name(item));
        const char* node = dev ? udev_device_get_devnode(dev) : nullptr;
        if (node) nodes.emplace_back(node);
        if (dev) udev_device_unref(dev);
    }
    udev_enumerate_unref(e);
    udev_unref(u);
    std::sort(nodes.begin(), nodes.end());
    for (const auto& n : nodes) std::printf("udev %s\n", n.c_str());
}

void print_sdl_joysticks() {
    if (SDL_Init(SDL_INIT_JOYSTICK) != 0) {
        std::printf("sdl failed %s\n", SDL_GetError());
        return;
    }
    int count = SDL_NumJoysticks();
    std::printf("sdl %d\n", count);
    for (int i = 0; i < count; ++i) {
        const char* name = SDL_JoystickNameForIndex(i);
        std::printf("sdl-name %s\n", name ? name : "?");
    }
    SDL_Quit();
}

void list() {
    print_input_nodes();
    print_udev_joysticks();
    print_sdl_joysticks();
    std::fflush(stdout);
}

// Waits for the first joystick's first button, as a game reads it.
int press() {
    if (SDL_Init(SDL_INIT_JOYSTICK) != 0 || SDL_NumJoysticks() < 1) {
        std::printf("no joystick\n");
        return 1;
    }
    SDL_Joystick* pad = SDL_JoystickOpen(0);
    std::printf("ready\n");
    std::fflush(stdout);
    for (Uint32 start = SDL_GetTicks(); SDL_GetTicks() - start < kPressWaitMs; SDL_Delay(kPollMs)) {
        SDL_JoystickUpdate();
        if (SDL_JoystickGetButton(pad, 0)) {
            std::printf("pressed\n");
            std::fflush(stdout);
            SDL_Quit();
            return 0;
        }
    }
    std::printf("never pressed\n");
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "list";
    if (mode == "press") return press();
    list();
    if (mode == "hold") {
        for (;;) ::pause();
    }
    return 0;
}
