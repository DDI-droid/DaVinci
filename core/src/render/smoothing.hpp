#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/sync.hpp"
#include "davinci/world.hpp"

// Draws what another machine moves on its way between the places it sent, so it moves evenly on a display that draws more often than that machine steps.
namespace dv::render {

class Smoothing {
public:
    // The most places on an entity's way: the one it left, and those of the steps it hasn't reached.
    static constexpr uint32_t kWay = 4;
    static constexpr uint32_t kNone = ~0u;

    // A place inside the parent, and when it is reached, in steps on the frames' clock.
    struct Due {
        Placement at;
        double time = 0;
    };
    // An entity on its way, or one under it, which is drawn anew with it.
    struct Moving {
        Id id;
        WorldPlacement drawn;
        // Its parent's index among the moving.
        uint32_t above = kNone;
        uint32_t count = 0;
        // Whether a place came since the last frame.
        bool came = false;
        std::array<Due, kWay> way;
    };

    // Follows the world by a system of this name.
    Smoothing(World& w, std::string system);
    ~Smoothing();
    Smoothing(const Smoothing&) = delete;
    Smoothing& operator=(const Smoothing&) = delete;

    // Brings all that moves to where it is at this time, in seconds of a steady clock.
    void show_at(double seconds);
    // What the last frame drew anew, parents first.
    std::span<const Moving> moving() const { return moving_; }
    bool moves(Id id) const { return index_.count(id.v) != 0; }
    // Where an entity is drawn; null without a place on the board.
    const WorldPlacement* drawn(Id id) const;
    // The board step that is drawn.
    uint64_t step() const;
    // The same with the part of the next step that has passed, also while nothing moves.
    double time() const { return time_; }

private:
    Moving* find(Id id);
    WorldPlacement place_of(Id id) const;
    void follow();
    void changed(Id id, Author author, bool new_parent);
    void keep_time();
    double due(Id id);
    void list_again();
    void list_under(Id top, std::span<const Moving> old, const std::unordered_map<uint64_t, uint32_t>& was);

    World& w_;
    const std::string system_;
    std::vector<Moving> moving_;
    std::unordered_map<uint64_t, uint32_t> index_;
    // When this frame is shown.
    double seconds_ = 0;
    // On the frames' clock, in the board's steps: this frame, and how far it is ahead of the board's steps.
    double now_ = 0, ahead_ = 0;
    // Whether the second is known yet.
    bool timed_ = false;
    // The newest board step a frame knew, whole or of a live value.
    uint64_t step_;
    // What time() gives.
    double time_;
    sync::ListCache lists_;
    // How many were on their way when they were last listed.
    size_t listed_ = 0;
    bool list_again_ = false;
};

} // namespace dv::render
