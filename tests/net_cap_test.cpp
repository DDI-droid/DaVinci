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

// A bottleneck whose round trip shows a queue only when the acknowledgements of the bytes that met it come back, a round trip later.
struct LaggedBottleneck {
    LaggedBottleneck(double rate, std::uint64_t rtt_us) : rate_(rate), rtt_us_(rtt_us) {}

    // Returns the longest queue the cap let build, in microseconds.
    double run(InflightCap& cap, std::uint64_t until_us, bool busy = true) {
        const double rtt_s = double(rtt_us_) / 1e6;
        const double pipe = rate_ * rtt_s;
        const std::size_t lag = std::max<std::size_t>(1, rtt_us_ / kStepUs);
        double longest = 0;
        for (; now_us_ < until_us; now_us_ += kStepUs) {
            const double seen = history_.size() > lag ? history_[history_.size() - 1 - lag] : 0.0;
            cap.update(now_us_ + kStepUs, delivered_, rtt_us_, busy, rtt_us_ + static_cast<std::uint64_t>(seen * 1e6), static_cast<std::uint64_t>(in_flight_));
            in_flight_ = !busy ? 0.0 : cap.active() ? double(cap.cap_bytes()) : 3 * pipe;
            delivered_ += static_cast<std::uint64_t>(std::min(rate_, in_flight_ / rtt_s) * double(kStepUs) / 1e6);
            const double queue_s = std::max(0.0, in_flight_ - pipe) / rate_;
            longest = std::max(longest, queue_s * 1e6);
            history_.push_back(queue_s);
        }
        return longest;
    }

    double rate_;
    std::uint64_t rtt_us_;
    std::uint64_t now_us_ = 0;
    std::uint64_t delivered_ = 0;
    double in_flight_ = 0;
    std::vector<double> history_;
};

} // namespace

TEST_CASE("inflight cap: a burst that starts from what the link measured does not grow past the path before a round trip shows the result") {
    constexpr double kRate = 6.25e6;
    const InflightCap::Settings settings;
    for (const std::uint64_t rtt_us : {50000ull, 150000ull}) {
        InflightCap cap;
        LaggedBottleneck link(kRate, rtt_us);
        link.run(cap, 12000000);
        REQUIRE(cap.active());
        link.run(cap, 14500000, false);
        const double second = link.run(cap, 20000000);
        // The cap's own standing queue: the factor's quarter round trip, and the slack it keeps for acknowledgements, which come back at once here; a microsecond for rounding.
        const double allowed = (settings.factor - 1.0) * double(rtt_us) + double(settings.ack_slack_us) + 1.0;
        INFO("rtt_us=" << rtt_us << " longest_queue_us=" << second << " allowed_us=" << allowed);
        CHECK(second <= allowed);
    }
}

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

TEST_CASE("inflight cap: a link that went quiet starts its next burst capped at what it measured, and forgets that after a minute") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 8000000, 50000);
    REQUIRE(cap.active());
    const std::uint64_t measured = cap.cap_bytes();
    link.run(cap, 9000000, 50000, false);
    CHECK(cap.active());
    link.run(cap, 12000000, 50000, false);
    CHECK_FALSE(cap.active());
    CHECK(cap.bandwidth() == 0);

    link.run(cap, 12100000, 50000);
    CHECK(cap.active());
    CHECK(cap.seeded());
    CHECK(double(cap.cap_bytes()) == doctest::Approx(double(measured)).epsilon(0.08));
    CHECK_FALSE(cap.allows(cap.cap_bytes()));

    InflightCap forgetful;
    Link long_quiet(12.5e6);
    long_quiet.run(forgetful, 8000000, 50000);
    REQUIRE(forgetful.active());
    long_quiet.run(forgetful, 11000000, 50000, false);
    long_quiet.now_us_ = 80000000;
    long_quiet.run(forgetful, 80100000, 50000);
    CHECK_FALSE(forgetful.seeded());
    CHECK_FALSE(forgetful.active());
}

TEST_CASE("inflight cap: a seed from the last burst is dropped as soon as a queue shows, and the burst measures the path itself") {
    constexpr double kFirst = 25e6;
    constexpr double kSecond = 3.125e6;
    constexpr std::uint64_t kRttUs = 50000;
    InflightCap cap;
    Bottleneck wide(kFirst, kRttUs);
    wide.run(cap, 10000000);
    REQUIRE(cap.active());
    REQUIRE(double(cap.bandwidth()) > 0.8 * kFirst);
    cap.restart();

    cap.update(10000000, wide.delivered_, kRttUs, true, kRttUs, 0);
    REQUIRE(cap.seeded());
    CHECK(double(cap.cap_bytes()) > 0.8 * kFirst * double(kRttUs) / 1e6);

    Bottleneck narrow(kSecond, kRttUs);
    narrow.now_us_ = 10000000 + kStepUs;
    narrow.delivered_ = wide.delivered_;
    narrow.run(cap, 16000000);
    CHECK_FALSE(cap.seeded());
    CHECK(double(cap.bandwidth()) <= 1.3 * kSecond);
    CHECK(double(cap.cap_bytes()) <= 1.5 * kSecond * double(kRttUs) / 1e6);
}

TEST_CASE("inflight cap: the base round trip follows a path that got longer for good, instead of ratcheting the cap down") {
    constexpr double kRate = 6.25e6;
    constexpr std::uint64_t kTransportBaseUs = 20000;
    InflightCap cap;
    std::uint64_t now = 0;
    std::uint64_t delivered = 0;
    const auto run = [&](std::uint64_t until, std::uint64_t rtt) {
        for (; now < until; now += kStepUs) {
            delivered += static_cast<std::uint64_t>(kRate * double(kStepUs) / 1e6);
            cap.update(now + kStepUs, delivered, kTransportBaseUs, true, rtt, 0);
        }
    };
    run(12000000, 20000);
    REQUIRE(cap.active());
    CHECK(cap.base_rtt_us() == 20000);
    run(14000000, 80000);
    CHECK(cap.base_rtt_us() == 20000);
    run(30000000, 80000);
    CHECK(cap.base_rtt_us() == 80000);
    const InflightCap::Settings settings;
    CHECK(double(cap.cap_bytes()) == doctest::Approx(kRate * (settings.factor * 0.08 + double(settings.ack_slack_us) / 1e6)).epsilon(0.1));
    CHECK(cap.cap_bytes() > 4 * settings.floor_bytes);
}

TEST_CASE("inflight cap: a queue that starts to build while the rate ramps latches the cap before the rate has settled") {
    constexpr double kRate = 6.25e6;
    constexpr std::uint64_t kRttUs = 150000;
    InflightCap cap;
    Bottleneck link(kRate, kRttUs);
    std::uint64_t latched_us = 0;
    while (link.now_us_ < 6000000 && latched_us == 0) {
        link.run(cap, link.now_us_ + 20000);
        if (cap.active()) latched_us = link.now_us_;
    }
    REQUIRE(latched_us != 0);
    CHECK(latched_us < 1500000);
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
    CHECK(double(cap.cap_bytes()) <= 1.4 * pipe);
}

TEST_CASE("inflight cap: a cap latched on a slow rate grows while the path shows no queue") {
    constexpr double kSlow = 0.4e6;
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
