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

    void run(InflightCap& cap, std::uint64_t until_us, std::uint64_t rtt_us) {
        for (; now_us_ < until_us; now_us_ += kStepUs) {
            const double rate = std::min(ceiling_, 1.5e6 * std::pow(2.0, double(now_us_) / 1e6));
            delivered_ += static_cast<std::uint64_t>(rate * double(kStepUs) / 1e6);
            cap.update(now_us_, delivered_, rtt_us);
        }
    }

    double ceiling_;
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

TEST_CASE("inflight cap: once the rate settles the cap is 1.25 bandwidth-delay products") {
    InflightCap cap;
    Link link(12.5e6);
    link.run(cap, 10000000, 50000);
    REQUIRE(cap.active());
    CHECK(double(cap.bandwidth()) == doctest::Approx(12.5e6).epsilon(0.05));
    const double expected = 1.25 * 12.5e6 * 0.05;
    CHECK(double(cap.cap_bytes()) == doctest::Approx(expected).epsilon(0.06));
    CHECK(cap.allows(cap.cap_bytes() - 1));
    CHECK_FALSE(cap.allows(cap.cap_bytes()));
}

TEST_CASE("inflight cap: a long path gets a proportionally larger cap and a slow link keeps the floor") {
    InflightCap long_path;
    Link fast(12.5e6);
    fast.run(long_path, 12000000, 150000);
    REQUIRE(long_path.active());
    CHECK(double(long_path.cap_bytes()) == doctest::Approx(1.25 * 12.5e6 * 0.15).epsilon(0.06));

    InflightCap slow;
    Link trickle(10e3);
    trickle.run(slow, 12000000, 20000);
    CHECK(slow.cap_bytes() == 256 * 1024);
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
