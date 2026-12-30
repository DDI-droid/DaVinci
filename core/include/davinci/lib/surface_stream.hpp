#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "davinci/world.hpp"

// A picture drawn on a node, as the records of an Ordered stream to an iPad; both machines write and read them with this. An iPad that falls behind loses some, and goes on where the picture begins again.
namespace dv {

// On an entity a node draws, set by code: how its picture is sent. An entity without one has these values.
struct PictureStream {
    // What moves in it goes as video, for as long as the node has an encoder free; otherwise it goes as exact squares.
    bool encoder = false;
    // It is drawn and sent also while no iPad's view shows it.
    bool unseen = false;
    // A square that changes again within this many steps keeps changing, after as many it is still; none count while a change waits to be drawn.
    uint16_t still_steps = 6;
    // Those that change only once go as video too when they are more than this; fewer go exactly, beside whatever moves.
    uint32_t few_squares = 32;
    // The most pictures a second while no encoder takes them.
    float exact_rate = 10;
    // The video's bits a second; 0 chooses them by its size.
    uint32_t bits_per_second = 0;
    // The most pictures a second of the video; 0 is one with each step, or for a program's window as many as the iPad shows. What dv.render draws has no more than a step's, while a program's frames come by themselves and may have more.
    float video_rate = 0;
    // The most pixels along a side of it while something moves in it, which the iPad scales up; 0 is as many as the view shows. A program's picture has its display's size, whatever this says.
    uint32_t video_side = 0;
};

// How an iPad decodes a stream's pictures, beside StreamState on the entity that shows them; written by that iPad, twice a second at most, for the code that decides how they are sent.
struct PictureState {
    // Milliseconds from a video picture's record to its pixels, on average since this was last written; 0 when none came.
    float video_ms = 0;
    float pictures_per_second = 0;
    // The videos that iPad decodes now, of all its streams and of the board's own.
    uint32_t videos = 0;
    // Whether its hardware decodes HEVC, and HEVC with an alpha layer.
    uint8_t hevc = 0, hevc_alpha = 0;
    // It could not decode the last video picture that came, so exact squares are the way to it.
    uint8_t failed = 0;
    uint8_t pad = 0;
};

namespace surface {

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
    // The part of the entity it shows, y down: from the entity's position on the board, divided by its scale.
    Vec2 min, max;
    // The entity's rotation on the board, which is in the picture already: a reader adds only how it has turned since.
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
    // All of this step's picture has come, so it is shown now, or else once a record of a later step comes; sharper squares may follow, each last too.
    bool last = false;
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

// What a follower draws into, in memory or on a GPU: the picture that is shown, and the next one.
class Picture {
public:
    virtual ~Picture() = default;
    // The next picture is of this surface, and nothing of it is drawn yet.
    virtual void begin(const Surface& s) = 0;
    // Draws squares over the next picture; false if that failed, and then only a new beginning helps.
    virtual bool draw(const Surface& s, std::span<const Square> squares) = 0;
    virtual bool draw(const Surface& s, const Video& video) = 0;
    // Shows the next picture as it is now, and the one after it starts with the same pixels; false if that failed, like a draw.
    virtual bool show(const Head& head) = 0;
};

// Follows a stream's records in the order they come, and shows each step's picture once all of it has come.
class Follower {
public:
    explicit Follower(Picture& picture) : picture_(picture) {}
    // False when it lost its way: it leaves out all before the next beginning, which has to be asked for, and what it showed last stays.
    bool take(std::span<const std::byte> bytes);

private:
    bool draw(const Record& r);
    bool show();

    Picture& picture_;
    Place place_;
    // The last record's, and whether something is drawn since the last picture that was shown.
    Head head_;
    bool drawn_ = false;
};

} // namespace surface
} // namespace dv

DV_FIELDS(dv::PictureStream, encoder, unseen, still_steps, few_squares, exact_rate, bits_per_second, video_rate, video_side)
DV_SPARSE(dv::PictureStream)
DV_FIELDS(dv::PictureState, video_ms, pictures_per_second, videos, hevc, hevc_alpha, failed, pad)
DV_SPARSE(dv::PictureState)
