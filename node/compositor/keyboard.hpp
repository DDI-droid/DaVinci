#pragma once
#include <string>
#include <vector>

#include "davinci/process/display.hpp"
#include "server.hpp"

namespace dv::compositor {

// The seat's keyboard: the keys of one plugged into the node, under its layout; for apps without text-input, characters on keys it leaves empty.
class Keyboard {
public:
    bool start(Server& server);
    void stop();
    ~Keyboard();

    void key(const process::display::Key& k);
    void set_layout(const process::display::Keymap& m);
    void type(const std::string& utf8, uint32_t time_ms);
    void focus(wlr_surface* surface);

private:
    bool use_layout(xkb_keymap* layout);
    bool place(const std::vector<xkb_keysym_t>& chunk);
    bool apply_spare_keys();
    void tap(xkb_keycode_t code, uint32_t time_ms);
    void notify(uint32_t evdev_code, bool pressed, uint32_t time_ms);
    size_t slot_of(xkb_keysym_t sym) const;

    Server* server_ = nullptr;
    wlr_keyboard keyboard_{};
    bool ready_ = false;
    xkb_context* context_ = nullptr;
    xkb_keymap* layout_ = nullptr;          // without typed characters
    std::vector<xkb_keycode_t> spare_;      // keys the layout leaves empty
    std::vector<xkb_keysym_t> on_spare_;    // what each spare key types now
    size_t next_slot_ = 0;
};

} // namespace dv::compositor
