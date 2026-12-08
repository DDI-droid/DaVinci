#pragma once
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

class Packs {
public:
    // The store for dir: one per directory in a process, shared by its saver and its readers.
    static std::shared_ptr<Packs> open(const std::string& dir, const PackConfig& cfg = {});
    ~Packs();
    Packs(const Packs&) = delete;
    Packs& operator=(const Packs&) = delete;

    bool has(Hash128 h);
    // The payload, its bases joined on and its hash checked.
    bool get(Hash128 h, std::vector<std::byte>& out);
    // Appends h, as its bytes past base_len when base (a prefix of it) is in the pack being written. Durable after sync().
    bool append(Hash128 h, std::span<const std::byte> data, Hash128 base = {}, size_t base_len = 0);
    // Makes every appended record durable, then seals the pack being written once it is full.
    bool sync();

    // Decides a rewrite's swap under the caller's lock: false keeps the old packs; true swaps and drops `dropped`.
    using Commit = std::function<bool(const std::vector<Hash128>& dropped, const std::function<void()>& swap)>;
    struct Collected {
        size_t rewritten = 0, deleted = 0, dropped = 0;
    };
    // Rewrites the oldest sealed packs with enough garbage into one, keeping what keep() names; a kept extension whose base goes is written whole.
    Collected collect(const std::function<bool(Hash128)>& keep, const Commit& commit);

    size_t files();
    uint64_t bytes();
    // What open found and repaired, such as a torn tail cut off.
    std::vector<std::string> notes;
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
    Packs(std::string dir, const PackConfig& cfg);
    void load();
    bool resume_pack(uint32_t id);
    bool start_pack();
    bool seal();
    bool find(Hash128 h, std::shared_ptr<Pack>& pack, Loc& loc);
    std::string path(uint32_t id, const char* ext) const;

    std::string dir_;
    PackConfig cfg_;
    std::mutex m_;
    std::vector<std::shared_ptr<Pack>> sealed_;
    std::shared_ptr<Pack> active_;
    std::unordered_map<Hash128, Loc, Hash128Hash> active_index_;
    uint32_t next_id_ = 1;
    bool unsynced_ = false, new_file_ = false;
};

} // namespace dv::save
