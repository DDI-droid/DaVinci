#include "davinci/lib/trackpad.hpp"

#include "davinci/lib/process.hpp"

namespace dv::input {

void register_trackpad(World& w) {
    w.type<process::TouchMode>();
    w.component<process::WindowCursor>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w.component<CursorPlace>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
}

} // namespace dv::input
