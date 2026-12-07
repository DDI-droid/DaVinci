#pragma once
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>

#include "davinci/payloads.hpp"
#include "davinci/sync.hpp"

// The board on disk: periodic snapshots plus a per-step journal, which is also the history agents read.
namespace dv::save {

// Elements carrying this are not saved (scratch data); Transient elements are never saved either.
struct NotSaved {};

struct Config {
    // Steps between snapshots; each starts a new journal.
    uint64_t snapshot_every = 36000;
    // Snapshots and their journals kept besides the newest; older history is deleted.
    uint32_t keep_snapshots = 4;
    // Steps between forced writes to the disk (fsync); 0 leaves it to the OS.
    uint64_t sync_every = 60;
};

// One step's entry in the history.
struct Record {
    uint64_t step = 0;
    struct OpEntry {
        Op op;
        Id id, other;
        TypeId type;
        Author author;
        std::vector<TypeId> types;
    };
    struct SetEntry {
        Id id;
        TypeId type;
        Author author;
        std::vector<std::byte> value;
    };
    std::vector<TypeDesc> types;
    std::vector<TypeId> type_ids;
    std::vector<OpEntry> ops;
    std::vector<SetEntry> sets;
};

class Saver {
public:
    // Saves w into dir from now on: installs a publish hook and writes a first snapshot.
    Saver(World& w, std::string dir, uint64_t board_id, Config config = {}, Payloads* payloads = nullptr);
    ~Saver();
    Saver(const Saver&) = delete;
    Saver& operator=(const Saver&) = delete;
    void snapshot_now();
    void flush();
    const std::string& dir() const { return dir_; }

private:
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void open_journal(uint64_t step);
    void store_payloads(Id id, TypeId t);
    bool saved_element(Id id) const;

    World& w_;
    std::string dir_;
    uint64_t board_;
    Config cfg_;
    Payloads* payloads_;
    int journal_ = -1;
    uint64_t journal_step_ = 0, last_sync_ = 0;
    size_t types_written_ = 0;
    sync::IdSet unsaved_;
    TypeId t_transient_ = kNoType, t_notsaved_ = kNoType;
    std::unordered_set<Hash128, Hash128Hash> stored_;
    uint64_t hook_ = 0;
};

struct Loaded {
    std::unique_ptr<World> world;
    uint64_t board_id = 0;
    uint64_t step = 0;
};

// Rebuilds the board saved in dir; returns no world if there is none.
Loaded load(const std::string& dir, size_t reserve = World::kDefaultReserve);

// Calls f(record) for each step saved in dir from `from` to `to`, oldest first.
void history(const std::string& dir, uint64_t from, uint64_t to, const std::function<void(const Record&)>& f);

// Reads payload files for hashes the store does not hold.
bool load_payload(const std::string& dir, Hash128 h, std::vector<std::byte>& out);

} // namespace dv::save

DV_TAG(dv::save::NotSaved)
DV_SPARSE(dv::save::NotSaved)
