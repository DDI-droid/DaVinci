#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "davinci/world.hpp"

// Trying something where nobody sees it: auto trial = fork(w, box); change, step and look at trial.world(); then trial.keep(w), or let it go.
namespace dv::trial {

// Something the trial changed that isn't any more what it was when the trial began.
struct Changed {
    Id id;
    // None: the entity itself, which is gone or, with the field "parent", stands somewhere else.
    std::string component;
    // None: the whole component, which came, went or has other fields in the trial than in the world.
    std::string field;
    bool operator==(const Changed&) const = default;
};

struct Result {
    bool done = false;
    // Why nothing was written: look at these again, and try again in a new trial.
    std::vector<Changed> changed;
    // The entities the trial made: their ids in it, and the ones they have now.
    std::vector<std::pair<Id, Id>> made;
    explicit operator bool() const { return done; }
};

// Throws the trial away when it goes. The world it was forked from outlives it.
class Trial {
public:
    Trial(Trial&&) noexcept;
    Trial& operator=(Trial&&) noexcept;
    ~Trial();

    // The same ids, types and parents. Of DaVinci's systems and observers none runs until code starts it by name, and each step() lasts as long as one of the board's.
    World& world();
    // Writes what the trial changed to w, all of it, or nothing if somebody changed any of that since the fork; on a copy, pull first and push after. Once for each trial.
    Result keep(World& w);

private:
    struct Private;
    explicit Trial(std::unique_ptr<Private> p);
    friend Trial fork(World& w, Id root);
    std::unique_ptr<Private> p_;
};

// A trial of everything in w, or of one entity and all under it, which then has no parent there; what a turn has only queued isn't in it yet. Payloads stay in w, where the trial finds them.
Trial fork(World& w, Id root = {});

} // namespace dv::trial
