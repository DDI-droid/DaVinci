#pragma once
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
    // Elements the hash backstop had to repair, for tests that check nothing else missed them.
    uint64_t repairs() const { return repairs_; }
    uint64_t bytes_sent() const { return lanes_.bytes_sent(); }
    // Write batches and messages the node does not yet have on disk.
    size_t outbox() const { return batches_.size() + msgs_.size(); }
    // Returns once the session state handed to the background writer is on disk.
    void flush_storage();

private:
    struct Disk;

    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void handle(Msg kind, Reader& r);
    void on_welcome(Reader& r);
    void on_typedef(Reader& r);
    void on_step_end(Reader& r);
    void on_joined(Reader& r);
    void on_reliable(Reader& r);
    void on_ack(Reader& r);
    void on_live(Reader& r);
    void on_request(Reader& r);
    void on_result(Reader& r);
    void on_summary(Reader& r);
    void on_group_hashes(Reader& r);
    void on_bucket_data(Reader& r);
    void on_want_group(Reader& r);
    void on_want_buckets(Reader& r);
    void on_blob_want(Reader& r);
    void on_blob_chunk(Reader& r);
    void on_resend(Reader& r);
    void apply_remote(Msg kind, Reader& r);
    void apply_hide(Reader& r);
    void drop(Id id);
    void strip_to_placement(Id id);
    void forget_pending(Id id);
    void ask(Hash128 h);
    void retry_wants();

    void write_owned_ops(std::span<const LoggedOp> ops, std::vector<std::pair<Id, TypeId>>& sent);
    void queue_owned_changes(std::span<const Change> changes, const std::vector<std::pair<Id, TypeId>>& sent);
    void send_requests();
    size_t write_values(Id id, const std::vector<TypeId>& types);
    size_t write_set(Id id, TypeId t);
    size_t send_live(Id id, const std::vector<TypeId>& types);
    uint64_t live_gap(Id id);
    const LiveSync* live_policy(Id id);
    void send_releases();
    void send_summary();
    void offer_payloads(const TypeInfo& t, const void* value);
    void push(Hash128 h);
    void message(Msg kind, const Writer& body);

    void seal_batch();
    void transmit();
    void acknowledge_node();

    void restore();
    void persist();

    uint16_t owner_of(Id id) const;
    uint32_t number_of(Id id) const;
    uint16_t incoming_owner(Reader peek) const;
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
    std::unique_ptr<Disk> disk_;
    std::unique_ptr<Link> link_;
    std::vector<std::byte> in_;
    Lanes lanes_;
    FrameWriter batch_;
    Batches batches_;
    MessageLog msgs_;
    uint64_t sent_through_ = 0, msgs_sent_ = 0;
    uint64_t node_msgs_ = 0, node_msgs_acked_ = 0, node_applied_ = 0;
    bool persist_dirty_ = false;
    std::vector<std::pair<Msg, std::vector<std::byte>>> pending_;
    bool in_step_ = false, joined_ = false, closed_ = false, fresh_run_ = false, refused_ = false, types_changed_ = false, catch_up_ = false;
    Id viewer_;
    uint64_t run_ = 0, board_ = 0, applied_ = 0, through_ = 0, epoch_ = 0, persisted_through_ = 0;
    uint64_t steps_ = 0, repairs_ = 0, wired_types_ = 0;
    BucketIndex index_;
    IdSet confirmed_, anchors_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, uint64_t> live_tags_;
    SendQueue state_q_, live_q_;
    std::vector<std::pair<Id, uint32_t>> releases_;
    std::unordered_set<Hash128, Hash128Hash> known_by_node_, to_push_;
    std::unordered_map<Hash128, uint64_t, Hash128Hash> wanted_;
    Assembly downloads_;
    ListCache lists_;
    StructureMarks structural_;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    std::vector<uint64_t> held_sums_ = std::vector<uint64_t>(kBuckets, 0), owned_sums_ = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> held_dirty_ = std::vector<uint8_t>(kBuckets, 1), owned_dirty_ = std::vector<uint8_t>(kBuckets, 1);
    TypeId t_auth_ = kNoType, t_live_ = kNoType, t_tr_ = kNoType, t_place_ = kNoType;
    Writer scratch_;
};

} // namespace dv::sync
