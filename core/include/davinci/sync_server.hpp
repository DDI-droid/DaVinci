#pragma once
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "davinci/payloads.hpp"
#include "davinci/sync.hpp"

namespace dv::sync {

struct Timing {
    // The board's step rate; LiveSync rates are relative to it.
    float steps_per_second = 60;
    // Steps between batched syncs of elements without LiveSync (12 steps is 5 Hz at 60 steps a second).
    uint32_t state_ticks = 12;
    // Batched syncs between hash summaries.
    uint32_t summary_every = 4;
};

// A request as the owner sees it; device is who would get the element for a take or a move.
struct RequestView {
    uint16_t requester = 0;
    ReqOp op = ReqOp::Set;
    Id target;
    TypeId type = kNoType;
    Id parent;
    uint16_t device = 0;
    uint32_t number = 0;
    const std::byte* data = nullptr;
    size_t size = 0;
};

// Pairs an iPad's lasting key with its device number, its connection element and the last write batch applied from it.
struct Paired {
    uint64_t key = 0;
    Id connection;
    uint16_t device = 0;
    uint16_t pad[3] = {};
    uint64_t last_seq = 0;
};

enum class RequestStage : uint8_t { Waiting, Sent, Moving, Answered };

// A request the node holds until its owner decides and its requester hears, saved with the board.
struct PendingRequest {
    Id target, parent;
    uint64_t first = 0, req = 0;
    uint64_t order = 0;
    uint64_t step = 0;
    Hash128 value;
    TypeId type = kNoType;
    uint32_t number = 0;
    uint16_t requester = 0, owner = 0, device = 0;
    ReqOp op = ReqOp::Set;
    RequestStage stage = RequestStage::Waiting;
    Status status = Status::Applied;
    uint8_t pad[7] = {};
};

// A child of a held request for each payload its value names, keeping that payload referenced and saved until it ends.
struct HeldPayload {
    Hash128 hash;
};

// The node end: applies incoming frames in arrival order at step begin and sends each step's changes at publish.
class Server {
public:
    Server(World& w, uint64_t board_id, Timing timing = {});
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    void attach(std::unique_ptr<Link> link);
    // Moves authority of id to device: at once if the node owns it, else by handshake with the owner.
    void move(Id id, uint16_t device);
    // Takes authority without the owner's release, for an owner that is offline.
    void take(Id id, uint16_t device = kNodeDevice);
    // Decides requests aimed at node-owned elements; the default applies them in arrival order.
    std::function<bool(World&, const RequestView&)> request_policy;
    // Runs when a viewer joins, before its snapshot is built, so code can set audiences first.
    std::function<void(World&, Id viewer)> on_join;
    size_t connected() const;
    uint64_t run_id() const { return run_; }
    // Follows the board's step rate as code changes it.
    void set_steps_per_second(float hz) { timing_.steps_per_second = hz; }
    Id viewer_of(uint16_t device) const;
    // Steps an unreferenced payload is kept before it is freed.
    uint64_t payload_grace = 600;

private:
    struct Peer;
    struct Rx;
    struct OwnedSums {
        std::vector<uint64_t> sums;
        std::vector<uint8_t> dirty;
    };
    struct Incoming {
        uint16_t requester = 0;
        uint64_t req = 0;
        ReqOp op = ReqOp::Set;
        Id target, parent;
        TypeId type = kNoType;
        uint32_t number = 0;
        uint16_t device = 0;
        const std::byte* data = nullptr;
        size_t size = 0;
    };

    void restore_pending();
    void attach_receiver(Peer& p);
    void wake_receiver();
    std::vector<std::byte> take_inbox();
    void queue_node_requests();
    Peer* peer_by_serial(uint64_t serial);
    void drop_closed_peers();

    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void track_structure(std::span<const LoggedOp> ops);
    void track_changes(std::span<const Change> changes);
    void send_types(Peer& p);

    void handle(Peer& p, Msg kind, Reader& r);
    void on_hello(Peer& p, Reader& r);
    void on_write_begin(Peer& p, Reader& r);
    void on_write_end(Peer& p);
    void on_state_op(Peer& p, Msg kind, Reader& r);
    void on_create(Peer& p, Reader& r);
    void on_request(Peer& p, Reader& r);
    Incoming read_request(Reader& r, uint16_t requester);
    void on_result(Peer& p, Reader& r);
    void on_release(Peer& p, Reader& r);
    void on_summary(Peer& p, Reader& r);
    void on_group_hashes(Peer& p, Reader& r);
    void on_bucket_data(Peer& p, Reader& r);
    void on_want_group(Peer& p, Reader& r);
    void on_want_buckets(Peer& p, Reader& r);
    void on_blob_want(Peer& p, Reader& r);
    void on_blob(Reader& r);
    Id find_paired(uint64_t key);
    Id pair(uint64_t key);
    void welcome(Peer& p, Id viewer, bool fresh_pairing, uint64_t last_run);
    bool upgrade_incoming(Incoming& q, std::vector<std::byte>& buf);

