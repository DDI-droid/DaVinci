#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "davinci/net/inflight_cap.hpp"

using dv::net::InflightCap;

namespace {

constexpr std::uint64_t kStepUs = 5000;

// Feeds a link whose delivery rate doubles every second up to a ceiling, as the acknowledgement stream of a sender would show it.
struct Link {
    explicit Link(double ceiling) : ceiling_(ceiling) {}

    void run(InflightCap& cap, std::uint64_t until_us, std::uint64_t rtt_us, bool busy = true) {
        for (; now_us_ < until_us; now_us_ += kStepUs) {
            const double rate = std::min(ceiling_, 1.5e6 * std::pow(2.0, double(now_us_) / 1e6));
            delivered_ += static_cast<std::uint64_t>(rate * double(kStepUs) / 1e6);
            cap.update(now_us_ + kStepUs, delivered_, rtt_us, busy, rtt_us, 0);
        }
    }

    double ceiling_;
    std::uint64_t now_us_ = 0;
    std::uint64_t delivered_ = 0;
};

// A bottleneck of the given rate with a sender that holds what the cap allows in flight, so a queue shows as a longer round trip.
struct Bottleneck {
    Bottleneck(double rate, std::uint64_t rtt_us) : rate_(rate), rtt_us_(rtt_us) {}

    void run(InflightCap& cap, std::uint64_t until_us) {
        const double rtt_s = double(rtt_us_) / 1e6;
        const double pipe = rate_ * rtt_s;
        for (; now_us_ < until_us; now_us_ += kStepUs) {
            const double in_flight = cap.active() ? double(cap.cap_bytes()) : 3 * pipe;
            const double sending = std::min(rate_, in_flight / rtt_s);
            delivered_ += static_cast<std::uint64_t>(sending * double(kStepUs) / 1e6);
            const double queue_s = std::max(0.0, in_flight - pipe) / rate_;
            cap.update(now_us_ + kStepUs, delivered_, rtt_us_, true, rtt_us_ + static_cast<std::uint64_t>(queue_s * 1e6), static_cast<std::uint64_t>(in_flight));
        }
    }

    double rate_;
    std::uint64_t rtt_us_;
    std::uint64_t now_us_ = 0;
    std::uint64_t delivered_ = 0;
};

} // namespace

TEST_CASE("inflight cap: nothing is capped while the rate still grows") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 2000000, 50000);
    CHECK_FALSE(cap.active());
    CHECK(cap.allows(std::uint64_t(1) << 40));
}

TEST_CASE("inflight cap: once the rate settles the cap is the factor times the bandwidth-delay product") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 10000000, 50000);
    REQUIRE(cap.active());
    CHECK(double(cap.bandwidth()) == doctest::Approx(12.5e6).epsilon(0.05));
    const InflightCap::Settings settings;
    const double expected = 12.5e6 * (settings.factor * 0.05 + double(settings.ack_slack_us) / 1e6);
    CHECK(double(cap.cap_bytes()) == doctest::Approx(expected).epsilon(0.06));
    CHECK(cap.allows(cap.cap_bytes() - 1));
    CHECK_FALSE(cap.allows(cap.cap_bytes()));
}

TEST_CASE("inflight cap: a long path gets a proportionally larger cap and a slow link keeps the floor") {
    InflightCap long_path;
    Link fast(12.5e6);
    fast.run(long_path, 12000000, 150000);
    REQUIRE(long_path.active());
    const InflightCap::Settings settings;
    CHECK(double(long_path.cap_bytes()) == doctest::Approx(12.5e6 * (settings.factor * 0.15 + double(settings.ack_slack_us) / 1e6)).epsilon(0.06));

    InflightCap slow;
    Link trickle(10e3);
    trickle.run(slow, 12000000, 20000);
    CHECK(slow.cap_bytes() == InflightCap::Settings{}.floor_bytes);
}

TEST_CASE("inflight cap: a new connection starts from nothing") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 10000000, 50000);
    REQUIRE(cap.active());
    cap.reset();
    CHECK_FALSE(cap.active());
    CHECK(cap.bandwidth() == 0);
}

TEST_CASE("inflight cap: a trickle while no data waits never latches a cap") {
    InflightCap cap;
    Link trickle(20e3);
    trickle.run(cap, 20000000, 50000, false);
    CHECK_FALSE(cap.active());
    CHECK(cap.bandwidth() == 0);
    CHECK(cap.allows(std::uint64_t(1) << 40));
}

TEST_CASE("inflight cap: a link that went quiet starts the next burst uncapped") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 8000000, 50000);
    REQUIRE(cap.active());
    link.run(cap, 9000000, 50000, false);
    CHECK(cap.active());
    link.run(cap, 12000000, 50000, false);
    CHECK_FALSE(cap.active());
    CHECK(cap.bandwidth() == 0);
    CHECK(cap.allows(std::uint64_t(1) << 40));
}

TEST_CASE("inflight cap: at a bottleneck the cap settles a little over the bandwidth-delay product") {
    constexpr double kRate = 6.25e6;
    constexpr std::uint64_t kRttUs = 50000;
    InflightCap cap;
    Bottleneck link(kRate, kRttUs);
    link.run(cap, 30000000);
    REQUIRE(cap.active());
    const double pipe = kRate * double(kRttUs) / 1e6;
    CHECK(double(cap.cap_bytes()) >= pipe);
    CHECK(double(cap.cap_bytes()) <= 1.3 * pipe);
}

TEST_CASE("inflight cap: a cap latched on a slow rate grows while the path shows no queue") {
    constexpr double kSlow = 0.5e6;
    constexpr double kFast = 125e6;
    constexpr std::uint64_t kRttUs = 50000;
    InflightCap cap;
    Link slow(kSlow);
    slow.run(cap, 8000000, kRttUs);
    REQUIRE(cap.active());
    REQUIRE(cap.cap_bytes() == InflightCap::Settings{}.floor_bytes);

    Bottleneck faster(kFast, kRttUs);
    faster.now_us_ = 8000000;
    faster.delivered_ = slow.delivered_;
    std::uint64_t reached_us = 0;
    while (faster.now_us_ < 20000000 && reached_us == 0) {
        faster.run(cap, faster.now_us_ + 100000);
        if (double(cap.bandwidth()) >= 0.9 * kFast) reached_us = faster.now_us_ - 8000000;
    }
    REQUIRE(reached_us != 0);
    CHECK(reached_us < 6000000);
}
