#include "text_input.hpp"

#include <cstring>

namespace dv::compositor {

namespace display = dv::process::display;

bool TextInput::start(Server& server, Keyboard& keyboard) {
    server_ = &server;
    keyboard_ = &keyboard;
    manager_ = wlr_text_input_manager_v3_create(server.display);
    if (!manager_) return false;
    bind<&TextInput::on_new_input>(new_input_, &manager_->events.new_text_input, this);
    bind<&TextInput::on_focus_change>(focus_change_, &server.seat->keyboard_state.events.focus_change, this);
    return true;
}

void TextInput::stop() {
    fields_.clear();
    new_input_.disconnect();
    focus_change_.disconnect();
}

void TextInput::on_new_input(wlr_text_input_v3* input) {
    auto field = std::make_unique<Field>();
    field->owner = this;
    field->input = input;
    bind<&Field::on_change>(field->enable, &input->events.enable, field.get());
    bind<&Field::on_change>(field->commit, &input->events.commit, field.get());
    bind<&Field::on_change>(field->disable, &input->events.disable, field.get());
    bind<&Field::on_destroy>(field->destroy, &input->events.destroy, field.get());
    fields_.push_back(std::move(field));
    enter_if_focused(input, server_->seat->keyboard_state.focused_surface);
}

// Text input follows keyboard focus: leave the old surface, enter the new one if the field's app owns it.
void TextInput::on_focus_change(wlr_seat_keyboard_focus_change_event* event) {
    for (auto& field : fields_) {
        wlr_text_input_v3* input = field->input;
        if (input->focused_surface && input->focused_surface != event->new_surface) wlr_text_input_v3_send_leave(input);
        enter_if_focused(input, event->new_surface);
    }
    report();
}

void TextInput::enter_if_focused(wlr_text_input_v3* input, wlr_surface* surface) {
    if (!surface || input->focused_surface == surface) return;
    if (wl_resource_get_client(input->resource) != wl_resource_get_client(surface->resource)) return;
    wlr_text_input_v3_send_enter(input, surface);
}

wlr_text_input_v3* TextInput::active() const {
    wlr_surface* focus = server_->seat->keyboard_state.focused_surface;
    for (const auto& field : fields_) {
        if (focus && field->input->current_enabled && field->input->focused_surface == focus) return field->input;
    }
    return nullptr;
}

void TextInput::forget(Field* field) {
    fields_.remove_if([&](const std::unique_ptr<Field>& f) { return f.get() == field; });
    report();
}

// Tells the node about the focused field when anything about it changed.
void TextInput::report() {
    display::TextInputState state;
    if (wlr_text_input_v3* input = active()) {
        double x = 0, y = 0;
        server_->origin(input->focused_surface, x, y);
        const wlr_box& caret = input->current.cursor_rectangle;
        state.enabled = 1;
        state.hint = input->current.content_type.hint;
        state.purpose = input->current.content_type.purpose;
        state.caret_x = caret.x + int32_t(x);
        state.caret_y = caret.y + int32_t(y);
        state.caret_width = caret.width;
        state.caret_height = caret.height;
    }
    if (std::memcmp(&state, &reported_, sizeof(state)) == 0) return;
    reported_ = state;
    server_->channel.send(state);
}

void TextInput::edit(const display::TextEdit& e, uint32_t time_ms) {
    wlr_text_input_v3* input = active();
    if (!input) {
        keyboard_->type(e.commit, time_ms);
        return;
    }
    if (e.delete_before || e.delete_after) wlr_text_input_v3_send_delete_surrounding_text(input, e.delete_before, e.delete_after);
    if (!e.commit.empty()) wlr_text_input_v3_send_commit_string(input, e.commit.c_str());
    if (!e.preedit.empty()) {
        wlr_text_input_v3_send_preedit_string(input, e.preedit.c_str(), e.preedit_cursor_begin, e.preedit_cursor_end);
    }
    wlr_text_input_v3_send_done(input);
}

} // namespace dv::compositor
