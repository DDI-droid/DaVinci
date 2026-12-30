#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/steady.hpp"
#include "davinci/sync.hpp"
#include "davinci/world.hpp"

// Several iPads on one board: what is under one iPad's board entity is kept the same under the others' by dv.share, on the main node.
namespace dv::share {

// On an entity dv.share made, on the main node: the one it was copied from, which every copy of it names, and on a board whether it still lacks some of what the others have, so that a main node that starts again goes on with it.
struct Copy {
    Id of;
    bool filling = false;
};

// On an entity under an iPad's board: what is that iPad's own from now on, the listed components (board type numbers), or with none the entity and everything under it.
struct NotShared {
    Hash128 types;
};

// Keeps these components of an entity, and no others, that iPad's own, or with none named the entity and everything under it; deleting it then deletes it on that iPad only.
void keep_own(World& w, Id entity, std::span<const TypeId> types = {});

// The same entity in that machine's tree; null if it has none there.
Id in_tree(World& w, Id entity, Id machine);

// Where an event on this entity is raised on the main node: on the one it was copied from, as what observers change there reaches every copy, or on itself when either is one iPad's own.
Id raised_on(World& w, Id entity);

// The topmost of what is right on a board. It goes to an iPad with the board itself, as what is drawn there gets its place above what has come.
Id topmost(World& w, Id board);

// Giving an iPad what the others have is nobody's change, so what that iPad does meanwhile still counts.
extern const Author kFilling;

// Gives each iPad's tree what changed in the others'. With one iPad there is nothing to do.
class Share {
public:
    // An iPad that joins others gets so many entities a step.
    Share(World& w, size_t piece);

    // What dv.share does in its turn of each step: whatever changed since it last looked, as whoever changed it.
    void run();
    // The same after each iPad's changes arrived, while dv.share has its turns and there are several iPads.
    void keep_up();
    // Whether that iPad's board lacks some of what the others have, and dv.share still brings it.
    bool filling(Id machine) const;
    // The step an iPad has to have applied to know what dv.share last brought to a component from another one, 0 for nothing; kNoType is the entity's place.
    uint64_t brought(Id id, TypeId t) const;
    // Puts only the fields an iPad changed itself, which had applied less than that, onto what is there now; null is a component it removed. False if it changed none.
    bool merge(Id id, TypeId t, uint64_t applied, std::vector<std::byte>* value);

private:
    // One iPad's tree: what stands in it for each shared entity, by number.
    struct Tree {
        Id machine, board;
        std::vector<Id> at;
        // While it is being filled: what of the others' comes next, each before what is in it, and the originals of what the iPad has since kept for itself.
        std::deque<Id> fill;
        std::unordered_set<uint64_t> kept;
    };
    struct Spot {
        uint32_t number = 0;
        size_t tree = 0;
    };
    // An entity that is to be what another one is, whose change that is, and whether its iPad knew it before.
    struct Fresh {
        Id from, to;
        Author by;
        bool known = false;
    };
    // What an iPad had in a component until dv.share brought another iPad's change, and the step it knows that from.
    struct Past {
        uint64_t step = 0;
        bool had = false;
        std::vector<std::byte> value;
    };
    struct Part {
        uint64_t id = 0;
        TypeId type = kNoType;
        bool operator==(const Part&) const = default;
    };
    struct PartHash {
        size_t operator()(const Part& p) const { return size_t(steady_mix(p.id ^ uint64_t(p.type) << 40)); }
    };
    enum class Where : uint8_t { Outside, Own, Shared };

    void copy_changes(bool again, bool in_turn);
    bool shares(Id board) const;
    void drop_trees();
    void find_trees(bool again);
    void add_tree(Id board, bool fresh);
    void fill();
    void catch_up();
    void forget();

    void follow(std::span<const LoggedOp> ops, std::span<const Change> changes);
    bool place(Id id);
    bool move(Id id, const Author& by);
    void leave(Id id);
    void take_away(Id id);
    void spread(std::span<const LoggedOp> ops, std::span<const Change> changes);
    void level(const Fresh& f);
    void give(Id from, Id to, TypeId t, const Author& by, bool known);
    void name_own(const TypeInfo& type, size_t tree);
    void remember(Id id, TypeId t, const void* had);

    std::optional<Spot> spot_of(Id id) const;
    Where where_is(Id id, size_t& tree) const;
    bool own(Id id) const;
    bool own(Id id, TypeId t);
    std::vector<Id> under(Id top, bool with_own) const;
    uint32_t enter(size_t tree, Id id);
    void copy_into(size_t tree, Id id);
    Id bring(size_t tree, Id id);
    void clear(size_t tree, uint32_t number);
    void write_as(const Author& by);

    World& w_;
    Store& s_;
    size_t piece_;
    std::vector<Tree> trees_;
    // Each shared entity's number, also by the original its copies name, and each number's original.
    SteadyMap<uint64_t, uint32_t> numbers_;
    std::vector<Id> originals_;
    std::vector<uint32_t> free_;
    std::vector<Fresh> fresh_;
    // What was in a deleted entity in one tree and hadn't come to the one it was deleted in.
    std::deque<Id> rest_;
    std::unordered_map<Part, std::vector<Past>, PartHash> past_;
    std::deque<Part> oldest_;
    // How much it has read of the changes of which step, and the step it last had its turn in.
    size_t ops_read_ = 0, changes_read_ = 0;
    uint64_t read_step_ = 0, turn_ = 0;
    // What stays with the machine that made it, and a sink, whose stream is the same one in every tree.
    std::array<TypeId, 6> never_{};
    TypeId sink_ = kNoType;
    sync::ListCache lists_;
    std::vector<std::byte> value_;
};

} // namespace dv::share

DV_FIELDS(dv::share::Copy, of, filling)
DV_FIELDS(dv::share::NotShared, types)
DV_DELIVERY(dv::share::NotShared, ::dv::Delivery::Pushed, types)
DV_SPARSE(dv::share::NotShared)

namespace dv {
template <> struct ComponentTraits<share::Copy> {
    static constexpr Storage storage = Storage::Sparse;
    static constexpr uint32_t flags = kTypeNoSync | kTypeNoCopy;
};
} // namespace dv
