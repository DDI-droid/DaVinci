#pragma once
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "davinci/packs.hpp"
#include "davinci/payloads.hpp"
#include "davinci/sync.hpp"

// The board on disk: periodic snapshots plus a per-step journal, which is also the history agents read.
namespace dv::save {

// Elements carrying this are not saved, such as scratch data and presence.
struct NotSaved {};

struct Config {
    // Steps between snapshots; each starts a new journal.
    uint64_t snapshot_every = 36000;
    // Snapshots kept besides the newest; older history and payloads only it refers to are deleted.
    uint32_t keep_snapshots = 4;
    // Steps between forced writes to the disk (fsync); 0 leaves it to the OS.
    uint64_t sync_every = 60;
    // A journal this large is closed with a snapshot sooner than snapshot_every; 0 never.
    uint64_t snapshot_bytes = uint64_t(256) << 20;
    // Steps between saves of a node-changed component's values, by name; a clean stop saves what is held.
    std::unordered_map<std::string, uint64_t> save_every;
    // How payloads are packed on disk.
    PackConfig packs;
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
    std::vector<std::pair<uint16_t, uint64_t>> counters;
    uint32_t next_device = 0;
    std::vector<OpEntry> ops;
    std::vector<SetEntry> sets;
};

// What a journal had when it was read.
struct JournalRead {
    // The file's bytes, and those up to the end of its last whole record.
    size_t size = 0, whole = 0;
    // Its first record's step, and the last one reached from there without a gap; 0 with no record.
    uint64_t first = 0, through = 0;
    // How far the payloads' pack was durable, by its last record that says so.
    std::optional<Durable> mark;
};
// By the step each starts at. A Saver given those that loading read reads one again only if it has changed since.
using Journals = std::map<uint64_t, JournalRead>;

class Saver {
public:
    // Saves w into dir from now on; the step builds records, two threads do the disk work. One Saver per board folder.
    Saver(World& w, std::string dir, uint64_t board_id, Config config = {}, Journals read = {});
    ~Saver();
    Saver(const Saver&) = delete;
    Saver& operator=(const Saver&) = delete;
    // Returns once everything handed over so far is on disk and no snapshot is being built.
    void flush();
    const std::string& dir() const { return dir_; }
    // False once a disk error stopped saving, or another writer holds the folder; reported through the world.
    bool saving() const;

private:
    struct Disk;
    void open_history(const Journals& read);
    void continue_history(bool crashed, bool damaged, Journals journals);
    // A component value the save rate holds back, by element and type.
    struct HeldKey {
        Id id;
        TypeId type;
        bool operator==(const HeldKey& o) const { return id.v == o.id.v && type == o.type; }
    };
    struct HeldKeyHash {
        size_t operator()(const HeldKey& k) const { return std::hash<uint64_t>()(k.id.v ^ (uint64_t(k.type) << 48)); }
    };
    struct Held {
        Author author;
        uint64_t since, changed;
    };

    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void record(uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool last, std::span<const Hash128> histories = {});
    uint64_t interval_of(TypeId t);
    bool hold(const Change& c, uint64_t label, bool first);
    void release_held(uint64_t label, bool all, const std::function<void(Id, TypeId, Author)>& write_set);
    void store_payload(Hash128 h);
    void write_again(const std::vector<Hash128>& hashes, const char* why);
    void report_lost(Hash128 h, const char* why);
    void extension_base(Hash128 h, const PayloadBytes& data, Hash128& base, size_t& base_len);
    void take_disk_news();
    bool saved_element(Id id) const;
    void bind_types();

    World& w_;
    std::string dir_;
    uint64_t board_;
    Config cfg_;
    uint64_t journal_step_ = 0, last_sync_ = 0;
    // Bytes of records handed to the open journal, for snapshot_bytes.
    uint64_t journal_bytes_ = 0;
    size_t types_written_ = 0;
    uint64_t revision_written_ = 0;
    std::vector<uint64_t> saved_next_;
    sync::IdSet unsaved_;
    TypeId t_notsaved_ = kNoType;
    // Payloads in a pack or queued for one, and those named before they arrived.
    SteadySet<Hash128, Hash128Hash> stored_, awaited_;
    // Each type's save_every, found by name as types appear; and the values waiting for it.
    std::vector<uint64_t> every_;
    std::unordered_map<HeldKey, Held, HeldKeyHash> held_;
    std::unique_ptr<Disk> disk_;
};

struct Loaded {
    std::unique_ptr<World> world;
    uint64_t board_id = 0;
    uint64_t step = 0;
    // Why there is no world.
    std::string error;
    // Why the world stops short of what was saved, such as a gap in the history.
    std::string warning;
    // Those it read, for the Saver that goes on from here.
    Journals journals;
};

// Rebuilds the board saved in dir; no world if there is none or it cannot be read (see error).
Loaded load(const std::string& dir, size_t reserve = World::kDefaultReserve);
// The same, into the world make_world builds, such as one on a shared arena.
Loaded load(const std::string& dir, const std::function<std::unique_ptr<World>()>& make_world);

// Calls f(record) for each step saved in dir from `from` to `to`, oldest first.
void history(const std::string& dir, uint64_t from, uint64_t to, const std::function<void(const Record&)>& f);

// Reads payloads from the board's packs, which stay open while it lives; reading never changes them.
std::function<bool(Hash128, std::vector<std::byte>&)> payload_reader(const std::string& dir);

} // namespace dv::save

DV_TAG(dv::save::NotSaved)
DV_SPARSE(dv::save::NotSaved)