    void route(const Incoming& q);
    bool valid(const Incoming& q) const;
    Status decide_on_node(const Incoming& q);
    bool apply_request(const Incoming& q);
    void forward(const Incoming& q, uint16_t owner);
    bool merge(const Incoming& q, uint16_t owner);
    void stash(PendingRequest& pr, const Incoming& q);
    void hold_payloads(Id pending, const Incoming& q);
    void drop_pending(Id pending);
    void on_take(const Incoming& q);
    void on_move(const Incoming& q);
    void begin_handshake(Id pending);
    void finish_move(Id pending);
    void dispatch(Id pending);
    void retarget(Id pending, PendingRequest& pr);
    void dispatch_for(uint16_t owner);
    Id hold(const Incoming& q, uint16_t owner, RequestStage stage);
    const PendingRequest* pending(Id e) const;
    Incoming incoming_of(const PendingRequest& pr);
    void answer(Id pending, Status st, uint64_t step);
    void answer_now(const Incoming& q, Status st);
    void send_result(Peer& p, uint64_t first, uint64_t last, Status st, uint64_t step, Id target, TypeId type, ReqOp op);
    void deliver_answers(uint16_t requester);
    void put_pending(Id e, const PendingRequest& pr);
    void run_logic_moves();
    bool drop_stale_writes();

    void complete_move(Id id, uint16_t to);
    void fix_authority(Id id);
    void cleanup(Peer& p);
    void stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool tick, bool summary);
    void stream_op(Peer& p, const LoggedOp& lo);
    void queue_change(Peer& p, const Change& c);
    void flush_sets(Peer& p, std::vector<std::pair<Id, TypeId>>& list, uint64_t label, bool rate_limited);
    void send_summary(Peer& p);
    void send_element(Peer& p, Id id);
    void send_subtree(Peer& p, Id id);
    void hide_subtree(Peer& p, Id id);
    void send_hide(Peer& p, Id id, bool keep);
    void send_set(Peer& p, Id id, TypeId t, float precision = 0);
    void push_payloads(Peer& p, Id id, TypeId t);
    bool live_for(const Peer& p, Id id, TypeId t, float& precision);
    bool visible(const Peer& p, Id id);
    bool allows(AudienceMode mode, Hash128 list, Id viewer);
    uint16_t owner_of(Id id) const;
    Id override_for(Id id, Id viewer) const;
    uint64_t bucket_sum(uint32_t b, Peer& p);
    uint64_t owned_sum(uint32_t b, uint16_t device);
    OwnedSums& owned(uint16_t device);
    void refresh_sums(Peer& p);
    Peer* peer_of(uint16_t device);
    void mark_dirty(Id id);
    void send_snapshot(Peer& p, uint64_t label, bool include_own);

    World& w_;
    Store& s_;
    uint64_t board_, run_;
    Timing timing_;
    std::vector<std::unique_ptr<Peer>> peers_;
    std::unique_ptr<Rx> rx_;
    uint64_t next_serial_ = 0;
    BucketIndex index_;
    std::map<std::pair<uint64_t, uint64_t>, Id> overrides_;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> override_key_;
    std::vector<std::pair<Id, Id>> reverts_;
    ListCache lists_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, uint16_t> auth_prev_;
    std::unordered_map<uint16_t, OwnedSums> owned_;
    IdSet created_;
    StructureMarks structural_;

    std::unordered_map<uint16_t, std::map<uint64_t, Id>> waiting_;
    std::unordered_map<uint16_t, Id> last_waiting_;
    std::unordered_map<uint16_t, std::vector<Id>> answered_;
    std::unordered_map<uint64_t, Id> moving_;
    std::unordered_set<uint64_t> asked_;
    std::vector<Id> logic_moves_;
    uint64_t next_order_ = 1, next_stale_ = 0;

    uint32_t steps_ = 0, ticks_ = 0;
    TypeId t_auth_ = kNoType, t_over_ = kNoType, t_aud_ = kNoType, t_live_ = kNoType, t_tr_ = kNoType, t_logic_ = kNoType;
    TypeId t_paired_ = kNoType, t_pending_ = kNoType, t_held_ = kNoType, t_viewer_ = kNoType, t_place_ = kNoType;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    Writer scratch_;
};

} // namespace dv::sync

DV_FIELDS(dv::sync::Paired, key, connection, device, pad, last_seq)
DV_SPARSE(dv::sync::Paired)
DV_FIELDS(dv::sync::PendingRequest, target, parent, first, req, order, step, value, type, number, requester, owner, device, op, stage, status, pad)
DV_SPARSE(dv::sync::PendingRequest)
DV_FIELDS(dv::sync::HeldPayload, hash)
DV_SPARSE(dv::sync::HeldPayload)
