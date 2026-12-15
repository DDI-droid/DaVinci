#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace dv::net {

// Bounds the data in flight to about the bandwidth-delay product, from the delivery rate seen on the acknowledgement stream while data was waiting.
class InflightCap {
public:
    struct Settings {
        double factor = 1.25; // Cap as a multiple of the bandwidth-delay product, plus the slack below at the same rate (R11c's figure; user decision 2026-12-15).
        std::uint64_t ack_slack_us = 3000; // Time the acknowledgements take to come back beyond the round trip, which a short path would otherwise starve on.
        std::uint64_t floor_bytes = 32 * 1024;
        std::uint64_t sample_gap_us = 5000;
        std::uint64_t window_floor_us = 100000; // Shorter windows jump when feedback arrives in bursts.
        std::uint64_t settle_floor_us = 1000000;
        std::uint64_t idle_reset_us = 2000000; // A link that carried no data this long starts its next burst again.
        std::uint64_t memory_us = 60000000; // How long what a link last measured seeds its next burst.
        std::uint64_t seed_hold_us = 5000000; // A seed holds this long unless a queue shows first, by which time the burst has measured the path itself.
        std::uint64_t base_window_us = 10000000; // The base round trip is the quietest sample of this long, so a path that got longer for good is followed.
        double growth = 1.25; // The rate counts as still growing while it rises past this multiple of the reference.
        std::uint64_t queue_slack_us = 1000; // Round trips this far past the base, plus a twentieth of it, show a queue.
        std::uint64_t delay_rise_min_us = 4000; // A round trip this far past the base, or an eighth of it, up to the maximum, latches the cap in the ramp.
        std::uint64_t delay_rise_max_us = 16000;
    };

    InflightCap() : InflightCap(Settings{}) {}
    explicit InflightCap(Settings settings) : settings_(settings), times_(kHistory), delivered_(kHistory) {
        bucket_second_.fill(kNever);
        bucket_min_.fill(0);
        recent_.fill(0);
    }

    // Bytes delivered so far; the transport's own base round trip; its smoothed round trip, which shows a queue; bytes in flight; the latest single sample, of which the quietest in ten seconds is the base's other source.
    void update(std::uint64_t now_us, std::uint64_t delivered_bytes, std::uint64_t base_rtt_us, bool busy, std::uint64_t rtt_us, std::uint64_t in_flight_bytes, std::uint64_t rtt_sample_us = 0) {
        note_rtt(now_us, rtt_sample_us != 0 ? rtt_sample_us : rtt_us);
        if (busy) {
            if (last_busy_us_ == 0) burst_started_us_ = now_us;
            last_busy_us_ = now_us;
        } else if (last_busy_us_ != 0 && now_us - last_busy_us_ >= settings_.idle_reset_us) {
            restart();
            return;
        }
        if (samples_ > 0 && now_us - last_sample_us_ < settings_.sample_gap_us) return;
        const std::uint64_t since_sample_us = samples_ > 0 ? now_us - last_sample_us_ : 0;
        last_sample_us_ = now_us;
        times_[samples_ % kHistory] = now_us;
        delivered_[samples_ % kHistory] = delivered_bytes;
        ++samples_;
        const std::uint64_t quietest = quietest_rtt(now_us);
        rtt_us_ = base_rtt(now_us, quietest, base_rtt_us);
        recent_[samples_ % recent_.size()] = rtt_us;
        if (!busy) return;
        if (!active_ && seed_bandwidth_ == 0 && remembered_bandwidth_ > 0 && now_us - remembered_at_us_ <= settings_.memory_us) seed(now_us);
        const std::uint64_t window = std::max<std::uint64_t>(2 * rtt_us_, settings_.window_floor_us);

        std::uint64_t rate = 0;
        const std::size_t span = std::min<std::size_t>(samples_, kHistory);
        for (std::size_t back = 1; back < span; ++back) {
            const std::size_t index = (samples_ - 1 - back) % kHistory;
            if (times_[index] < burst_started_us_) break; // A window that reaches back before the burst would count the pause as a slow path.
            if (times_[index] + window <= now_us) {
                rate = (delivered_bytes - delivered_[index]) * 1000000 / (now_us - times_[index]);
                break;
            }
        }
        while (!peaks_.empty() && peaks_.back().second <= rate) peaks_.pop_back();
        peaks_.emplace_back(rate_samples_, rate);
        ++rate_samples_;
        while (peaks_.front().first + kRates < rate_samples_) peaks_.pop_front();
        measured_ = peaks_.front().second;

        const bool queueing = recent_rtt() > rtt_us_ + rtt_us_ / 20 + settings_.queue_slack_us;
        if (seed_bandwidth_ != 0 && ((queueing && measured_ > 0) || now_us - seeded_at_us_ >= settings_.seed_hold_us)) seed_bandwidth_ = 0; // Kept until the burst has a rate of its own to fall back to.
        bandwidth_ = std::max(measured_, seed_bandwidth_);

        if (static_cast<double>(bandwidth_) > settings_.growth * static_cast<double>(reference_)) {
            reference_ = bandwidth_;
            last_growth_us_ = now_us;
        }
        const std::uint64_t rise = std::clamp<std::uint64_t>(rtt_us_ / 8, settings_.delay_rise_min_us, settings_.delay_rise_max_us);
        const bool delay_rising = rate_samples_ >= kRampSamples && recent_rtt() > rtt_us_ + rise;
        if (!active_ && reference_ > 0 && (delay_rising || now_us - last_growth_us_ >= std::max<std::uint64_t>(3 * window, settings_.settle_floor_us))) {
            active_ = true;
            probe_after_us_ = now_us + queue_shows_us();
        }
        if (active_) {
            if (queueing) {
                probe_bytes_ = 0;
            } else if (now_us >= probe_after_us_ && 4 * in_flight_bytes >= 3 * cap_bytes_) {
                // At most the factor per round trip and the time a queue takes to show, so what the probe adds before its queue shows stays within the cap's own allowance.
                const double growth = std::pow(settings_.factor, double(since_sample_us) / double(queue_shows_us()));
                const std::uint64_t from = std::max(probe_bytes_, cap_bytes_);
                probe_bytes_ = std::max<std::uint64_t>(from + 1, static_cast<std::uint64_t>(double(from) * growth));
            }
            if (!seeded_only() && measured_ > 0) {
                remembered_bandwidth_ = measured_;
                remembered_rtt_us_ = rtt_us_;
                remembered_at_us_ = now_us;
            }
        }
        const double formula = static_cast<double>(bandwidth_) * (settings_.factor * static_cast<double>(rtt_us_) + static_cast<double>(settings_.ack_slack_us)) / 1e6;
        cap_bytes_ = std::max({settings_.floor_bytes, static_cast<std::uint64_t>(formula), probe_bytes_});
    }

