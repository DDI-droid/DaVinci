#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace dv::net {

// Bounds the data in flight to about the bandwidth-delay product, from the delivery rate seen on the acknowledgement stream while data was waiting.
class InflightCap {
public:
    struct Settings {
        double factor = 1.25; // Cap as a multiple of the bandwidth-delay product, plus the slack below at the same rate.
        std::uint64_t ack_slack_us = 3000; // Time the acknowledgements take to come back beyond the round trip, which a short path would otherwise starve on.
        std::uint64_t floor_bytes = 32 * 1024;
        std::uint64_t sample_gap_us = 5000;
        std::uint64_t window_floor_us = 100000; // Shorter windows jump when feedback arrives in bursts.
        std::uint64_t settle_floor_us = 1000000;
        std::uint64_t idle_reset_us = 2000000; // A link that carried no data this long starts again, uncapped.
        double growth = 1.25; // The rate counts as still growing while it rises past this multiple of the reference.
        std::uint64_t queue_slack_us = 1000; // Round trips this far past the base, plus a twentieth of it, show a queue.
    };

    InflightCap() : InflightCap(Settings{}) {}
    explicit InflightCap(Settings settings) : settings_(settings), times_(kHistory), delivered_(kHistory), rates_(kRates) {}

    // delivered_bytes counts bytes acknowledged or given up on so far; base_rtt_us is the path's quietest round trip and rtt_us its current one.
    void update(std::uint64_t now_us, std::uint64_t delivered_bytes, std::uint64_t base_rtt_us, bool busy, std::uint64_t rtt_us, std::uint64_t in_flight_bytes) {
        if (busy) {
            last_busy_us_ = now_us;
        } else if (last_busy_us_ != 0 && now_us - last_busy_us_ >= settings_.idle_reset_us) {
            reset();
            return;
        }
        if (samples_ > 0 && now_us - last_sample_us_ < settings_.sample_gap_us) return;
        last_sample_us_ = now_us;
        times_[samples_ % kHistory] = now_us;
        delivered_[samples_ % kHistory] = delivered_bytes;
        ++samples_;
        rtt_us_ = base_rtt_us != 0 ? base_rtt_us : 100000;
        if (!busy) return;
        const std::uint64_t window = std::max<std::uint64_t>(2 * rtt_us_, settings_.window_floor_us);

        std::uint64_t rate = 0;
        const std::size_t span = std::min<std::size_t>(samples_, kHistory);
        for (std::size_t back = 1; back < span; ++back) {
            const std::size_t index = (samples_ - 1 - back) % kHistory;
            if (times_[index] + window <= now_us) {
                rate = (delivered_bytes - delivered_[index]) * 1000000 / (now_us - times_[index]);
                break;
            }
        }
        rates_[rate_samples_ % kRates] = rate;
        ++rate_samples_;
        bandwidth_ = 0;
        const std::size_t kept = std::min<std::size_t>(rate_samples_, kRates);
        for (std::size_t i = 0; i < kept; ++i) bandwidth_ = std::max(bandwidth_, rates_[i]);

        if (static_cast<double>(bandwidth_) > settings_.growth * static_cast<double>(reference_)) {
            reference_ = bandwidth_;
            last_growth_us_ = now_us;
        }
        if (!active_ && reference_ > 0 && now_us - last_growth_us_ >= std::max<std::uint64_t>(3 * window, settings_.settle_floor_us)) active_ = true;
        if (active_) {
            const bool queueing = rtt_us > rtt_us_ + rtt_us_ / 20 + settings_.queue_slack_us;
            if (queueing) probe_bytes_ = 0;
            else if (4 * in_flight_bytes >= 3 * cap_bytes_) probe_bytes_ = std::max(probe_bytes_, cap_bytes_) + std::max(probe_bytes_, cap_bytes_) / 32;
        }
        const double formula = static_cast<double>(bandwidth_) * (settings_.factor * static_cast<double>(rtt_us_) + static_cast<double>(settings_.ack_slack_us)) / 1e6;
        cap_bytes_ = std::max({settings_.floor_bytes, static_cast<std::uint64_t>(formula), probe_bytes_});
    }

    // Data may be sent while in flight is under the cap, and always before the rate has settled.
    bool allows(std::uint64_t in_flight_bytes) const { return !active_ || in_flight_bytes < cap_bytes_; }
    bool active() const { return active_; }
    std::uint64_t cap_bytes() const { return cap_bytes_; }
    std::uint64_t bandwidth() const { return bandwidth_; }
    std::uint64_t base_rtt_us() const { return rtt_us_; }

    // Forgets the path, for a new connection or after the link went quiet.
    void reset() {
        samples_ = 0;
        rate_samples_ = 0;
        last_sample_us_ = 0;
        last_busy_us_ = 0;
        last_growth_us_ = 0;
        rtt_us_ = 100000;
        bandwidth_ = 0;
        reference_ = 0;
        cap_bytes_ = 0;
        probe_bytes_ = 0;
        active_ = false;
    }

private:
    static constexpr std::size_t kHistory = 2048;
    static constexpr std::size_t kRates = 1000;

    Settings settings_;
    std::vector<std::uint64_t> times_;
    std::vector<std::uint64_t> delivered_;
    std::vector<std::uint64_t> rates_;
    std::size_t samples_ = 0;
    std::size_t rate_samples_ = 0;
    std::uint64_t last_sample_us_ = 0;
    std::uint64_t last_busy_us_ = 0;
    std::uint64_t last_growth_us_ = 0;
    std::uint64_t rtt_us_ = 100000;
    std::uint64_t bandwidth_ = 0;
    std::uint64_t reference_ = 0;
    std::uint64_t cap_bytes_ = 0;
    std::uint64_t probe_bytes_ = 0; // The cap while the path shows no queue and the sender is held at the cap, growing until a queue shows.
    bool active_ = false;
};

} // namespace dv::net
