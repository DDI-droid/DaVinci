// What a tree sees of gamepads, as games look: pad_probe list | hold | press | drive.
#include <SDL.h>
#include <dirent.h>
#include <fcntl.h>
#include <libudev.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr const char* kInputDir = "/dev/input";
constexpr const char* kDevDir = "/dev";
constexpr const char* kRawPrefix = "hidraw";
constexpr const char* kEventPrefix = "event";
constexpr Uint32 kPressWaitMs = 10000;
constexpr Uint32 kPollMs = 5;
// After Start is seen, motion and touch get this long to show on the kernel's nodes, and the drivers this long to
// send rumble and lights before the controller closes.
constexpr Uint32 kSettleMs = 500;
constexpr Uint16 kRumbleStrong = 0xFFFF, kRumbleWeak = 0x8000;
constexpr Uint32 kRumbleMs = 2000;
constexpr Uint8 kLedRed = 0x11, kLedGreen = 0x22, kLedBlue = 0x33;
constexpr size_t kBitsPerLong = sizeof(unsigned long) * 8;

std::vector<std::string> names_in(const char* dir, const char* prefix = "") {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(dir)) {
        while (dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            if (n[0] != '.' && n.compare(0, std::string(prefix).size(), prefix) == 0) names.push_back(n);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}

void print_nodes() {
    for (const auto& n : names_in(kInputDir)) std::printf("node %s\n", n.c_str());
    for (const auto& n : names_in(kDevDir, kRawPrefix)) std::printf("node %s\n", n.c_str());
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
    print_nodes();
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

const char* type_name(SDL_GameControllerType type) {
    switch (type) {
    case SDL_CONTROLLER_TYPE_PS5: return "ps5";
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "switch-pro";
    default: return "other";
    }
}

bool has_bit(const unsigned long* bits, unsigned bit) { return (bits[bit / kBitsPerLong] >> (bit % kBitsPerLong)) & 1; }

// The kernel's motion and touchpad nodes, held open so they follow the pad, as games that read them do.
struct KernelNodes {
    std::vector<int> motion, touchpads;

    void open_all() {
        for (const auto& n : names_in(kInputDir, kEventPrefix)) {
            int fd = ::open((std::string(kInputDir) + "/" + n).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            unsigned long props[(INPUT_PROP_CNT + kBitsPerLong - 1) / kBitsPerLong] = {};
            if (fd < 0) continue;
            if (::ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0 && has_bit(props, INPUT_PROP_ACCELEROMETER)) motion.push_back(fd);
            else if (has_bit(props, INPUT_PROP_BUTTONPAD)) touchpads.push_back(fd);
            else ::close(fd);
        }
    }

    static void drain(int fd) {
        input_event ev;
        while (::read(fd, &ev, sizeof(ev)) > 0) {}
    }

    bool turning() const {
        for (int fd : motion) {
            drain(fd);
            for (unsigned axis : {ABS_RX, ABS_RY, ABS_RZ}) {
                input_absinfo info{};
                if (::ioctl(fd, EVIOCGABS(axis), &info) == 0 && info.value != 0) return true;
            }
        }
        return false;
    }

    bool touched() const {
        for (int fd : touchpads) {
            drain(fd);
            unsigned long keys[(KEY_CNT + kBitsPerLong - 1) / kBitsPerLong] = {};
            if (::ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) >= 0 && has_bit(keys, BTN_TOUCH)) return true;
        }
        return false;
    }
};

void say(const char* line) {
    std::printf("%s\n", line);
    std::fflush(stdout);
}

// Opens the first game controller as a game does and reports what reaches it: its type, Start, and motion and touch on
// the kernel's own nodes; then asks for rumble and a light colour.
int drive() {
    if (SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_SENSOR) != 0 || SDL_NumJoysticks() < 1 || !SDL_IsGameController(0)) {
        say("no controller");
        return 1;
    }
    SDL_GameController* pad = SDL_GameControllerOpen(0);
    const char* path = SDL_GameControllerPath(pad);
    std::printf("type %s\npath %s\n", type_name(SDL_GameControllerGetType(pad)), path ? path : "?");
    KernelNodes kernel;
    kernel.open_all();
    say("ready");
    bool pressed = false, turning = false, touched = false;
    Uint32 pressed_at = 0;
    for (Uint32 start = SDL_GetTicks(); SDL_GetTicks() - start < kPressWaitMs; SDL_Delay(kPollMs)) {
        SDL_GameControllerUpdate();
        if (!pressed && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) {
            pressed = true;
            pressed_at = SDL_GetTicks();
            say("pressed");
        }
        if (!turning && kernel.turning()) {
            turning = true;
            say("gyro");
        }
        if (!touched && kernel.touched()) {
            touched = true;
            say("touch");
        }
        if (pressed && SDL_GetTicks() - pressed_at > kSettleMs) break;
    }
    std::printf("rumble %d\n", SDL_GameControllerRumble(pad, kRumbleStrong, kRumbleWeak, kRumbleMs));
    std::printf("led %d\n", SDL_GameControllerSetLED(pad, kLedRed, kLedGreen, kLedBlue));
    std::fflush(stdout);
    SDL_Delay(kSettleMs);
    SDL_Quit();
    return pressed ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "list";
    if (mode == "press") return press();
    if (mode == "drive") return drive();
    list();
    if (mode == "hold") {
        for (;;) ::pause();
    }
    return 0;
}