    // Data may be sent while in flight is under the cap, and always before the rate has settled.
    bool allows(std::uint64_t in_flight_bytes) const { return !active_ || in_flight_bytes < cap_bytes_; }
    bool active() const { return active_; }
    bool seeded() const { return seed_bandwidth_ != 0; }
    std::uint64_t cap_bytes() const { return cap_bytes_; }
    std::uint64_t bandwidth() const { return bandwidth_; }
    std::uint64_t base_rtt_us() const { return rtt_us_; }

    // Forgets the path, for a connection that may be on another one.
    void reset() {
        restart();
        remembered_bandwidth_ = 0;
        remembered_rtt_us_ = 0;
        remembered_at_us_ = 0;
        bucket_second_.fill(kNever);
        window_started_ = false;
    }

    // Starts again for a new burst or a new connection to the same peer, keeping what was measured so the start is capped at it.
    void restart() {
        samples_ = 0;
        rate_samples_ = 0;
        peaks_.clear();
        last_sample_us_ = 0;
        last_busy_us_ = 0;
        burst_started_us_ = 0;
        last_growth_us_ = 0;
        rtt_us_ = 100000;
        bandwidth_ = 0;
        measured_ = 0;
        reference_ = 0;
        cap_bytes_ = 0;
        probe_bytes_ = 0;
        seed_bandwidth_ = 0;
        seed_rtt_us_ = 0;
        probe_after_us_ = 0;
        recent_.fill(0);
        active_ = false;
    }

private:
    static constexpr std::size_t kHistory = 2048;
    static constexpr std::size_t kRates = 1000;
    static constexpr std::size_t kRampSamples = 8;
    static constexpr std::size_t kBuckets = 10;
    static constexpr std::uint64_t kNever = ~std::uint64_t(0);

    // Starts the burst capped at what the link measured last, until the burst has measured the path itself.
    void seed(std::uint64_t now_us) {
        seed_bandwidth_ = remembered_bandwidth_;
        seed_rtt_us_ = remembered_rtt_us_;
        seeded_at_us_ = now_us;
        reference_ = seed_bandwidth_;
        last_growth_us_ = now_us;
        probe_after_us_ = now_us + queue_shows_us();
        active_ = true;
    }

