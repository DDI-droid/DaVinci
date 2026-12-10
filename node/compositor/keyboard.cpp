#include "keyboard.hpp"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>

namespace dv::compositor {

namespace display = dv::process::display;

namespace {

constexpr const char* kKeyboardName = "davinci-keyboard";
const wlr_keyboard_impl kKeyboardImpl = {kKeyboardName, nullptr};
// XKB keycodes are evdev codes plus 8; X11 apps under Xwayland reach keycodes up to 255 only.
constexpr xkb_keycode_t kEvdevOffset = 8;
constexpr xkb_keycode_t kFirstSpare = kEvdevOffset + 1;
constexpr xkb_keycode_t kLastX11Keycode = 255;
constexpr size_t kKeysymNameMax = 64;
constexpr const char* kSymbolsSection = "xkb_symbols";
constexpr const char* kSectionEnd = "\n};";

std::vector<xkb_keycode_t> spare_keys(xkb_keymap* layout) {
    std::vector<xkb_keycode_t> spare;
    xkb_keymap_key_for_each(
        layout,
        [](xkb_keymap* map, xkb_keycode_t code, void* data) {
            bool reachable = code >= kFirstSpare && code <= kLastX11Keycode && xkb_keymap_key_get_name(map, code);
            if (reachable && xkb_keymap_num_layouts_for_key(map, code) == 0) {
                static_cast<std::vector<xkb_keycode_t>*>(data)->push_back(code);
            }
        },
        &spare);
    return spare;
}

std::vector<xkb_keysym_t> keysyms(const std::string& utf8) {
    std::vector<xkb_keysym_t> out;
    auto points = display::decode_utf8(utf8);
    if (!points) return out;
    for (char32_t cp : *points) {
        xkb_keysym_t sym = xkb_utf32_to_keysym(uint32_t(cp));
        if (sym != XKB_KEY_NoSymbol) out.push_back(sym);
    }
    return out;
}

// The end of the longest run from start that needs no more distinct keysyms than there are spare keys.
size_t chunk_end(const std::vector<xkb_keysym_t>& syms, size_t start, size_t keys) {
    std::set<xkb_keysym_t> distinct;
    size_t i = start;
    for (; i < syms.size(); ++i) {
        if (!distinct.count(syms[i]) && distinct.size() == keys) break;
        distinct.insert(syms[i]);
    }
    return i;
}

bool terminated(const char (&name)[display::kKeymapNameMax]) { return std::memchr(name, 0, sizeof(name)) != nullptr; }
const char* or_default(const char* name) { return *name ? name : nullptr; }

} // namespace

bool Keyboard::start(Server& server) {
    server_ = &server;
    wlr_keyboard_init(&keyboard_, &kKeyboardImpl, kKeyboardName);
    ready_ = true;
    context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* layout = context_ ? xkb_keymap_new_from_names(context_, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
    if (!layout || !use_layout(layout)) return false;
    wlr_seat_set_keyboard(server.seat, &keyboard_);
    return true;
}

void Keyboard::stop() {
    if (ready_) wlr_keyboard_finish(&keyboard_);
    ready_ = false;
}

Keyboard::~Keyboard() {
    stop();
    if (layout_) xkb_keymap_unref(layout_);
    if (context_) xkb_context_unref(context_);
}

// Takes the layout's reference.
bool Keyboard::use_layout(xkb_keymap* layout) {
    if (!wlr_keyboard_set_keymap(&keyboard_, layout)) {
        xkb_keymap_unref(layout);
        return false;
    }
    if (layout_) xkb_keymap_unref(layout_);
    layout_ = layout;
    spare_ = spare_keys(layout);
    on_spare_.assign(spare_.size(), XKB_KEY_NoSymbol);
    next_slot_ = 0;
    return true;
}

void Keyboard::set_layout(const display::Keymap& m) {
    if (!terminated(m.layout) || !terminated(m.variant) || !terminated(m.options)) return;
    xkb_rule_names names{nullptr, nullptr, or_default(m.layout), or_default(m.variant), or_default(m.options)};
    if (xkb_keymap* layout = xkb_keymap_new_from_names(context_, &names, XKB_KEYMAP_COMPILE_NO_FLAGS)) use_layout(layout);
}

void Keyboard::key(const display::Key& k) {
    if (k.code <= KEY_MAX) notify(k.code, k.pressed != 0, k.time_ms);
}

void Keyboard::focus(wlr_surface* surface) {
    wlr_seat_keyboard_notify_enter(server_->seat, surface, keyboard_.keycodes, keyboard_.num_keycodes, &keyboard_.modifiers);
}

void Keyboard::type(const std::string& utf8, uint32_t time_ms) {
    std::vector<xkb_keysym_t> syms = keysyms(utf8);
    for (size_t start = 0; start < syms.size();) {
        size_t end = chunk_end(syms, start, spare_.size());
        if (end == start) return;
        std::vector<xkb_keysym_t> chunk(syms.begin() + long(start), syms.begin() + long(end));
        if (!place(chunk)) return;
        for (xkb_keysym_t sym : chunk) tap(spare_[slot_of(sym)], time_ms);
        start = end;
    }
}

size_t Keyboard::slot_of(xkb_keysym_t sym) const {
    return size_t(std::find(on_spare_.begin(), on_spare_.end(), sym) - on_spare_.begin());
}

// Puts each keysym of the chunk on a spare key, taking keys whose keysyms the chunk does not need.
bool Keyboard::place(const std::vector<xkb_keysym_t>& chunk) {
    bool changed = false;
    for (xkb_keysym_t sym : chunk) {
        if (slot_of(sym) != spare_.size()) continue;
        for (size_t step = 0; step < spare_.size(); ++step) {
            size_t slot = (next_slot_ + step) % spare_.size();
            if (std::find(chunk.begin(), chunk.end(), on_spare_[slot]) != chunk.end()) continue;
            on_spare_[slot] = sym;
            next_slot_ = (slot + 1) % spare_.size();
            changed = true;
            break;
        }
    }
    return !changed || apply_spare_keys();
}

// The layout with a symbols line added for each spare key in use.
bool Keyboard::apply_spare_keys() {
    char* text = xkb_keymap_get_as_string(layout_, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!text) return false;
    std::string keymap(text);
    std::free(text);
    size_t symbols = keymap.find(kSymbolsSection);
    size_t end = symbols == std::string::npos ? symbols : keymap.find(kSectionEnd, symbols);
    if (end == std::string::npos) return false;
    std::string keys;
    for (size_t i = 0; i < spare_.size(); ++i) {
        char name[kKeysymNameMax];
        if (on_spare_[i] == XKB_KEY_NoSymbol || xkb_keysym_get_name(on_spare_[i], name, sizeof(name)) < 0) continue;
        keys += std::string("\tkey <") + xkb_keymap_key_get_name(layout_, spare_[i]) + "> { [ " + name + " ] };\n";
    }
    keymap.insert(end + 1, keys);
    xkb_keymap* typed = xkb_keymap_new_from_string(context_, keymap.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!typed) return false;
    bool ok = wlr_keyboard_set_keymap(&keyboard_, typed);
    xkb_keymap_unref(typed);
    return ok;
}

void Keyboard::tap(xkb_keycode_t code, uint32_t time_ms) {
    notify(code - kEvdevOffset, true, time_ms);
    notify(code - kEvdevOffset, false, time_ms);
}

void Keyboard::notify(uint32_t evdev_code, bool pressed, uint32_t time_ms) {
    wlr_keyboard_key_event ev{};
    ev.time_msec = time_ms;
    ev.keycode = evdev_code;
    ev.update_state = true;
    ev.state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
    wlr_keyboard_notify_key(&keyboard_, &ev);
    wlr_seat_keyboard_notify_key(server_->seat, ev.time_msec, ev.keycode, ev.state);
    wlr_seat_keyboard_notify_modifiers(server_->seat, &keyboard_.modifiers);
}

} // namespace dv::compositor
