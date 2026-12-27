#include "devices/evdev.hpp"

namespace dv::device {

std::optional<Evdev> Evdev::open(const std::string&, std::string&) { return std::nullopt; }

bool Evdev::read(std::vector<input::Input>&) { return false; }

void Evdev::let_go(std::vector<input::Input>&) {}

} // namespace dv::device
