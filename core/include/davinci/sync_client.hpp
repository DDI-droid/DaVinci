#pragma once
#include <optional>
#include <unordered_map>

#include "davinci/sync_server.hpp"

namespace dv::sync {

// The iPad end: applies node steps at step begin, sends writes (owned) and requests (others) at publish.
class Client {
public:
    // The world must be empty; it takes the board's registry from the node.
    Client(World& w, uint64_t device_key, Timing timing = {});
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
    // Asks the node for authority over id. The answer arrives as a result and, if granted, an Authority change.
    uint64_t take(Id id);
    std::optional<Status> result(uint64_t request) const;
    // Decides requests aimed at elements this iPad owns; the default applies them in arrival order.
    std::function<bool(World&, const RequestView&)> request_policy;
    // Payloads this iPad holds. Those it creates are uploaded before the writes that refer to them.
    Payloads payloads;
    // Asks the node for a payload, typically when an element that refers to it is about to be drawn.
    void want(Hash128 h);

private:
    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void handle(Msg kind, Reader& r);
    void apply_remote(Msg kind, Reader& r);
    void request_in(Reader& r);
    void send_request(ReqOp op, Id target, TypeId type, Id parent, const void* data, size_t size, uint64_t req);
    void send_set(Id id, TypeId t);
    void send_releases();
    void write_op_begin();
    void write_op_end();
    void flush_out();
    uint16_t owner_of(Id id) const;
    uint32_t number_of(Id id) const;
    uint16_t incoming_owner(Reader peek) const;
    uint64_t held_sum(uint32_t b);
    uint64_t owned_sum(uint32_t b);
    void mark_dirty(Id id);
    void refresh(std::vector<uint64_t>& sums, std::vector<uint8_t>& dirty, bool owned);

    World& w_;
    Store& s_;
    uint64_t key_;
    Timing timing_;
    std::unique_ptr<Link> link_;
    std::vector<std::byte> in_;
    FrameWriter out_;
    std::vector<std::byte> outbox_;
    std::vector<std::pair<Msg, std::vector<std::byte>>> pending_;
    bool in_step_ = false, joined_ = false, closed_ = false, batch_open_ = false, fresh_run_ = false;
    Id viewer_;
    uint64_t run_ = 0, board_ = 0, applied_ = 0, seq_ = 0, next_req_ = 1;
    uint32_t steps_ = 0, ticks_ = 0;
    BucketIndex index_;
    IdSet confirmed_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, Status> results_;
    std::unordered_map<uint64_t, uint64_t> live_due_;
    std::vector<std::pair<Id, TypeId>> deferred_, live_pending_;
    std::vector<std::pair<Id, uint32_t>> releases_;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    std::unordered_map<Hash128, bool, Hash128Hash> uploaded_;
    void upload(Id id, TypeId t);
    std::vector<uint64_t> held_sums_ = std::vector<uint64_t>(kBuckets, 0), owned_sums_ = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> held_dirty_ = std::vector<uint8_t>(kBuckets, 1), owned_dirty_ = std::vector<uint8_t>(kBuckets, 1);
    TypeId t_auth_ = kNoType, t_live_ = kNoType, t_tr_ = kNoType;
    Writer scratch_;
};

} // namespace dv::sync
