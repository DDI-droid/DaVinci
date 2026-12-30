#include "davinci/lib/video_file.hpp"

namespace dv::video {

std::optional<File> read(std::span<const std::byte>, std::string&) { return {}; }

size_t File::shown_at(double) const { return 0; }

size_t File::start_for(size_t) const { return 0; }

} // namespace dv::video
