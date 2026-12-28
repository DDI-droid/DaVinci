#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/payloads.hpp"

// Payloads on disk: records appended to a few pack files and found by hash, never one file per payload.
namespace dv::save {

struct PackConfig {
    // A pack is sealed, with a sorted index of its records, once it holds this many bytes.
    size_t pack_bytes = size_t(32) << 20;
    // Extensions in a row before a payload is written whole.
    uint32_t max_chain = 32;
    // A sealed pack is rewritten once this share of its bytes is no longer kept.
    double rewrite_garbage = 0.5;
    // Bytes of sealed packs one collection reads at most.
    size_t rewrite_budget = size_t(256) << 20;
};

// How far the pack being written was durable; the journal keeps it, so open tells a torn tail from damage.
struct Durable {
    uint32_t pack = 0;
    uint64_t length = 0;
    bool operator==(const Durable&) const = default;
};

class Packs {
public:
    // The store for dir as it is on disk, one per directory in a process; reading it never changes a file.
    static std::shared_ptr<Packs> view(const std::string& dir);
    // The store readied for its one writer: cuts a torn tail past `named`; a pack damaged before it is set aside read-only.
    static std::shared_ptr<Packs> open(const std::string& dir, const PackConfig& cfg = {}, Durable named = {});
    ~Packs();
    Packs(const Packs&) = delete;
    Packs& operator=(const Packs&) = delete;

    bool has(Hash128 h);
    // The payload, its bases joined on and its hash checked.
    bool get(Hash128 h, std::vector<std::byte>& out);
    // The payload's first n bytes, unchecked; none of one that extends another.
    std::vector<std::byte> start_of(Hash128 h, uint32_t n);
    // Appends h (only its bytes past base_len when base is its prefix in this pack); buffered, durable after sync().
    bool append(Hash128 h, std::span<const std::byte> data, Hash128 base = {}, size_t base_len = 0);
    // Makes every appended record durable, then seals the pack being written once it is full.
    bool sync();
    // How far the pack being written is durable now.
    Durable durable();

    // Decides a rewrite's swap under the caller's lock: false keeps the old packs; true swaps and drops `dropped`.
    using Commit = std::function<bool(const std::vector<Hash128>& dropped, const std::function<void()>& swap)>;
    struct Collected {
        size_t rewritten = 0, deleted = 0, dropped = 0;
        // Why collection stopped: a failed write.
        int error = 0;
        // Kept payloads that read from no pack, and the packs set aside read-only for them.
        std::vector<Hash128> damaged;
        std::vector<uint32_t> set_aside;
    };
    // Rewrites the oldest packs past the garbage share into one, keeping what keep() names; a damaged pack is left out.
    Collected collect(const std::function<bool(Hash128)>& keep, const Commit& commit);

    size_t files();
    uint64_t bytes();
    // Sealed indexes searched so far; each pack's filter keeps this near one per payload found and none per miss.
    uint64_t searches();
    // What open found and repaired, such as a torn tail cut off.
    std::vector<std::string> notes;
    // Packs open set aside read-only for damage inside what the journal names.
    std::vector<uint32_t> set_aside;
    // Why the last write failed.
    int error = 0;

    struct Pack;
    struct Loc {
        uint64_t offset = 0;
        uint32_t len = 0;
        uint32_t depth = 0;
        Hash128 base;
    };

private:
    // What a stop left that only the writer removes.
    struct Leftovers {
        std::vector<std::string> temps;
        std::vector<uint32_t> stale_indexes, replaced, headless, unreadable;
    };
    explicit Packs(std::string dir);
    void read_dir();
    void read_unsealed(uint32_t id);
    bool begin_writing(const PackConfig& cfg, Durable named);
    void remove_leftovers();
    bool resume_unsealed(Durable named);
    bool resume(const std::shared_ptr<Pack>& found, uint64_t keep);
    bool set_aside_damaged(const std::shared_ptr<Pack>& found);
    bool hide_damaged(Pack& p, Hash128 h);
    bool cut_tail(Pack& p);
    void pack_loose();
    bool read_loose(Hash128 h, std::vector<std::byte>& out);
    std::string loose_path(Hash128 h) const;
    bool writable();
    bool start_pack();
    bool seal();
    void buffer_for(const std::shared_ptr<Pack>& p);
    bool write_buffered();
    bool read_record(const Pack& p, const Loc& loc, std::vector<std::byte>& out);
    uint32_t extension_depth(Hash128& base, size_t& base_len, size_t size);
    bool full_for(size_t record_bytes) const;
    bool find(Hash128 h, std::shared_ptr<Pack>& pack, Loc& loc);
    std::string path(uint32_t id, const char* ext) const;

    std::string dir_;
    PackConfig cfg_;
    std::mutex m_;
    std::vector<std::shared_ptr<Pack>> sealed_;
    std::shared_ptr<Pack> active_;
    // Grown under m_ a few buckets per append, so a lookup never waits for a whole rehash.
    SteadyMap<Hash128, Loc, Hash128Hash> active_index_;
    uint32_t next_id_ = 1;
    bool unsynced_ = false, new_file_ = false;
    Durable durable_;
    uint64_t searches_ = 0;
    // Records of the pack being written that are not in its file yet, from file offset buffer_at_; written in one go.
    std::mutex buffer_m_;
    std::vector<std::byte> buffer_;
    uint64_t buffer_at_ = 0;
    const Pack* buffer_pack_ = nullptr;
    std::mutex begin_m_;
    std::atomic<bool> writing_{false};
    Leftovers left_;
    std::unordered_set<Hash128, Hash128Hash> loose_;
};

} // namespace dv::save
