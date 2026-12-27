#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Where a stream's records go: the network's stream, or a queue in a test. Every call may come from any thread.
namespace dv::stream {

class Records {
public:
    virtual ~Records() = default;
    // Takes a record that shows this step, for everyone who reads the stream; false takes nothing, because there is no room yet.
    virtual bool put(std::vector<std::byte> record, uint64_t step, bool begins) = 0;
    // Whether a record put now goes out at once; none is made before that.
    virtual bool ready() const = 0;
    // Whether a reader waits for a record that begins, which is all it can use.
    virtual bool beginning_wanted() const = 0;
    // The records that will not arrive though their reader goes on, each told once; the first one put is 1.
    virtual std::vector<uint64_t> lost() = 0;
};

} // namespace dv::stream
