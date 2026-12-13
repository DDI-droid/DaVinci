#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "davinci/net/stack.hpp"

namespace dv::net {

class Loopback final : public Stack {
public:
    Loopback(QueueLimits limits, std::span<const std::byte> peer_key);

    IntentResult apply(const LinkIntent& intent) override;
    std::size_t poll_status(std::span<LinkStatus> into) override;
    SendResult send(LinkId link, std::span<const Record> records) override;
    ReceiveResult receive(LinkId link, std::span<Record> records, std::span<std::byte> payload) override;

    // Simulates transport loss or recovery without discarding accepted records.
    bool set_link_up(LinkId link, bool up);

private:
    struct PendingRecord {
        TrafficKind traffic = TrafficKind::State;
        DeliveryRule delivery = DeliveryRule::Ordered;
        ChannelId channel = 0;
        RecordKey key = 0;
        std::size_t offset = 0;
        std::size_t size = 0;
        bool active = true;
    };

    struct LinkState {
        std::vector<std::byte> endpoint;
        std::vector<std::byte> payload;
        std::vector<PendingRecord> records;
        bool up = false;
    };

    static bool same_key(const PendingRecord& pending, const Record& record);
    bool has_status_room(std::size_t count) const;
    IntentResult report_error(LinkId link, LinkError error);
    std::size_t next_record(const LinkState& state) const;
    static void compact(LinkState& state);

    QueueLimits limits_;
    std::vector<std::byte> peer_key_;
    std::map<LinkId, LinkState> links_;
    std::vector<LinkStatus> statuses_;
};

} // namespace dv::net
