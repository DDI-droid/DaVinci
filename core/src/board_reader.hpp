#pragma once
#include <atomic>
#include <string>
#include <vector>

#include "copy_block.hpp"

namespace dv {

// Reads memory that a step may be writing meanwhile, which the caller finds out afterwards.
void read_shared(const void* from, void* to, size_t n);

// Reads a board's store from another thread or process, in the pause between two steps. A read is false once a step began.
class BoardReader {
public:
    BoardReader(const Store* board, const StepList* steps) : board_(board), steps_(steps) {}

    // Begins to read in this pause; false while a step runs. What was found in an earlier pause isn't used again.
    bool open();
    // The same for payload() alone.
    bool open_payloads();
    // Whether everything read since open() is from this pause.
    bool lasts() const;
    bool read(const void* from, void* to, size_t n) const;
    template <class T> bool read(const T* from, T& to) const { return read(from, &to, sizeof(T)); }

    uint32_t tables() const { return uint32_t(s_.tables.n); }
    uint32_t types() const { return uint32_t(s_.types.n); }
    uint32_t pools() const { return uint32_t(pools_.size()); }
    TypeId pool_type(uint32_t pool) const { return pools_[pool].type; }

    // A table as it is now, with the types of its components.
    struct TableView {
        uint64_t turn = 0;
        Table table;
        std::vector<TypeId> types;
    };
    bool table(uint32_t index, const TableView*& out);
    bool type(TypeId t, TypeDesc& out) const;

    // Where an entity is, which is nowhere when it isn't alive.
    struct Place {
        uint32_t place = 0, slot = 0;
        // Filled in by stand().
        uint32_t table = 0;
        Id parent;
        explicit operator bool() const { return place; }
        bool sparse() const { return place & kSparseMask; }
    };
    bool find(Id id, Place& out);
    // Its table and its parent, for one that is alive.
    bool stand(Place& out) const;
    // Appends the value to `to`, if the entity has one.
    bool value(const Place& at, TypeId t, bool& has, std::vector<std::byte>& to) const;
    // Where a payload's bytes stand and how many they are, null when the board has none.
    bool payload(Hash128 h, const std::byte*& at, size_t& size) const;

private:
    bool find_run(Id id);
    bool text(const Str& s, std::string& out) const;

    const Store* board_;
    const StepList* steps_;
    uint64_t turn_ = 1;
    // The store's own numbers and pointers in this pause.
    Store s_;
    std::vector<TypeMeta> metas_;
    std::vector<Pool*> pool_at_;
    std::vector<Pool> pools_;
    std::vector<TableView> tables_;
    // The run of ids looked up last.
    uint64_t run_first_ = 0;
    IdEntry run_{};
};

} // namespace dv
