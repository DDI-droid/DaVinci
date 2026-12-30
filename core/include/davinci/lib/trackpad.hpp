#pragma once
#include "davinci/lib/routing.hpp"

// A program's window as a trackpad: a finger anywhere on it moves the program's cursor, which only this iPad has and draws.
namespace dv::input {

// The cursor of a program's window, on an entity of its own that stands in no machine's tree, so nothing of it leaves this iPad.
struct CursorPlace {
    Id window;
    // Where it is, in the window's own units.
    Vec2 at;
    // How far the newest sample's finger went on the board, times the window's speed.
    Vec2 moved;
    // How many of the program's own moves it has followed.
    uint32_t moves = 0;
    // 1 for the window that this iPad touched last, whose cursor alone is drawn.
    uint32_t shown = 0;
};

void register_trackpad(World& w);
// The recognizer that moves the cursor, and "dv.cursor", which draws it.
void install_trackpad(Router& router);
// What a finger's sample says on its way to a trackpad window: in `at` where the cursor is, and in `delta` how far the finger went.
Input on_trackpad(World& w, Id window, Input in);

} // namespace dv::input

DV_FIELDS(dv::input::CursorPlace, window, at, moved, moves, shown)
DV_LOCAL(dv::input::CursorPlace)
