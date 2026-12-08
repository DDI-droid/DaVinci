#pragma once
#include <algorithm>
#include <span>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/world.hpp"

// The input stream: an iPad's input records in order, never dropped, each with the board step that was on screen.
namespace dv::input {

// What made an input; elements accept a set of these.
enum class Source : uint8_t { Finger, Pencil, Mouse, Trackpad, Keyboard, Gamepad };
constexpr uint8_t kSourceCount = 6;
constexpr uint8_t bit(Source s) { return uint8_t(1u << uint8_t(s)); }
constexpr uint8_t kAllSources = uint8_t((1u << kSourceCount) - 1);
constexpr uint8_t kPointerSources = bit(Source::Finger) | bit(Source::Pencil) | bit(Source::Mouse) | bit(Source::Trackpad);

enum class Kind : uint8_t {
    Pointer,       // a contact or hover sample with a position
    Settle,        // the settled pressure and angles of an earlier sample sent with estimates
    Motion,        // relative pointer motion, summed when merged
    Scroll,        // scroll amounts, summed when merged
    Key,           // a key or gamepad button going down or up
    Axis,          // a gamepad axis's absolute value, merged to the latest
    Text,          // a chunk of typed or composed text
    PencilTap,     // Pencil double-tap, no position
    PencilSqueeze, // Pencil squeeze, no position: Down, Move, Up
};
constexpr uint8_t kKindCount = 9;

enum class Phase : uint8_t { Down, Move, Up, Cancel, Hover, HoverEnd };
constexpr uint8_t kPhaseCount = 6;

enum Flag : uint8_t {
    kPredicted = 1,  // a predicted sample: local preview only, never routed into apps or sent
    kEstimated = 2,  // pressure or angles are estimates; a Settle record names this one later
    kPrimary = 4,    // the first pointer of its source that is down
    kResolve = 8,    // the node finds the target: the content was not loaded, or the element is hit-tested there
    kComposing = 16, // Text: composition in progress, replaced by the next chunk
    kPositioned = 32, // PencilTap and PencilSqueeze: the device reported the hover position, in at and screen
};

constexpr size_t kTextBytes = 16;

// One record: `at` on the board, `screen` in points, `delta` summed motion, `of` the estimation key a Settle shares.
struct Input {
    uint64_t seq = 0;
    uint64_t step = 0;
    uint64_t time_ns = 0;
    uint64_t of = 0;
    Id target;
    Vec2d at;
    Vec2 screen;
    Vec2 delta;
    float pressure = -1;
    float altitude = 0, azimuth = 0, roll = 0;
    uint32_t pointer = 0;
    uint32_t code = 0;
    uint32_t mods = 0;
    Kind kind = Kind::Pointer;
    Source source = Source::Finger;
    Phase phase = Phase::Down;
    uint8_t flags = 0;
    uint8_t text_len = 0;
    char text[kTextBytes] = {};
    uint8_t pad[7] = {};
};

// Whether next, queued right behind prev and both unsent, may fold into prev: latest absolute value, or summed motion.
bool mergeable(const Input& prev, const Input& next);
void merge_into(Input& prev, const Input& next);

// The outgoing stream of one iPad: numbered in order; the sender delivers it reliably and in order.
class Stream {
public:
    // Numbers the record and queues it; returns the number of the record that holds it.
    uint64_t push(const Input& in);
    // The unsent records, oldest first, handed to the sender.
    std::vector<Input> take();
    uint64_t last() const { return next_ - 1; }
    // After a reconnect, numbering continues past what the receiver applied.
    void resume(uint64_t applied) { next_ = std::max(next_, applied + 1); }

private:
    std::vector<Input> queue_;
    uint64_t next_ = 1;
};

// One iPad's stream on the receiving side: each record applies once, in order.
class Receiver {
public:
    // True for a record not applied yet; repeats are skipped.
    bool accept(const Input& in);
    uint64_t applied() const { return applied_; }

private:
    uint64_t applied_ = 0;
};

// Records on the wire: each field only when it differs from its default.
void encode(Writer& w, std::span<const Input> records);
// False if the bytes are not a valid run of records.
bool decode(Reader& r, std::vector<Input>& out);

// On the receiving device: raises the record as an Input event on its target; false if the target is gone.
bool deliver(World& w, const Input& in);

} // namespace dv::input

DV_FIELDS(dv::input::Input, seq, step, time_ns, of, target, at, screen, delta, pressure, altitude, azimuth, roll, pointer, code, mods,
          kind, source, phase, flags, text_len, text, pad)
DV_LOCAL(dv::input::Input)
