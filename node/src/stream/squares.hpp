#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// What the iPad has of each square of a surface, and which way a change goes to it.
namespace dv::stream {

// When a picture goes as video and when exactly, in numbers code can change.
struct SwitchRule {
    // A square that changes again within this many steps keeps changing; after as many without a change it is still.
    uint32_t still_steps = 6;
    // Those that change only once go as video too when they are more than this.
    uint32_t few_squares = 32;
};

class Squares {
public:
    // A new surface: the iPad has none of its squares.
    void reset(uint32_t count);
    // The iPad has nothing any more, or not these.
    void lose();
    void lose(std::span<const uint32_t> squares);

    void changed(uint32_t square, uint64_t step, const SwitchRule& rule);
    void sent_exactly(uint32_t square);
    void sent_as_video(std::span<const uint32_t> squares);

    uint32_t count() const { return uint32_t(squares_.size()); }
    // Whether a change at this step would be one of many.
    bool keeps_changing(uint32_t square, uint64_t step, const SwitchRule& rule) const;
    // Whether it keeps changing until now, so its changes go as video.
    bool moves(uint32_t square, uint64_t step, const SwitchRule& rule) const { return squares_[square].moves && keeps_changing(square, step, rule); }
    // Whether the iPad has not got it as it is now, not even as video.
    bool lacks(uint32_t square) const { return squares_[square].has < Has::Video; }
    // Whether any square kept changing until now; a new surface goes on where the last one was.
    bool moving(uint64_t step, const SwitchRule& rule) const { return moved_at_ && step - *moved_at_ <= rule.still_steps; }
    // The squares to bring as video at a step whose changes are told: those that keep changing, and the others only when they are many.
    std::vector<uint32_t> for_video(uint64_t step, const SwitchRule& rule) const;
    // The squares the iPad lacks.
    std::vector<uint32_t> owed() const;
    // The squares to send exactly at this step: first those owed, then those that went as video and are still now.
    std::vector<uint32_t> due(uint64_t step, const SwitchRule& rule) const;
    // Whether every square came at least once, so the surface can be shown.
    bool whole() const { return missing_ == 0; }
    // Whether the iPad lacks none as it is now, be it as video.
    bool current() const { return owed_ == 0; }
    // Whether the iPad has every square exactly, so nothing is left to send.
    bool exact() const { return inexact_ == 0; }

private:
    enum class Has : uint8_t { Nothing, Older, Video, Exact };
    struct Square {
        uint64_t changed = 0;
        Has has = Has::Nothing;
        // Whether it was drawn at all, and whether its last change came soon after the one before.
        bool drawn = false, moves = false;
    };
    void set(Square& s, Has has);

    std::vector<Square> squares_;
    std::optional<uint64_t> moved_at_;
    uint32_t missing_ = 0, owed_ = 0, inexact_ = 0;
};

} // namespace dv::stream
