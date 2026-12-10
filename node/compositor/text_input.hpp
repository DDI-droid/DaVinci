#pragma once
#include <list>
#include <memory>

#include "davinci/process/display.hpp"
#include "hook.hpp"
#include "keyboard.hpp"
#include "server.hpp"

namespace dv::compositor {

// text-input-v3: the compositor is the input method, the iPad's keyboard composes, and the node hears where the field is.
class TextInput {
public:
    bool start(Server& server, Keyboard& keyboard);
    void stop();
    // Applies the edit to the focused enabled field, or types its committed text on spare keys when there is none.
    void edit(const process::display::TextEdit& e, uint32_t time_ms);

private:
    struct Field {
        TextInput* owner = nullptr;
        wlr_text_input_v3* input = nullptr;
        Hook enable, commit, disable, destroy;
        void on_change() { owner->report(); }
        void on_destroy() { owner->forget(this); }
    };

    void on_new_input(wlr_text_input_v3* input);
    void on_focus_change(wlr_seat_keyboard_focus_change_event* event);
    void enter_if_focused(wlr_text_input_v3* input, wlr_surface* surface);
    wlr_text_input_v3* active() const;
    void forget(Field* field);
    void report();

    Server* server_ = nullptr;
    Keyboard* keyboard_ = nullptr;
    wlr_text_input_manager_v3* manager_ = nullptr;
    std::list<std::unique_ptr<Field>> fields_;
    process::display::TextInputState reported_{};
    Hook new_input_, focus_change_;
};

} // namespace dv::compositor
