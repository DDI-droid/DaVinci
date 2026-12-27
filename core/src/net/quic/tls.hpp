#pragma once

#include <picoquic.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net::quic {

inline constexpr std::uint64_t kUndecidedClose = 0x100 | 90; // A handshake refused with TLS user_canceled: the key hook had not answered yet.

// Hands the public key of a peer's certificate to the hook, which alone decides whether the peer is accepted.
class PeerVerifier {
public:
    explicit PeerVerifier(PeerKeyHook hook);
    ~PeerVerifier();
    PeerVerifier(const PeerVerifier&) = delete;
    PeerVerifier& operator=(const PeerVerifier&) = delete;

    ptls_verify_certificate_t* verifier();
    // The hex SHA-256 of the key a connection's peer must have; a peer with another key is refused before this side shows its own certificate.
    void expect(picoquic_cnx_t* connection, const std::string& fingerprint);
    // A key the upper stack reaches, accepted without asking the hook, from any thread; each trust is ended by one untrust.
    void trust(const std::string& fingerprint);
    void untrust(const std::string& fingerprint);
    // The key the hook accepted for a connection, once.
    bool take_key(picoquic_cnx_t* connection, std::vector<std::byte>& key);
    // Whether the hook refused the connection's peer, once.
    bool take_rejection(picoquic_cnx_t* connection);
    void forget(picoquic_cnx_t* connection);
    // How many times the hook took more than a few milliseconds, the longest it took, and the handshakes refused because it had not answered yet.
    std::uint64_t slow_hooks() const;
    std::uint64_t slowest_hook_us() const;
    std::uint64_t undecided() const;

    struct State;

private:
    std::unique_ptr<State> state_;
};

// The hex SHA-256 of the public key in a PEM certificate file, or empty when it cannot be read.
std::string certificate_key(const std::string& certificate_file);

// Signs a stack's stateless resets: made one way from its private key and its port, so a restart keeps it and no two boards share it.
using ResetSeed = std::array<std::uint8_t, PICOQUIC_RESET_SECRET_SIZE>;
std::optional<ResetSeed> reset_seed(const std::string& key_file, std::uint16_t port);

} // namespace dv::net::quic
