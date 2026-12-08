#pragma once
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "davinci/sync_server.hpp"

namespace dv::sync {

// The iPad end: applies node steps at step begin; at publish sends one numbered write batch the node acknowledges.
class Client {
public:
    // The world takes the board's registry from the node; with storage, unsent changes and the session survive a relaunch.
    Client(World& w, uint64_t device_key, Timing timing = {}, std::string storage = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    // First connection, or a new one after the link dropped. Changes made while offline go out after joining.
    void connect(std::unique_ptr<Link> link);
    // Drops the connection; the iPad keeps working and its changes wait in the outbox.
    void disconnect();
    bool joined() const { return joined_; }
    bool online() const { return link_ && link_->up() && !closed_; }
    uint16_t device() const { return s_.device; }
    Id viewer() const { return viewer_; }
    uint64_t node_step() const { return applied_; }
    uint64_t run_id() const { return run_; }
    bool owns(Id id) const;
    // Asks the node for authority over id; the answer arrives as a result and, if granted, an Authority change.
    uint64_t take(Id id) { return w_.take(id); }
    std::optional<Status> result(uint64_t request) const;
    // Decides requests aimed at elements this iPad owns; the default applies them in arrival order.
    std::function<bool(World&, const RequestView&)> request_policy;
    // Asks the node for a payload, typically when an element that refers to it is about to be drawn.
    void want(Hash128 h);
    // Capability flags this device reports when it joins, such as the render features the app supports.
    uint32_t capabilities = 0;
    // Steps an unreferenced payload is kept before it is freed.
    uint64_t payload_grace = 600;

private:
    struct Batch {
        uint64_t seq = 0;
        std::vector<std::byte> body;
    };

    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void handle(Msg kind, Reader& r);
    void on_welcome(Reader& r);
    void on_typedef(Reader& r);
    void on_step_end(Reader& r);
    void on_joined(Reader& r);
    void on_request(Reader& r);
    void on_result(Reader& r);
    void on_summary(Reader& r);
    void on_group_hashes(Reader& r);
    void on_bucket_data(Reader& r);
    void on_want_group(Reader& r);
    void on_want_buckets(Reader& r);
    void on_blob(Reader& r);
    void on_resend(Reader& r);
    void apply_remote(Msg kind, Reader& r);
    void apply_hide(Reader& r);
    void drop(Id id);
    void strip_to_placement(Id id);
    void forget_pending(Id id);
    void retry_wants();

    void write_owned_ops(std::span<const LoggedOp> ops, std::vector<std::pair<Id, TypeId>>& sent);
    void queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent);
    void send_requests();
    void send_sets(std::vector<std::pair<Id, TypeId>>& list, bool rate_limited);
    void send_set(Id id, TypeId t, float precision = 0);
    void send_releases();
    void send_summary();
    void upload(const TypeInfo& t, const void* value);
    void upload(Id id, TypeId t);

    void seal_batch();
    void transmit(Batch& b);
    void transmit_all();
    void acknowledge(uint64_t seq);
    void send_chatter();

    void restore();
    void persist_offline();
    void save_meta();

    uint16_t owner_of(Id id) const;
    uint32_t number_of(Id id) const;
    uint16_t incoming_owner(Reader peek) const;
    bool live(Id id, TypeId t, float& precision);
    void set_applied(uint64_t step);
    uint64_t held_sum(uint32_t b);
    uint64_t owned_sum(uint32_t b);
    void mark_dirty(Id id);
    void refresh(std::vector<uint64_t>& sums, std::vector<uint8_t>& dirty, bool owned);

    World& w_;
    Store& s_;
    uint64_t key_;
    Timing timing_;
    std::string storage_;
    std::unique_ptr<Link> link_;
    std::vector<std::byte> in_;
    FrameWriter out_, chatter_;
    std::deque<Batch> unacked_;
    size_t persisted_ = 0;
    bool file_fresh_ = false;
    std::vector<std::pair<Msg, std::vector<std::byte>>> pending_;
    bool in_step_ = false, joined_ = false, closed_ = false, fresh_run_ = false, refused_ = false, types_changed_ = false;
    Id viewer_;
    uint64_t run_ = 0, board_ = 0, applied_ = 0, seq_ = 0;
    uint32_t steps_ = 0, ticks_ = 0;
    BucketIndex index_;
    IdSet confirmed_, anchors_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, uint64_t> live_due_;
    std::vector<std::pair<Id, TypeId>> deferred_, live_pending_;
    std::vector<std::pair<Id, uint32_t>> releases_;
    std::unordered_set<Hash128, Hash128Hash> uploaded_;
    std::unordered_map<Hash128, uint32_t, Hash128Hash> wanted_;
    ListCache lists_;
    StructureMarks structural_;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    std::vector<uint64_t> held_sums_ = std::vector<uint64_t>(kBuckets, 0), owned_sums_ = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> held_dirty_ = std::vector<uint8_t>(kBuckets, 1), owned_dirty_ = std::vector<uint8_t>(kBuckets, 1);
    TypeId t_auth_ = kNoType, t_live_ = kNoType, t_tr_ = kNoType, t_place_ = kNoType;
    Writer scratch_;
};

} // namespace dv::sync
