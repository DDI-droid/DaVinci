#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// What an MP4 or MOV file holds, as a decoder needs it. The pictures' bytes stay in the file.
namespace dv::video {

enum class Codec : uint8_t { H264, Hevc };

// One encoded picture. Each comes after those it builds on, so the order isn't that in which they are shown.
struct Picture {
    uint64_t at = 0;
    uint32_t bytes = 0;
    // It builds on no other.
    bool key = false;
    // Seconds into the video from which it is shown; one from before the start is there for others to build on.
    double from = 0;
};

struct File {
    Codec codec = Codec::H264;
    // The encoded pictures' pixels, and the quarter turns clockwise that put them upright.
    uint32_t width = 0, height = 0;
    uint32_t turns = 0;
    double duration = 0;
    // The codec's parameter sets, and how many bytes give the length before each unit of a picture.
    std::vector<std::vector<std::byte>> sets;
    uint32_t length_bytes = 0;
    std::vector<Picture> pictures;
    // The numbers of the pictures that are shown, at least one, in that order.
    std::vector<uint32_t> in_time;

    // Which of those is on show at that many seconds, and its picture.
    size_t place_at(double seconds) const;
    size_t shown_at(double seconds) const { return in_time[place_at(seconds)]; }
    // The key picture a new decoder begins with to come to this one.
    size_t start_for(size_t picture) const;
};

// Nothing for a file that can't be played whole; `problem` then goes on from "its file ".
std::optional<File> read(std::span<const std::byte> bytes, std::string& problem);

} // namespace dv::video
