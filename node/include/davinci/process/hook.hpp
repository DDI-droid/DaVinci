#pragma once
#include <optional>
#include <string>

#include "davinci/lib/vulkan_hook.hpp"
#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"

// The Vulkan hook: each presenting process opens its own connection over the shared channel and sends Frames.
namespace dv::process::hook {

// What accept says once no process of the program has the shared channel any more.
constexpr const char* kClosed = "the app closed the hook channel";

// App to node, on the shared channel only, with the process's end of its connection by SCM_RIGHTS.
struct Connect {
    display::Header header{display::Kind::Connect, sizeof(Connect)};
};

// Takes one waiting Connect from the shared channel, checked and non-blocking; nullopt when none.
std::optional<Fd> accept(int channel, std::string* error = nullptr);

} // namespace dv::process::hook
