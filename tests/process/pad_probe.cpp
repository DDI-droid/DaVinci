// What a tree sees of gamepads, as games look: pad_probe list | hold | press | watch | light.
#include <SDL.h>
#include <dirent.h>
#include <fcntl.h>
#include <libudev.h>
#include <linux/input.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr const char* kInputDir = "/dev/input";
constexpr Uint32 kPressWaitMs = 10000;
constexpr Uint32 kPollMs = 5;
constexpr Uint32 kUdevWaitMs = 1000;

std::vector<std::string> input_nodes() {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(kInputDir)) {
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') names.emplace_back(e->d_name);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}

void print_input_nodes() {
    for (const auto& n : input_nodes()) std::printf("node %s\n", n.c_str());
}

// libudev's view: input devices whose database entry marks them a joystick.
std::vector<std::string> udev_joystick_nodes() {
    std::vector<std::string> nodes;
    udev* u = udev_new();
    udev_enumerate* e = u ? udev_enumerate_new(u) : nullptr;
    if (!e) {
        if (u) udev_unref(u);
        return nodes;
    }
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_property(e, "ID_INPUT_JOYSTICK", "1");
    if (udev_enumerate_scan_devices(e) == 0) {
        for (udev_list_entry* item = udev_enumerate_get_list_entry(e); item; item = udev_list_entry_get_next(item)) {
            udev_device* dev = udev_device_new_from_syspath(u, udev_list_entry_get_name(item));
            const char* node = dev ? udev_device_get_devnode(dev) : nullptr;
            if (node) nodes.emplace_back(node);
            if (dev) udev_device_unref(dev);
        }
    }
    udev_enumerate_unref(e);
    udev_unref(u);
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

int udev_joystick_count() {
    udev* u = udev_new();
    if (!u) return -1;
    udev_enumerate* e = udev_enumerate_new(u);
    if (!e) {
        udev_unref(u);
        return -1;
    }
    if (udev_enumerate_add_match_subsystem(e, "input") < 0 ||
        udev_enumerate_add_match_property(e, "ID_INPUT_JOYSTICK", "1") < 0 || udev_enumerate_scan_devices(e) < 0) {
        udev_enumerate_unref(e);
        udev_unref(u);
        return -1;
    }
    int count = 0;
    for (udev_list_entry* item = udev_enumerate_get_list_entry(e); item; item = udev_list_entry_get_next(item)) ++count;
    udev_enumerate_unref(e);
    udev_unref(u);
    return count;
}

int wait_for_udev_count(bool empty) {
    Uint32 deadline = SDL_GetTicks() + kUdevWaitMs;
    int count;
    do {
        count = udev_joystick_count();
        if (empty ? count == 0 : count > 0) return count;
        SDL_Delay(kPollMs);
    } while (SDL_GetTicks() < deadline);
    return count;
}

void print_udev_joysticks() {
    for (const auto& n : udev_joystick_nodes()) std::printf("udev %s\n", n.c_str());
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

struct JoystickInfo {
    std::string name;
    Uint16 vendor = 0;
    Uint16 product = 0;
};

int watch() {
    if (SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_EVENTS) != 0) {
        std::printf("sdl failed %s\n", SDL_GetError());
        return 1;
    }
    SDL_JoystickEventState(SDL_ENABLE);
    SDL_PumpEvents();
    int initial = SDL_NumJoysticks();
    int initial_udev = udev_joystick_count();
    std::printf("initial %d udev %d\n", initial, initial_udev);
    if (initial != 0 || initial_udev != 0) {
        SDL_Quit();
        return 1;
    }
    std::printf("ready\n");
    std::fflush(stdout);

    std::map<SDL_JoystickID, JoystickInfo> devices;
    for (;;) {
        SDL_Event event{};
        if (!SDL_WaitEventTimeout(&event, kPollMs)) continue;
        do {
            if (event.type == SDL_QUIT) {
                SDL_Quit();
                return 0;
            }
            if (event.type == SDL_JOYDEVICEADDED) {
                SDL_Joystick* joystick = SDL_JoystickOpen(event.jdevice.which);
                if (!joystick) {
                    std::printf("open failed %s\n", SDL_GetError());
                    continue;
                }
                SDL_JoystickID id = SDL_JoystickInstanceID(joystick);
                const char* name = SDL_JoystickName(joystick);
                JoystickInfo info{name ? name : "?", SDL_JoystickGetVendor(joystick), SDL_JoystickGetProduct(joystick)};
                SDL_JoystickClose(joystick);
                devices[id] = info;
                std::printf("connected %s %04x %04x\n", info.name.c_str(), unsigned(info.vendor), unsigned(info.product));
                std::printf("udev-connected %d\n", wait_for_udev_count(false));
            } else if (event.type == SDL_JOYDEVICEREMOVED) {
                auto device = devices.find(event.jdevice.which);
                if (device == devices.end()) {
                    std::printf("disconnected ? 0000 0000\n");
                    continue;
                }
                const auto& info = device->second;
                std::printf("disconnected %s %04x %04x\n", info.name.c_str(), unsigned(info.vendor), unsigned(info.product));
                std::printf("udev-disconnected %d\n", wait_for_udev_count(true));
                devices.erase(device);
            }
        } while (SDL_PollEvent(&event));
        std::fflush(stdout);
    }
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

// Switches on the light of the first pad that has one, then waits to be stopped.
int light() {
    input_event on{};
    on.type = EV_LED;
    on.code = LED_MISC;
    on.value = 1;
    for (const auto& n : input_nodes()) {
        int fd = ::open((std::string(kInputDir) + "/" + n).c_str(), O_RDWR | O_CLOEXEC);
        if (n.rfind("event", 0) != 0 || fd < 0 || ::write(fd, &on, sizeof(on)) != ssize_t(sizeof(on))) continue;
        std::printf("lit\n");
        std::fflush(stdout);
        for (;;) ::pause();
    }
    std::printf("no light\n");
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "list";
    if (mode == "press") return press();
    if (mode == "watch") return watch();
    if (mode == "light") return light();
    list();
    if (mode == "hold") {
        for (;;) ::pause();
    }
    return 0;
}
