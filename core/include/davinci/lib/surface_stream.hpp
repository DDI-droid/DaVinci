#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "davinci/base.hpp"

// A picture drawn on a node, as the records of the stream that takes it to an iPad: both machines write and read them with this.
namespace dv::surface {

// A picture goes in squares of this many pixels a side, numbered along the rows; those at the right and bottom edge are cut to it.
constexpr uint32_t kSquare = 64;
constexpr uint32_t kPixelBytes = 4;
constexpr uint32_t kMaxSide = 8192;

// The primaries of the pixels, whose transfer is sRGB's; a video says its own matrix and range, as HEVC does.
enum class Colours : uint8_t { DisplayP3 = 0, Srgb = 1 };

// What an entity's picture is drawn into: RGBA of 8 bits each, rows from the top, premultiplied in linear light and then sRGB-encoded, alpha linear.
struct Surface {
    // Counts up with each new size, part or meaning of the pixels; the one before stays on show until this one is whole.
    uint32_t number = 0;
    uint32_t width = 0, height = 0;
    // The part of the entity it shows, in the entity's own space once turned by `turn`, y down.
    Vec2 min, max;
    // The rotation that is in the picture already, so a reader adds only how the entity has turned since; none for a flat one.
    Quat turn;
    // Without it every pixel is opaque, and a video has no alpha layer.
    bool alpha = false;
    Colours colours = Colours::DisplayP3;
};

// A square's pixels in its surface.
struct Area {
    uint32_t x = 0, y = 0, width = 0, height = 0;
};

uint32_t square_count(uint32_t width, uint32_t height);
Area square_area(uint32_t width, uint32_t height, uint32_t index);

// Appends an area's exact pixels as QOI's chunks (qoiformat.org), or as they are where that is no shorter; `stride` is the bytes from row to row.
void pack(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height, std::vector<std::byte>& out);
// Writes them back; false if the bytes are not that many pixels.
bool unpack(std::span<const std::byte> packed, uint32_t width, uint32_t height, uint8_t* rgba, size_t stride);

// What every record says.
struct Head {
    // Nothing before this record is needed: a new reader starts here, with a new surface and a new decoder.
    bool begins = false;
    // Every square of the surface has come once this record is in, so it can be shown.
    bool whole = false;
    // The board step the pixels show.
    uint64_t step = 0;
    Surface surface;
};

// One square's exact pixels, as pack made them.
struct Square {
    uint32_t index = 0;
    std::span<const std::byte> packed;
};

// One picture of a video: HEVC with start codes, its parameter sets before each picture that needs no other.
struct Video {
    // Counts the stream's video pictures from 1.
    uint32_t number = 0;
    // The newest picture this one builds on; 0 when it needs none.
    uint32_t after = 0;
    // The squares that take their pixels from it, in order; the surface is its top left part, which may be smaller.
    std::vector<uint32_t> squares;
    std::span<const std::byte> hevc;
};

enum class Kind : uint8_t { Squares = 0, Video = 1 };

// A record as read; its spans point into the bytes it was read from.
struct Record {
    Kind kind = Kind::Squares;
    Head head;
    std::vector<Square> squares;
    Video video;
};

std::vector<std::byte> write_squares(const Head& head, std::span<const Square> squares);
std::vector<std::byte> write_video(const Head& head, const Video& video);
// Nothing if the bytes are not a whole record of a surface this size.
std::optional<Record> read(std::span<const std::byte> bytes);

// A reader's place in the stream: which records it can use, and when only a new beginning helps.
class Place {
public:
    // Whether the reader can apply this record, taken in the order they come; one it cannot is dropped.
    bool take(const Record& r);
    // Nothing usable comes until the stream begins again; at the start, and after a square's record or a decoder was lost.
    bool needs_beginning() const { return !begun_; }
    // The reader lost its pixels or its decoder.
    void lose() { begun_ = false; }

private:
    bool begun_ = false;
    uint32_t video_ = 0;
};

} // namespace dv::surface
