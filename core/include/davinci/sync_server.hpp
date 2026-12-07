#pragma once
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "davinci/payloads.hpp"
#include "davinci/sync.hpp"

namespace dv::sync {

struct Timing {
    // The board's step rate, which LiveSync rates are measured against.
    float steps_per_second = 60;
    // Steps between batched syncs of elements without LiveSync (12 steps is 5 Hz at 60 steps a second).
    uint32_t state_ticks = 12;
    // Batched syncs between hash summaries.
    uint32_t summary_every = 4;
};

// A request as the owner sees it.
struct RequestView {
    uint16_t requester = 0;
    ReqOp op = ReqOp::Set;
    Id target;
    TypeId type = kNoType;
    Id parent;
    const std::byte* data = nullptr;
    size_t size = 0;
};

// Pairs an iPad's lasting key with the device number and viewer element it was given.
struct Paired {
    uint64_t key = 0;
    Id connection;
    uint16_t device = 0;
    uint16_t pad[3] = {};
};

// The node end. Installs itself in the world's step: incoming writes and requests are applied at the start of each
// step in arrival order, and each step's changes go out at publish.
class Server {
public:
    Server(World& w, uint64_t board_id, Timing timing = {});
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    void attach(std::unique_ptr<Link> link);
    // Moves authority of id to device: at once if the node owns it, else after the owner releases it.
    void move(Id id, uint16_t device);
    // Takes authority without the owner's release, for an owner that is offline.
    void take(Id id, uint16_t device = kNodeDevice);
    // Decides requests aimed at node-owned elements; the default applies them in arrival order.
    std::function<bool(World&, const RequestView&)> request_policy;
    // Runs when a viewer joins, before its snapshot is built, so code can set audiences first.
    std::function<void(World&, Id viewer)> on_join;
    size_t connected() const;
    uint64_t run_id() const { return run_; }
    Id viewer_of(uint16_t device) const;
    // Payloads of the board; iPads fetch them by hash and upload the ones they create.
    Payloads payloads;
    // Steps an unreferenced payload is kept before it is freed.
    uint64_t payload_grace = 600;

private:
    struct Peer;
    struct Forward {
        uint16_t requester;
        uint64_t req;
        Id target;
    };

    struct OwnedSums {
        std::vector<uint64_t> sums;
        std::vector<uint8_t> dirty;
    };
    struct Queued {
        uint64_t key;
        std::vector<std::byte> frame;
    };

    void step_begin();
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void handle(Peer& p, Msg kind, Reader& r);
    void hello(Peer& p, Reader& r);
    void apply_op(Peer& p, Msg kind, Reader& r);
    void route(uint16_t requester, uint64_t req, ReqOp op, Id target, TypeId type, Id parent, const std::byte* data, size_t size);
    void request_to_owner(uint16_t owner, uint16_t requester, uint64_t req, ReqOp op, Id target, TypeId type, Id parent, const std::byte* data,
                          size_t size);
    void result_in(Peer& p, Reader& r);
    void reply(uint16_t requester, uint64_t req, Status st);
    void complete_move(Id id, uint16_t to);
    void fix_authority(Id id);
    void cleanup(Peer& p);
    void stream_step(Peer& p, uint64_t label, std::span<const Change> changes, std::span<const LoggedOp> ops, bool tick, bool summary);
    void send_element(Peer& p, Id id);
    void send_subtree(Peer& p, Id id);
    void hide_subtree(Peer& p, Id id);
    void send_set(Peer& p, Id id, TypeId t);
    bool visible(const Peer& p, Id id) const;
    uint16_t owner_of(Id id) const;
    Id override_for(Id id, uint16_t slot) const;
    uint64_t bucket_sum(uint32_t b, const Peer& p);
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
    BucketIndex index_;
    std::map<std::pair<uint64_t, uint16_t>, Id> overrides_;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint16_t>> override_key_;
    std::vector<std::pair<Id, uint16_t>> reverts_;
    std::unordered_map<uint64_t, Authority> moved_;
    std::unordered_map<uint64_t, uint16_t> auth_prev_;
    std::unordered_map<uint64_t, Forward> forwards_;
    std::unordered_map<uint64_t, uint16_t> moving_;
    std::unordered_map<uint16_t, OwnedSums> owned_;
    std::unordered_map<uint16_t, std::vector<Queued>> queued_;
    IdSet created_;
    uint64_t next_forward_ = 1;
    uint32_t steps_ = 0, ticks_ = 0;
    TypeId t_auth_ = kNoType, t_over_ = kNoType, t_aud_ = kNoType, t_live_ = kNoType, t_tr_ = kNoType;
    uint64_t hook_begin_ = 0, hook_publish_ = 0;
    Writer scratch_;
};

} // namespace dv::sync

DV_FIELDS(dv::sync::Paired, key, connection, device, pad)
DV_SPARSE(dv::sync::Paired)
