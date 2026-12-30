#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/keeper.hpp"
#include "davinci/world.hpp"

namespace dv::process {

// The library's reader for programs' windows: an Input on the entity that shows one, or on the program itself, goes to the program's display in the step it is raised in.
class WindowInput {
public:
    WindowInput(World& w, Windows windows) : w_(w), windows_(std::move(windows)) {}

    // The display of a program that has just started, and that it has ended.
    void open(Id program, Fd channel);
    void close(Id program);
    // How large code wants its display.
    void resize(Id program, DisplaySize size);
    void take(Id on, const input::Input& in);
    // A machine is on a new connection: what it still held down is lifted, as the end of it may have gone with the last one.
    void arrived(const MachineArrived& machine);
    // Once a step: what the programs left waiting, sizes and rates that changed, and the end of what nothing holds down any more.
    void step();

private:
    struct Display {
        Fd channel;
        DisplaySize size;
        // What its compositor knows of its size and rate.
        display::Resize told;
        // What found no room, while the program reads nothing.
        std::deque<std::vector<char>> waiting;
        // The cursor of the program that an iPad's trackpad shows, and the payload with its picture.
        std::shared_ptr<const display::ReceivedCursor> cursor;
        Hash128 picture;
    };
    struct Shown {
        Id program;
        // None when the input is on the program itself.
        Id stream;
    };
    // A finger, the Pencil or a key of a source.
    struct Holder {
        Id source;
        input::Kind kind;
        uint64_t number = 0;
        auto operator<=>(const Holder&) const = default;
    };
    // The fingers of a source on a window in trackpad mode, from when the first of them came down.
    struct Trackpad {
        // Where on the screen each came down.
        std::map<uint64_t, Vec2> fingers;
        size_t most = 0;
        uint64_t since_ns = 0;
        // Whether one has gone further than a tap does.
        bool moved = false;
        // When the last tap of one finger ended.
        std::optional<uint64_t> tapped_ns;
    };
    // What it holds down, or the Pencil that is near, or a trackpad's button.
    struct Held {
        Id on, program;
        // Whether the entity had the wire that input from another machine comes over.
        bool wired = false;
        std::variant<display::Touch, display::Pen, display::Key, display::PointerButton> last;
        // The Pencil's contact, and whether a pressure of it has settled.
        uint64_t contact = 0;
        bool settled = false;
        Trackpad trackpad;
    };

    void finger(Id on, const input::Input& in);
    void trackpad(Id on, const input::Input& in);
    void put_down(Held& trackpad, const input::Input& in);
    void all_lifted(Held& trackpad, const input::Input& in);
    void move_pointer(Held& trackpad, const input::Input& in, const Shown& shown, Vec2d at);
    void scroll(Held& trackpad, Vec2d way);
    void press(Held& trackpad, uint32_t button);
    void pencil(Id on, const input::Input& in);
    void move_pencil(Held& pencil, const input::Input& in, Vec2d at);
    void press(Held& pencil, const input::Input& in);
    void key(Id on, const input::Input& in);
    void text(Id on, const input::Input& in);
    void tell_windows();
    template <class T> void tell(Id on, const std::optional<T>& now);
    std::optional<WindowCursor> cursor_on(Id on);
    Id iPad_of(Id source) const;
    bool controls(Id source, Id program) const;
    bool takes_control(Id source, Id program);
    bool holds_down(Id iPad, Id program) const;
    float rate(Id program) const;
    std::optional<Shown> shown_on(Id on) const;
    std::optional<Vec2d> pixel(Id on, const Shown& shown, Vec2d at) const;
    bool wired(Id on) const;
    bool stands(Id source, const Held& held) const;
    void lift(Held& held);
    template <class Ended> void lift_if(Ended ended);
    void send(Id program, std::span<const char> packet);
    template <class M> void send_message(Id program, const M& message) { send(program, {reinterpret_cast<const char*>(&message), sizeof(message)}); }

    World& w_;
    Windows windows_;
    std::map<Id, Display> displays_;
    std::map<Holder, Held> held_;
    int32_t touches_ = 0;
};

} // namespace dv::process
