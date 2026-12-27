#include "nvenc.hpp"

namespace dv::stream {

std::unique_ptr<Encoders> open_nvenc(const std::array<uint8_t, 16>&, std::string* why) {
    *why = "not built yet";
    return nullptr;
}

} // namespace dv::stream
