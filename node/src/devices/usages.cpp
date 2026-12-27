#include "devices/usages.hpp"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <iterator>
#include <span>

#include "davinci/hid.hpp"

namespace dv::device {

namespace {

constexpr uint16_t kSimulation = 0x02, kConsumer = 0x0C;
constexpr uint16_t kButtonsInARow = 16;

// Each list in the order of its usages, 0 where Linux has no key of its own for one.
constexpr uint16_t kKeys[] = {
    KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
    KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS, KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, 0,
    KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_CAPSLOCK,
    KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END, KEY_PAGEDOWN,
    KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
    KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS, KEY_KPENTER,
    KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
    KEY_102ND, KEY_COMPOSE, KEY_POWER, KEY_KPEQUAL,
    KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18, KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23, KEY_F24,
    KEY_OPEN, KEY_HELP, KEY_PROPS, KEY_FRONT, KEY_STOP, KEY_AGAIN, KEY_UNDO, KEY_CUT, KEY_COPY, KEY_PASTE, KEY_FIND,
    KEY_MUTE, KEY_VOLUMEUP, KEY_VOLUMEDOWN, 0, 0, 0, KEY_KPCOMMA, 0,
    KEY_RO, KEY_KATAKANAHIRAGANA, KEY_YEN, KEY_HENKAN, KEY_MUHENKAN, KEY_KPJPCOMMA, 0, 0, 0,
    KEY_HANGEUL, KEY_HANJA, KEY_KATAKANA, KEY_HIRAGANA, KEY_ZENKAKUHANKAKU,
};
constexpr uint16_t kModifiers[] = {KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA, KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA};
constexpr uint16_t kDpad[] = {BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_RIGHT, BTN_DPAD_LEFT};
constexpr uint16_t kTracks[] = {KEY_NEXTSONG, KEY_PREVIOUSSONG, KEY_STOPCD};
constexpr uint16_t kPlay[] = {KEY_PLAYPAUSE};

struct List {
    uint32_t first;
    std::span<const uint16_t> codes;
};
constexpr List kLists[] = {
    {hid::usage(hid::kKeyboardKeypad, 0x04), kKeys}, {hid::usage(hid::kKeyboardKeypad, 0xE0), kModifiers}, {hid::usage(hid::kGenericDesktop, 0x90), kDpad},
    {hid::usage(kConsumer, 0xB5), kTracks},          {hid::usage(kConsumer, 0xCD), kPlay},
};

// In the order of Linux's codes, from ABS_X to ABS_BRAKE.
constexpr uint32_t kAxes[] = {
    hid::usage(hid::kGenericDesktop, hid::kX),  hid::usage(hid::kGenericDesktop, hid::kY),  hid::usage(hid::kGenericDesktop, hid::kZ),
    hid::usage(hid::kGenericDesktop, hid::kRx), hid::usage(hid::kGenericDesktop, hid::kRy), hid::usage(hid::kGenericDesktop, hid::kRz),
    hid::usage(kSimulation, 0xBB),              hid::usage(kSimulation, 0xBA),              hid::usage(kSimulation, 0xC8),
    hid::usage(kSimulation, 0xC4),              hid::usage(kSimulation, 0xC5),
};
static_assert(std::size(kKeys) == 0x94 - 0x04 + 1 && std::size(kAxes) == ABS_BRAKE + 1);

} // namespace

uint32_t usage_of_key(uint16_t code) {
    if (code == KEY_RESERVED) return 0;
    // Mouse, joystick and gamepad buttons, each kind in a row of its own.
    if (code >= BTN_MISC && code < BTN_DIGI) return hid::usage(hid::kButtonPage, uint16_t(code % kButtonsInARow + 1));
    if (code >= BTN_TRIGGER_HAPPY1 && code <= BTN_TRIGGER_HAPPY40) return hid::usage(hid::kButtonPage, uint16_t(code - BTN_TRIGGER_HAPPY1 + kButtonsInARow + 1));
    for (const List& list : kLists) {
        const auto at = std::find(list.codes.begin(), list.codes.end(), code);
        if (at != list.codes.end()) return list.first + uint32_t(at - list.codes.begin());
    }
    return 0;
}

uint32_t usage_of_axis(uint16_t code) {
    if (code < std::size(kAxes)) return kAxes[code];
    return code == ABS_HAT0X || code == ABS_HAT0Y ? hid::usage(hid::kGenericDesktop, hid::kHatSwitch) : 0;
}

} // namespace dv::device
