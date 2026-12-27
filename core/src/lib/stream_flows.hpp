#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "davinci/net/streams.hpp"

// A machine's streams outside its world: records on their way between the threads that make them, the network's, and those that take them.
namespace dv::streams {

// Records that wait for one taker: another machine's link, or a consumer here.
class Waiting {
public:
    bool empty() const { return records_.empty(); }
    // Room for one more, which a full one makes only by starting over.
    bool room() const;
    // Drops what the record makes useless, or the record itself while the taker needs one that begins.
    void add(const Record& record, bool newest_only);
    const Record& front() const { return records_.front(); }
    Record take();
    // Drops all before the last record that begins.
    void skip();
    // Drops all, and what comes until a record begins.
    void start_over();
    bool needs_beginning() const { return needs_beginning_; }
    void need_beginning() { needs_beginning_ = true; }
    bool has_beginning() const;
    uint64_t dropped() const { return dropped_; }

private:
    void drop_front();
    void drop_back();

    std::deque<Record> records_;
    size_t bytes_ = 0;
    uint64_t dropped_ = 0;
    bool needs_beginning_ = true;
};

// What a consumer takes from; its stream is the one its sink names now.
struct Inbox {
    Id sink;
    Id stream;
    Waiting waiting;
    std::condition_variable came;
};

// This machine's part of the wiring, as its world has it.
struct Wiring {
    struct End {
        Id id;
        net::LinkId link = 0;
    };
    struct Source {
        Id stream;
        bool newest_only = false;
        // The stream whose records it passes on; null if it is no relay.
        Id passes_on;
        std::vector<End> ends;
    };
    struct Sink {
        Id sink;
        Id stream;
        // The link its records come on; zero when they are made here, or while they can't come.
        net::LinkId from = 0;
    };
    std::vector<Source> sources;
    std::vector<Sink> sinks;
};

// A record as the network takes it.
class Sent;

class Flows final : public net::StreamCarrier {
public:
    explicit Flows(net::Links& links);

    // The step's part.
    void wire(const Wiring& wiring);
    // How each end and each sink did in the seconds since this was last asked.
    std::vector<std::pair<Id, StreamState>> states(double seconds);
    // The network is about to go: nothing moves any more, and waiting consumers return.
    void close();

    // The producer's part, from any thread.
    bool put(Id stream, Record record);
    bool ready(Id stream);
    bool beginning_wanted(Id stream);

    // The consumer's part, from any thread.
    std::shared_ptr<Inbox> open(Id sink);
    std::optional<Record> take(Inbox& inbox, std::chrono::microseconds wait, bool newest);
    void begin_again(Inbox& inbox);

    uint64_t copied_bytes() const { return *copied_; }

    // The network thread's part.
    bool ready(net::LinkId link, net::ChannelId channel) override;
    void arrived(net::LinkId link, const net::RecordFragment& fragment) override;
    void feed() override;

private:
    struct Tally {
        uint64_t records = 0, bytes = 0, dropped = 0, newest = 0;
    };
    // The record the network was given last, which another may take the place of until it begins to go out.
    struct Given {
        std::weak_ptr<const Sent> sent;
        net::RecordKey key = 0;
        size_t bytes = 0;
        bool needed = false;
    };
    // The way to one other machine that shows the stream.
    struct Path {
        bool open() const { return link && !down; }

        Id end;
        net::LinkId link = 0;
        bool down = false;
        // The last record that begins: its number, and what the network holds of it until it has arrived.
        uint64_t beginning = 0;
        std::weak_ptr<const Sent> beginning_sent;
        Waiting waiting;
        Given large, small;
        Tally tally;
    };
    struct Flow {
        bool made_here = false;
        bool newest_only = false;
        // Which opening of the stream this is, so that a machine that starts again is not taken for its older self.
        uint32_t run = 0;
        uint64_t newest = 0;
        Tally tally;
        std::vector<Path> paths;
        std::vector<Id> relays;
        // For a stream made elsewhere: where it comes from, and whether a beginning was asked for and has not come.
        net::LinkId from = 0;
        bool asked = false;
    };
    // A record that has arrived in part, on one of the sender's channel slots.
    struct Assembly {
        net::RecordId id = 0;
        std::shared_ptr<std::byte[]> bytes;
        size_t size = 0;
        size_t filled = 0;
    };

    // All below are called with the lock held, but whole().
    template <class F> void each_inbox(Id stream, F&& f);
    bool room(Id id, Flow& flow);
    bool goes_at_once(Id id, Flow& flow);
    bool wants_beginning(Id id, Flow& flow);
    void need_beginning(Id id, Flow& flow);
    void pass(Id id, Flow& flow, const Record& record);
    bool send(Id id, Flow& flow, Path& path);
    bool ask(Id id, const Flow& flow);
    static void asked_for(Flow& flow, net::LinkId link, bool same_run, uint64_t seen);
    void whole(net::LinkId link, Id stream, const net::BufferHandle& bytes);
    void wake();

    std::mutex mutex_;
    net::Links* links_;
    const size_t packet_bytes_;
    std::unordered_map<Id, Flow, IdHash> flows_;
    std::unordered_map<Id, Id, IdHash> sinks_;
    std::vector<std::weak_ptr<Inbox>> inboxes_;
    std::map<Id, Tally> reported_;
    // Something waits for the network thread: a record, or a wish for one that begins.
    std::atomic<bool> pending_{false};
    // A record stayed with its sender because a consumer had no room.
    bool held_ = false;
    std::shared_ptr<std::atomic<uint64_t>> copied_ = std::make_shared<std::atomic<uint64_t>>(0);
    // Only the network thread uses these.
    std::map<std::pair<net::LinkId, uint32_t>, Assembly> assembling_;
};

} // namespace dv::streams
