#pragma once
#include <atomic>
#include <chrono>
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
    // Whether the taker keeps up; one more record for one that doesn't makes it start over.
    bool room() const;
    // Whether it takes record after record: it doesn't wait for one that begins, and what waits for it hasn't waited so long that it must have stopped.
    bool goes_on() const;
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
    std::chrono::steady_clock::time_point took_at_;
};

// What a consumer takes from; its stream is the one its sink names now.
struct Inbox {
    bool open() const { return !away; }
    bool room() const { return open() && waiting.room(); }
    bool goes_on() const { return open() && waiting.goes_on(); }
    // Whether a record put now is the next one taken.
    bool free() const { return open() && waiting.empty(); }
    bool wants_beginning() const { return free() && waiting.needs_beginning(); }

    Id sink;
    Id stream;
    Waiting waiting;
    // It fell behind and lost all that waited, and its code hasn't come back for more since.
    bool away = false;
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
    // Of all this machine's connections; the main node has one to another machine only while that is let in and connected.
    std::vector<net::LinkId> links;
};

// What the network holds of a stream's records for one machine.
struct Held {
    std::atomic<size_t> records{0}, bytes{0};
    // Those of which nothing has gone out yet.
    std::atomic<size_t> unsent{0};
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
    // The network is about to go: nothing moves any more, and a consumer that waits gets nothing until its time is up.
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
    void gone(net::LinkId link) override;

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
        bool open() const { return link && !away && !down; }
        bool room() const { return waiting.room(); }
        bool goes_on() const { return open() && waiting.goes_on(); }
        // Whether a record put now goes out next.
        bool free() const { return open() && waiting.empty() && !held->unsent; }
        // A machine that is away asks for nothing until it is back.
        bool wants_beginning() const { return open() && (asked || (free() && waiting.needs_beginning())); }

        Id end;
        net::LinkId link = 0;
        // The machine has no link now; what waits for it stays.
        bool away = false;
        bool down = false;
        // A consumer there needs a record that begins, and none has been put since it said so.
        bool asked = false;
        // The last record that begins: its number, and what the network holds of it until it has arrived.
        uint64_t beginning = 0;
        std::weak_ptr<const Sent> beginning_sent;
        Waiting waiting;
        std::shared_ptr<Held> held = std::make_shared<Held>();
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
        // For a stream made elsewhere: where it comes from, whether a beginning was asked for and has not come, and whether any record has come lately.
        net::LinkId from = 0;
        bool asked = false;
        bool lively = false;
    };
    // A record that has arrived in part, on one of the sender's channel slots.
    struct Assembly {
        net::RecordId id = 0;
        uint64_t size = 0;
        std::shared_ptr<std::vector<std::byte>> bytes;
    };
    // A small record that came whole on a link the wiring doesn't have yet, or not again.
    struct Early {
        net::LinkId link = 0;
        Id stream;
        net::BufferHandle bytes;
    };

    // All below are called with the lock held.
    bool has(net::LinkId link) const;
    template <class F> void each_inbox(Id stream, F&& f);
    template <class F> void each_taker(Id stream, F&& f);
    bool room(Id stream);
    bool wants_beginning(Id stream);
    void pass(Id id, Flow& flow, const Record& record);
    bool fits(const Path& path) const;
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
    std::vector<net::LinkId> open_;
    std::vector<Early> early_;
    // Something waits for the network thread: a record, or a wish for one that begins.
    std::atomic<bool> pending_{false};
    // A record stayed with its sender because a consumer had no room, or its link isn't in the wiring.
    bool held_ = false;
    std::shared_ptr<std::atomic<uint64_t>> copied_ = std::make_shared<std::atomic<uint64_t>>(0);
    // Used under the network's own lock only.
    std::map<std::pair<net::LinkId, uint32_t>, Assembly> assembling_;
};

} // namespace dv::streams
