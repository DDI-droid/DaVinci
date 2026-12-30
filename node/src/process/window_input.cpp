#include "window_input.hpp"

#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/payloads.hpp"
#include "devices/usages.hpp"

namespace dv::process {

using input::Input;
using input::Kind;
using input::Phase;

namespace {

constexpr uint64_t kNanosPerMicro = 1000, kNanosPerMilli = 1000000;
// The longest that a tap takes, and that a finger is up between two of them.
constexpr uint64_t kTapNs = input::InteractSettings{}.double_tap_ns;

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

bool is_trackpad(World& w, Id on) {
    const TouchMode* mode = w.get<TouchMode>(on);
    return mode && mode->as == TouchAs::Trackpad;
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

// Whether that is something to tell the program.
bool let_go(display::Touch& t) {
    t.phase = display::TouchPhase::Cancel;
    return true;
}
bool let_go(display::Pen& p) {
    p.flags = 0;
    return true;
}
bool let_go(display::Key& k) { return std::exchange(k.pressed, 0); }
bool let_go(display::PointerButton& b) { return std::exchange(b.pressed, 0); }

// The cursor as a file that every renderer reads: a TGA, whose pixels are blue first and not multiplied by their alpha, from the top row down.
std::vector<uint8_t> file_of(const display::ReceivedCursor& from) {
    const display::Cursor& c = from.cursor;
    const auto low = [](uint32_t v) { return uint8_t(v); };
    const auto high = [](uint32_t v) { return uint8_t(v >> 8); };
    std::vector<uint8_t> file{0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, low(c.width), high(c.width), low(c.height), high(c.height), 32, 0x28};
    const size_t header = file.size(), row = size_t(c.width) * display::kBytesPerPixel;
    file.resize(header + row * c.height);
    for (size_t y = 0; y < c.height; ++y)
        if (::pread(from.image.get(), &file[header + y * row], row, off_t(y * c.stride)) != ssize_t(row)) return {};
    for (size_t p = header; p < file.size(); p += display::kBytesPerPixel) {
        const uint32_t alpha = file[p + 3];
        for (size_t i = p; i < p + 3; ++i) file[i] = alpha ? uint8_t(std::min(255u, (file[i] * 255u + alpha / 2) / alpha)) : uint8_t(0);
    }
    return file;
}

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
        if (windows_.rate) now.rate = rate(program);
        if (!now.width || (now.width == d.told.width && now.height == d.told.height && now.rate == d.told.rate)) continue;
        d.told = now;
        send_message(program, now);
    }
    lift_if([&](Id source, const Held& held) { return !stands(source, held); });
    tell_windows();
}

// As often as its pictures are shown, but no more often than the iPad in control shows one.
float WindowInput::rate(Id program) const {
    float most = windows_.rate(program);
    if (const Id iPad = in_control(w_, program))
        w_.query<const Screen>().each([&](Id part, const Screen& screen) {
            if (machines::machine_of(w_, part) == iPad) most = std::min(most, screen.refresh_hz);
        });
    return most;
}

// Null for what no iPad's finger or Pencil does.
Id WindowInput::iPad_of(Id source) const {
    const Id machine = w_.alive(source) ? machines::machine_of(w_, source) : Id{};
    return machine && w_.has<IPad>(machine) ? machine : Id{};
}

// Whether the program hears that source, as it always does but for the fingers and Pencils of iPads that aren't in control.
bool WindowInput::controls(Id source, Id program) const {
    const Id heard = in_control(w_, program), iPad = iPad_of(source);
    return !heard || !iPad || iPad == heard;
}

// A finger or the Pencil comes down: whether the program hears it. Its iPad takes over unless the one in control holds something down there, and what the others hold is lifted first.
bool WindowInput::takes_control(Id source, Id program) {
    const Id iPad = iPad_of(source);
    if (!iPad) return true;
    const ControlledBy* had = w_.get<ControlledBy>(program);
    ControlledBy by = had ? *had : ControlledBy{};
    if (by.how == Control::TakeOver && by.iPad != iPad && !holds_down(by.iPad, program)) {
        by.iPad = iPad;
        w_.set(program, by);
    }
    if (!controls(source, program)) return false;
    lift_if([&](Id from, const Held& held) { return held.program == program && !controls(from, program); });
    return true;
}

// A Pencil that hovers holds nothing down, and neither does a trackpad between two taps.
bool WindowInput::holds_down(Id iPad, Id program) const {
    return iPad && std::any_of(held_.begin(), held_.end(), [&](const auto& all) {
        const Held& held = all.second;
        const bool down = std::holds_alternative<display::Touch>(held.last) || held.contact || !held.trackpad.fingers.empty();
        return down && held.program == program && iPad_of(all.first.source) == iPad;
    });
}

void WindowInput::finger(Id on, const Input& in) {
    if (in.kind != Kind::Pointer) return;
    const Holder by{in.source, in.kind, in.pointer};
    auto held = held_.find(by);
    const bool down = in.phase == Phase::Down;
    if (down ? is_trackpad(w_, on) : held == held_.end()) return trackpad(on, in);
    if (down != (held == held_.end())) return;
    const auto shown = shown_on(on);
    const auto at = shown ? pixel(on, *shown, in.at) : std::nullopt;
    if (down) {
        if (!at || !takes_control(in.source, shown->program)) return;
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

// One finger moves the pointer, and two scroll until all have lifted. A tap clicks where the pointer is, and a finger that is down again soon after it holds the button.
void WindowInput::trackpad(Id on, const Input& in) {
    const auto shown = shown_on(on);
    const auto at = shown ? pixel(on, *shown, in.at) : std::nullopt;
    const Holder by{in.source, in.kind, on.v};
    auto found = held_.find(by);
    const bool down = in.phase == Phase::Down;
    if (down && at && takes_control(in.source, shown->program)) {
        if (found == held_.end()) found = held_.emplace(by, Held{on, shown->program, false, display::PointerButton{}}).first;
        put_down(found->second, in);
    }
    if (found == held_.end()) return;
    Held& held = found->second;
    Trackpad& t = held.trackpad;
    const auto finger = t.fingers.find(in.pointer);
    if (finger == t.fingers.end()) return;
    std::get<display::PointerButton>(held.last).time_ms = time_ms(in);
    t.moved |= std::hypot(in.screen.x - finger->second.x, in.screen.y - finger->second.y) >= input::RouterSettings{}.slop;
    if (at) move_pointer(held, in, *shown, *at);
    if (down && t.most == 1 && t.tapped_ns && in.time_ns - *t.tapped_ns < kTapNs) press(held, BTN_LEFT);
    if (in.phase != Phase::Up && in.phase != Phase::Cancel) return;
    t.fingers.erase(finger);
    if (t.fingers.empty()) all_lifted(held, in);
}

void WindowInput::put_down(Held& held, const Input& in) {
    Trackpad& t = held.trackpad;
    if (t.fingers.empty()) {
        t.most = 0;
        t.since_ns = in.time_ns;
        t.moved = false;
    }
    t.fingers[in.pointer] = in.screen;
    t.most = std::max(t.most, t.fingers.size());
    held.wired = wired(held.on);
}

void WindowInput::all_lifted(Held& held, const Input& in) {
    Trackpad& t = held.trackpad;
    const bool tapped = in.phase == Phase::Up && !t.moved && in.time_ns - t.since_ns < kTapNs;
    // A scroll of no distance ends it.
    if (t.most > 1) scroll(held, {});
    if (tapped && t.most <= 2 && !std::get<display::PointerButton>(held.last).pressed) press(held, t.most == 1 ? BTN_LEFT : BTN_RIGHT);
    lift(held);
    t.tapped_ns = tapped && t.most == 1 ? std::optional(in.time_ns) : std::nullopt;
}

void WindowInput::move_pointer(Held& held, const Input& in, const Shown& shown, Vec2d at) {
    const auto before = pixel(held.on, shown, {in.at.x - in.delta.x, in.at.y - in.delta.y});
    if (!before) return;
    const Vec2d way{at.x - before->x, at.y - before->y};
    const bool stays = way.x == 0 && way.y == 0;
    if (held.trackpad.most > 1) {
        if (!stays) scroll(held, way);
    } else if (windows_.pointer && windows_.pointer(held.program).state.constraint == display::Constraint::Locked) {
        display::PointerRelative moved;
        moved.time_us = in.time_ns / kNanosPerMicro;
        moved.dx = moved.dx_raw = way.x;
        moved.dy = moved.dy_raw = way.y;
        if (!stays) send_message(held.program, moved);
    } else {
        display::PointerMotion to;
        to.time_ms = time_ms(in);
        to.x = at.x;
        to.y = at.y;
        send_message(held.program, to);
    }
}

// What is under the fingers goes along with their mean way.
void WindowInput::scroll(Held& held, Vec2d way) {
    const double fingers = double(std::max<size_t>(held.trackpad.fingers.size(), 1));
    display::PointerAxis axis;
    axis.time_ms = std::get<display::PointerButton>(held.last).time_ms;
    axis.source = display::AxisSource::Finger;
    axis.dx = -way.x / fingers;
    axis.dy = -way.y / fingers;
    send_message(held.program, axis);
}

void WindowInput::press(Held& trackpad, uint32_t button) {
    auto& b = std::get<display::PointerButton>(trackpad.last);
    b.button = button;
    b.pressed = 1;
    send_message(trackpad.program, b);
}

// Who controls a program goes onto every entity that shows it, and what it has said of its pointer onto those in trackpad mode, whenever it differs.
void WindowInput::tell_windows() {
    std::set<Id> windows;
    if (!displays_.empty()) w_.query<const StreamSink>().each([&](Id on, const StreamSink&) { windows.insert(on); });
    w_.query<const WindowCursor>().each([&](Id on, const WindowCursor&) { windows.insert(on); });
    w_.query<const ControlledBy>().each([&](Id on, const ControlledBy&) { windows.insert(on); });
    for (const Id on : windows) {
        if (w_.has<DaVinciProcess>(on)) continue;
        const auto shown = shown_on(on);
        const ControlledBy* by = shown ? w_.get<ControlledBy>(shown->program) : nullptr;
        tell(on, by ? std::optional(*by) : std::nullopt);
        tell(on, cursor_on(on));
    }
}

template <class T> void WindowInput::tell(Id on, const std::optional<T>& now) {
    const T* had = w_.get<T>(on);
    if (now ? had && std::memcmp(had, &*now, sizeof(T)) == 0 : !had) return;
    if (now) w_.set(on, *now);
    else w_.remove<T>(on);
}

std::optional<WindowCursor> WindowInput::cursor_on(Id on) {
    const auto shown = windows_.pointer && is_trackpad(w_, on) ? shown_on(on) : std::nullopt;
    const auto first = shown && shown->stream ? windows_.part(shown->stream, {0, 0}) : std::nullopt;
    const auto second = first ? windows_.part(shown->stream, {1, 1}) : std::nullopt;
    if (!second) return std::nullopt;
    Display& d = displays_.at(shown->program);
    const PointerNews said = windows_.pointer(shown->program);
    WindowCursor out;
    out.moves = said.moves;
    out.locked = said.state.constraint == display::Constraint::Locked;
    // A pixel of the display in the window's own units, and where its first one is.
    const Vec2 pixel{1 / ((second->x - first->x) * float(d.size.width)), 1 / ((second->y - first->y) * float(d.size.height))};
    const Vec2 corner{-first->x / (second->x - first->x), -first->y / (second->y - first->y)};
    out.moved_to = {corner.x + float(said.state.x) * pixel.x, corner.y + float(said.state.y) * pixel.y};
    if (!said.cursor || said.cursor->cursor.kind != display::CursorKind::Image) return out;
    if (d.cursor != said.cursor || !w_.payloads().held(d.picture, w_.step_number())) {
        const std::vector<uint8_t> file = file_of(*said.cursor);
        d.cursor = said.cursor;
        d.picture = file.empty() ? Hash128{} : w_.payloads().put(file.data(), file.size(), w_.step_number());
    }
    const display::Cursor& c = d.cursor->cursor;
    out.picture = d.picture;
    out.width = c.width;
    out.height = c.height;
    out.pixel = {pixel.x / float(c.scale), pixel.y / float(c.scale)};
    out.hot_spot = {float(c.hotspot_x) * out.pixel.x, float(c.hotspot_y) * out.pixel.y};
    return out;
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
    if (in.phase == Phase::Down ? !takes_control(in.source, shown->program) : !controls(in.source, shown->program)) return;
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

// Whether what is held down there still is: its entity shows the same program, to a finger or the Pencil its picture, and is a trackpad if its fingers were on one; the program hears its iPad; its source is there, and over its wire the iPad can still say when it ends.
bool WindowInput::stands(Id source, const Held& held) const {
    const auto shown = shown_on(held.on);
    if (!shown || shown->program != held.program || (source && !w_.alive(source))) return false;
    if (!std::holds_alternative<display::Key>(held.last) && !pixel(held.on, *shown, {})) return false;
    if (std::holds_alternative<display::PointerButton>(held.last) && !is_trackpad(w_, held.on)) return false;
    if (!controls(source, held.program)) return false;
    if (!source || machines::in_own_tree(w_, source)) return true;
    const Id end = machines::end_to(w_, kMainMachine, machines::machine_of(w_, source));
    const auto* link = end ? w_.get<ConnectionState>(end) : nullptr;
    return link && link->status == ConnectionStatus::Up && (!held.wired || wired(held.on));
}

void WindowInput::lift(Held& held) {
    if (held.trackpad.most > 1 && !held.trackpad.fingers.empty()) scroll(held, {});
    std::visit([&](auto& last) {
        if (let_go(last)) send_message(held.program, last);
    }, held.last);
}

void WindowInput::send(Id program, std::span<const char> packet) {
    const auto at = displays_.find(program);
    if (at == displays_.end()) return;
    Display& to = at->second;
    if (!to.waiting.empty() || !went(to.channel.get(), packet)) to.waiting.emplace_back(packet.begin(), packet.end());
}

} // namespace dv::process
