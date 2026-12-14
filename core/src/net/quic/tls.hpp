#pragma once

#include <picoquic.h>

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net::quic {

// Hands the public key of a peer's certificate to the hook, which alone decides whether the peer is accepted.
class PeerVerifier {
public:
    explicit PeerVerifier(PeerKeyHook hook);
    ~PeerVerifier();
    PeerVerifier(const PeerVerifier&) = delete;
    PeerVerifier& operator=(const PeerVerifier&) = delete;

    ptls_verify_certificate_t* verifier();
    // The key the hook accepted for a connection, once.
    bool take_key(picoquic_cnx_t* connection, std::vector<std::byte>& key);
    // Whether the hook refused the connection's peer, once.
    bool take_rejection(picoquic_cnx_t* connection);
    void forget(picoquic_cnx_t* connection);

    struct State;

private:
    std::unique_ptr<State> state_;
};

// The SHA-256 of a public key, as the hex that an endpoint's pin carries.
std::string key_fingerprint(std::span<const std::byte> key);

} // namespace dv::net::quic