    // A queue shows a round trip after it starts, once the lowest of the recent samples has risen too.
    std::uint64_t queue_shows_us() const { return rtt_us_ + recent_.size() * settings_.sample_gap_us; }

    bool seeded_only() const { return seed_bandwidth_ != 0 && measured_ < seed_bandwidth_ / 2; }

    // The quietest round trip: the lower of the transport's and this window's, unless every sample of a whole window has stayed far above the transport's, which means the path got longer for good.
    std::uint64_t base_rtt(std::uint64_t now_us, std::uint64_t window_min, std::uint64_t transport_min) const {
        if (transport_min == 0) return window_min != 0 ? window_min : (seed_rtt_us_ != 0 ? seed_rtt_us_ : 100000);
        if (window_min == 0) return transport_min;
        const bool window_full = window_started_ && now_us - window_started_us_ >= settings_.base_window_us;
        const bool outdated = window_full && window_min > transport_min + std::max<std::uint64_t>(transport_min / 2, 5000);
        return outdated ? window_min : std::min(window_min, transport_min);
    }

    void note_rtt(std::uint64_t now_us, std::uint64_t rtt_us) {
        if (rtt_us == 0) return;
        if (!window_started_) {
            window_started_ = true;
            window_started_us_ = now_us;
        }
        const std::uint64_t second = now_us / 1000000;
        const std::size_t index = second % kBuckets;
        if (bucket_second_[index] != second) {
            bucket_second_[index] = second;
            bucket_min_[index] = rtt_us;
        } else {
            bucket_min_[index] = std::min(bucket_min_[index], rtt_us);
        }
    }

    std::uint64_t quietest_rtt(std::uint64_t now_us) const {
        const std::uint64_t second = now_us / 1000000;
        const std::uint64_t seconds = std::min<std::uint64_t>(kBuckets, settings_.base_window_us / 1000000);
        std::uint64_t quietest = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            if (bucket_second_[i] == kNever || bucket_second_[i] > second || second - bucket_second_[i] >= seconds) continue;
            quietest = quietest == 0 ? bucket_min_[i] : std::min(quietest, bucket_min_[i]);
        }
        return quietest;
    }

    // The lowest of the latest samples, so one slow acknowledgement does not show as a queue.
    std::uint64_t recent_rtt() const {
        std::uint64_t lowest = 0;
        for (const std::uint64_t value : recent_)
            if (value != 0) lowest = lowest == 0 ? value : std::min(lowest, value);
        return lowest;
    }

    Settings settings_;
    std::vector<std::uint64_t> times_;
    std::vector<std::uint64_t> delivered_;
    std::deque<std::pair<std::size_t, std::uint64_t>> peaks_; // The delivery-rate samples that can still be the window's highest, with their numbers.
    std::array<std::uint64_t, kBuckets> bucket_second_{};
    std::array<std::uint64_t, kBuckets> bucket_min_{};
    std::array<std::uint64_t, 4> recent_{};
    std::size_t samples_ = 0;
    std::size_t rate_samples_ = 0;
    std::uint64_t last_sample_us_ = 0;
    std::uint64_t last_busy_us_ = 0;
    std::uint64_t burst_started_us_ = 0; // The first busy sample since the link was last idle long enough to start again.
    std::uint64_t last_growth_us_ = 0;
    std::uint64_t rtt_us_ = 100000;
    std::uint64_t bandwidth_ = 0;
    std::uint64_t measured_ = 0;
    std::uint64_t reference_ = 0;
    std::uint64_t cap_bytes_ = 0;
    std::uint64_t probe_bytes_ = 0; // The cap while the path shows no queue and the sender is held at the cap, growing until a queue shows.
    std::uint64_t probe_after_us_ = 0; // A cap just seeded or latched does not probe until a round trip has shown the queue it makes.
    std::uint64_t remembered_bandwidth_ = 0;
    std::uint64_t remembered_rtt_us_ = 0;
    std::uint64_t remembered_at_us_ = 0;
    std::uint64_t seed_bandwidth_ = 0;
    std::uint64_t seed_rtt_us_ = 0;
    std::uint64_t seeded_at_us_ = 0;
    std::uint64_t window_started_us_ = 0; // When the first round trip sample of the window was taken.
    bool window_started_ = false;
    bool active_ = false;
};

} // namespace dv::net
