#include "window_input.hpp"

#include <linux/input-event-codes.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "devices/usages.hpp"

namespace dv::process {

using input::Input;
using input::Kind;
using input::Phase;

namespace {

constexpr uint64_t kNanosPerMilli = 1000000;

uint32_t time_ms(const Input& in) { return uint32_t(in.time_ns / kNanosPerMilli); }

// Linux's code of the key with this usage; 0 when it has none.
uint32_t code_of(uint32_t usage) {
    static const std::unordered_map<uint32_t, uint32_t> codes = [] {
        std::unordered_map<uint32_t, uint32_t> all;
        for (uint16_t code = 1; code < BTN_MISC; ++code)
            if (const uint32_t of = device::usage_of_key(code)) all.emplace(of, code);
        return all;
    }();
    const auto at = codes.find(usage);
    return at == codes.end() ? 0 : at->second;
}

// Whether it went out, or its program has ended; false when the program has to read first.
bool went(int channel, std::span<const char> packet) {
    return ::send(channel, packet.data(), packet.size(), MSG_DONTWAIT | MSG_NOSIGNAL) >= 0 || errno != EAGAIN;
}

display::TouchAs touch_as(World& w, Id on) {
    const TouchMode* mode = w.get<TouchMode>(on);
    if (!mode) return display::TouchAs::Either;
    return mode->as == TouchAs::Mouse ? display::TouchAs::Mouse : display::TouchAs::Touch;
}

display::TouchPhase phase_of(Phase phase) {
    switch (phase) {
    case Phase::Down: return display::TouchPhase::Down;
    case Phase::Move: return display::TouchPhase::Move;
    case Phase::Up: return display::TouchPhase::Up;
    default: return display::TouchPhase::Cancel;
    }
}

// How far the entity is turned on the board.
double turn(World& w, Id on) {
    const Quat& q = w.get<WorldPlacement>(on)->rot;
    return 2 * std::atan2(q.z, q.w);
}

void let_go(display::Touch& t) { t.phase = display::TouchPhase::Cancel; }
void let_go(display::Pen& p) { p.flags = 0; }
void let_go(display::Key& k) { k.pressed = 0; }

} // namespace

void WindowInput::open(Id program, Fd channel) {
    close(program);
    displays_[program].channel = std::move(channel);
}

void WindowInput::close(Id program) {
    displays_.erase(program);
    std::erase_if(held_, [&](const auto& held) { return held.second.program == program; });
}

void WindowInput::resize(Id program, DisplaySize size) {
    const auto at = displays_.find(program);
    if (at != displays_.end() && size.width) at->second.size = size;
}

void WindowInput::take(Id on, const Input& in) {
    if (displays_.empty()) return;
    switch (in.kind) {
    case Kind::Pointer:
    case Kind::Settle: return input::source_category(w_, in.source) == input::Source::Pencil ? pencil(on, in) : finger(on, in);
    case Kind::Key: return key(on, in);
    case Kind::Text: return text(on, in);
    default: return;
    }
}

template <class Ended> void WindowInput::lift_if(Ended ended) {
    std::erase_if(held_, [&](auto& held) {
        const bool over = ended(held.first.source, held.second);
        if (over) lift(held.second);
        return over;
    });
}

void WindowInput::arrived(const MachineArrived& machine) {
    const Id on = machines::find(w_, machine.key);
    lift_if([&](Id source, const Held&) { return source && machines::machine_of(w_, source) == on; });
}

void WindowInput::step() {
    for (auto& [program, d] : displays_) {
        while (!d.waiting.empty() && went(d.channel.get(), d.waiting.front())) d.waiting.pop_front();
        display::Resize now;
        now.width = d.size.width;
        now.height = d.size.height;
        if (windows_.rate) now.rate = windows_.rate(program);
        if (!now.width || (now.width == d.told.width && now.height == d.told.height && now.rate == d.told.rate)) continue;
        d.told = now;
        send_message(program, now);
    }
    lift_if([&](Id source, const Held& held) { return !stands(source, held); });
}

void WindowInput::finger(Id on, const Input& in) {
    if (in.kind != Kind::Pointer) return;
    const Holder by{in.source, in.kind, in.pointer};
    auto held = held_.find(by);
    const bool down = in.phase == Phase::Down;
    if (down != (held == held_.end())) return;
    const auto shown = shown_on(on);
    const auto at = shown ? pixel(on, *shown, in.at) : std::nullopt;
    if (down) {
        if (!at) return;
        display::Touch touch;
        touch.id = ++touches_;
        touch.as = touch_as(w_, on);
        held = held_.emplace(by, Held{on, shown->program, wired(on), touch}).first;
    }
    auto& t = std::get<display::Touch>(held->second.last);
    t.phase = phase_of(in.phase);
    t.time_ms = time_ms(in);
    if (at) {
        t.x = at->x;
        t.y = at->y;
    }
    send_message(held->second.program, t);
    if (t.phase == display::TouchPhase::Up || t.phase == display::TouchPhase::Cancel) held_.erase(held);
}

// A hover and a contact are two pointers of one Pencil, and while it touches only the contact counts.
void WindowInput::pencil(Id on, const Input& in) {
    const Holder by{in.source, Kind::Pointer};
    auto held = held_.find(by);
    const uint64_t contact = held == held_.end() ? 0 : held->second.contact;
    if (contact && in.pointer != contact) return;
    if (in.kind == Kind::Settle) {
        if (contact) press(held->second, in);
        return;
    }
    const bool leaves = in.phase == Phase::Cancel || in.phase == Phase::HoverEnd;
    if (held != held_.end() && (leaves || held->second.on != on)) {
        lift(held->second);
        held_.erase(held);
        held = held_.end();
    }
    const bool comes = in.phase == Phase::Down || in.phase == Phase::Hover;
    const auto shown = leaves || (held == held_.end() && !comes) ? std::nullopt : shown_on(on);
    const auto at = shown ? pixel(on, *shown, in.at) : std::nullopt;
    if (!at) return;
    if (held == held_.end()) held = held_.emplace(by, Held{on, shown->program, wired(on), display::Pen{}}).first;
    move_pencil(held->second, in, *at);
    if (in.phase != Phase::Up) return;
    lift(held->second);
    held_.erase(held);
}

void WindowInput::move_pencil(Held& pencil, const Input& in, Vec2d at) {
    const bool touches = in.phase == Phase::Down || in.phase == Phase::Move;
    const display::PenTilt tilt = display::pen_tilt(in.altitude, in.azimuth - turn(w_, pencil.on));
    pencil.contact = touches ? in.pointer : 0;
    auto& p = std::get<display::Pen>(pencil.last);
    p.time_ms = time_ms(in);
    p.flags = display::kPenNear | (touches ? display::kPenDown : 0u);
    p.x = at.x;
    p.y = at.y;
    p.tilt_x = tilt.x;
    p.tilt_y = tilt.y;
    p.rotation = display::pen_rotation(in.roll);
    if (touches) return press(pencil, in);
    p.pressure = 0;
    send_message(pencil.program, p);
}

// An estimated pressure counts only until the contact's first settled one, so that the two never alternate.
void WindowInput::press(Held& pencil, const Input& in) {
    const bool settled = in.kind == Kind::Settle || !(in.flags & input::kEstimated);
    auto& p = std::get<display::Pen>(pencil.last);
    if (in.pressure >= 0 && (settled || !pencil.settled)) {
        p.pressure = in.pressure;
        pencil.settled = settled;
    }
    send_message(pencil.program, p);
}

void WindowInput::key(Id on, const Input& in) {
    const Holder by{in.source, in.kind, in.code};
    const auto held = held_.find(by);
    if (in.phase != Phase::Down) {
        if (held == held_.end()) return;
        std::get<display::Key>(held->second.last).time_ms = time_ms(in);
        lift(held->second);
        held_.erase(held);
        return;
    }
    const auto shown = shown_on(on);
    display::Key k;
    k.time_ms = time_ms(in);
    k.code = code_of(in.code);
    k.pressed = 1;
    if (!shown || !k.code || held != held_.end()) return;
    held_[by] = {on, shown->program, wired(on), k};
    send_message(shown->program, k);
}

void WindowInput::text(Id on, const Input& in) {
    const auto shown = shown_on(on);
    if (!shown) return;
    display::TextEdit edit;
    std::string& to = in.flags & input::kComposing ? edit.preedit : edit.commit;
    to.assign(in.text, std::min<size_t>(in.text_len, input::kTextBytes));
    edit.preedit_cursor_begin = edit.preedit_cursor_end = int32_t(edit.preedit.size());
    if (const auto packet = display::text_message(edit)) send(shown->program, *packet);
}

// The program that runs with a display of its own and is this entity, or whose stream the entity shows.
std::optional<WindowInput::Shown> WindowInput::shown_on(Id on) const {
    if (displays_.contains(on)) return Shown{on, {}};
    const StreamSink* sink = w_.alive(on) ? w_.get<StreamSink>(on) : nullptr;
    if (!sink || !w_.alive(sink->stream)) return std::nullopt;
    const Shown shown{w_.parent(sink->stream), sink->stream};
    return displays_.contains(shown.program) ? std::optional(shown) : std::nullopt;
}

// The pixel of the program's display that is at a point of the board.
std::optional<Vec2d> WindowInput::pixel(Id on, const Shown& shown, Vec2d at) const {
    const WorldPlacement* placed = w_.get<WorldPlacement>(on);
    const auto part = placed && windows_.part ? windows_.part(shown.stream, input::to_local(*placed, at)) : std::nullopt;
    if (!part) return std::nullopt;
    const DisplaySize& size = displays_.at(shown.program).size;
    return Vec2d{double(part->x) * size.width, double(part->y) * size.height};
}

bool WindowInput::wired(Id on) const {
    const auto* wire = w_.get<SendTo<Input>>(on);
    return wire && wire->machine == kMainMachine;
}

// Whether what is held down there still is: its entity shows the same program, and to a finger or the Pencil its picture; its source is there, and over its wire the iPad can still say when it ends.
bool WindowInput::stands(Id source, const Held& held) const {
    const auto shown = shown_on(held.on);
    if (!shown || shown->program != held.program || (source && !w_.alive(source))) return false;
    if (!std::holds_alternative<display::Key>(held.last) && !pixel(held.on, *shown, {})) return false;
    if (!source || machines::in_own_tree(w_, source)) return true;
    const Id end = machines::end_to(w_, kMainMachine, machines::machine_of(w_, source));
    const auto* link = end ? w_.get<ConnectionState>(end) : nullptr;
    return link && link->status == ConnectionStatus::Up && (!held.wired || wired(held.on));
}

void WindowInput::lift(Held& held) {
    std::visit([&](auto& last) {
        let_go(last);
        send_message(held.program, last);
    }, held.last);
}

void WindowInput::send(Id program, std::span<const char> packet) {
    const auto at = displays_.find(program);
    if (at == displays_.end()) return;
    Display& to = at->second;
    if (!to.waiting.empty() || !went(to.channel.get(), packet)) to.waiting.emplace_back(packet.begin(), packet.end());
}

} // namespace dv::process
