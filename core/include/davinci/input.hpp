#pragma once
#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/world.hpp"

// Ordered input events travel separately from state, with the board step each event observed.
namespace dv::input {

// The category of input a source part produces.
enum class Source : uint8_t { Finger, Pencil, Trackpad, Keyboard, Gamepad };
constexpr uint8_t kSourceCount = 5;
constexpr uint8_t bit(Source s) { return uint8_t(1u << uint8_t(s)); }
constexpr uint8_t kAllSources = uint8_t((1u << kSourceCount) - 1);
constexpr uint8_t kPointerSources = bit(Source::Finger) | bit(Source::Pencil);

enum class Kind : uint8_t {
    Pointer,       // a contact or hover sample with a position
    Settle,        // the settled pressure and angles of an earlier sample sent with estimates
    Motion,        // relative pointer motion, summed when merged
    Scroll,        // scroll amounts, summed when merged
    Key,           // a key or gamepad button going down or up
    Axis,          // a gamepad axis's absolute value, merged to the latest
    Text,          // a chunk of typed or composed text
    PencilTap,      // Pencil double-tap, no position
    PencilSqueeze,  // Pencil squeeze, no position: Down, Move, Up
    NotDelivered,   // node-to-source notice that a target owner was away
};
constexpr uint8_t kKindCount = 10;

enum class Phase : uint8_t { Down, Move, Up, Cancel, Hover, HoverEnd };
constexpr uint8_t kPhaseCount = 6;

enum Flag : uint8_t {
    kPredicted = 1,   // a predicted sample: local preview only, never routed into apps or sent
    kEstimated = 2,   // pressure or angles are estimates; a Settle record with the same `of` follows
    kResolve = 4,     // the node finds the target: the content was not loaded, or the element is hit-tested there
    kComposing = 8,   // Text: composition in progress, replaced by the next chunk
    kPositioned = 16, // PencilTap and PencilSqueeze: the device reported the hover position, in at and screen
};
// Flags a record from another device may carry; a predicted sample never leaves its iPad.
constexpr uint8_t kPeerFlags = kEstimated | kResolve | kComposing | kPositioned;

constexpr size_t kTextBytes = 16;

// A contact or hover pointer, unique on its iPad for the life of the board.
using PointerId = uint64_t;

// One record carries its source, target, origin and order, time, and device-specific payload.
struct Input {
    uint64_t seq = 0;
    uint16_t origin_device = 0; // The device that first produced this record; the node is 0.
    uint64_t origin_seq = 0;   // The source record's sequence, independent of this stream's seq.
    uint64_t step = 0;
    uint64_t time_ns = 0;
    uint64_t of = 0;
    Id target;
    Vec2d at;
    Vec2 screen;
    Vec2 delta;
    float pressure = -1;
    float altitude = 0, azimuth = 0, roll = 0;
    PointerId pointer = 0;
    uint32_t code = 0;
    uint32_t mods = 0;
    Kind kind = Kind::Pointer;
    Id source; // The source part that made this input.
    Phase phase = Phase::Down;
    uint8_t flags = 0;
    uint8_t text_len = 0;
    char text[kTextBytes] = {};
    uint8_t pad[3] = {};
};

// A source-device notice that an input could not be delivered to its target owner.
struct InputNotDelivered {
    uint16_t origin_device = 0;
    uint16_t pad = 0;
    uint64_t origin_seq = 0;
    uint64_t step = 0;
    Id source, target;
};

// Whether the record has known kinds, phases and flags, a source, valid text length and finite values.
bool valid(const Input& in);
// Whether next, right behind prev and both unsent, may fold into prev: hover and axis to the latest, motion summed.
bool mergeable(const Input& prev, const Input& next);
void merge_into(Input& prev, const Input& next);

// One peer's outgoing records, kept until the receiver acknowledges them; the sync layer resends them.
class Stream {
public:
    // Numbers the record, or folds it into the newest unsent one; returns the number that holds it.
    uint64_t push(const Input& in);
    // Bytes of unacknowledged records currently held.
    size_t pending_bytes() const { return (kept_.size() - head_) * sizeof(Input); }
    // Like push(), but refuses a new record that would exceed max_bytes; a safe merge needs no extra slot.
    bool try_push(const Input& in, size_t max_bytes);
    // The records numbered above seq, in order, to send or to resend from the node's applied mark.
    std::span<const Input> after(uint64_t seq) const;
    // The oldest unacknowledged number and the newest; first() > last() while nothing is kept.
    uint64_t first() const { return next_ - (kept_.size() - head_); }
    uint64_t last() const { return next_ - 1; }
    // Records up to here went out and never change again.
    void sent(uint64_t upto) { sent_ = std::max(sent_, upto); }
    // Frees the records the node applied.
    void ack(uint64_t upto);
    // At Welcome: a fresh stream renumbers what it holds above the receiver's mark; otherwise it acks it.
    void welcomed(uint64_t applied);
    // A receiver that restarted forgot its mark, so retained records get new sequence numbers above it.
    void rebase(uint64_t applied);

private:
    std::vector<Input> kept_;
    size_t head_ = 0;
    uint64_t next_ = 1, sent_ = 0;
    bool welcomed_ = false;
};

// One peer's received records, kept across sessions: each number applies once, in order.
class Receiver {
public:
    // True once for each new number in order; a duplicate or a record past a gap is refused until it comes in order.
    bool accept(uint64_t seq, const Input& in);
    uint64_t applied() const { return applied_; }

private:
    uint64_t applied_ = 0;
};

// Records on the wire: each field only when it differs from its default.
void encode(Writer& w, std::span<const Input> records);
// Encodes the largest prefix whose bytes fit max_bytes, returning its record count.
size_t encode_prefix(Writer& w, std::span<const Input> records, size_t max_bytes);
// Appends the records, or nothing if the bytes are not a valid run: no NaN or infinity, known kinds and flags only.
bool decode(Reader& r, std::vector<Input>& out);

// The category stored on a source part, if it has one.
std::optional<Source> source_category(World& w, Id source_part);

// On the receiving device: raises the record as an Input event on its target; false if the target is gone.
bool deliver(World& w, const Input& in);

} // namespace dv::input

DV_FIELDS(dv::input::Input, seq, origin_device, origin_seq, step, time_ns, of, target, at, screen, delta, pressure, altitude, azimuth, roll, pointer,
          code, mods, kind, source, phase, flags, text_len, text, pad)
DV_LOCAL(dv::input::Input)
DV_FIELDS(dv::input::InputNotDelivered, origin_device, pad, origin_seq, step, source, target)
DV_LOCAL(dv::input::InputNotDelivered)
