#include "tls.hpp"

#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <picotls.h>
#include <picotls/openssl.h>

#include <unordered_map>
#include <unordered_set>

namespace dv::net::quic {

struct PeerVerifier::State {
    struct Override {
        ptls_openssl_override_verify_certificate_t super;
        State* state = nullptr;
    };

    ptls_openssl_verify_certificate_t base{};
    Override override_hook{};
    PeerKeyHook hook;
    std::unordered_map<picoquic_cnx_t*, std::vector<std::byte>> keys;
    std::unordered_set<picoquic_cnx_t*> rejected;
    std::unordered_map<picoquic_cnx_t*, std::string> expected;
};

namespace {

int judge(ptls_openssl_override_verify_certificate_t* self, ptls_t* tls, int ret, int, X509* cert, STACK_OF(X509) *) {
    PeerVerifier::State& state = *reinterpret_cast<PeerVerifier::State::Override*>(self)->state;
    if (cert == nullptr) return ret != 0 ? ret : PTLS_ALERT_CERTIFICATE_REQUIRED;
    unsigned char* der = nullptr;
    const int length = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &der);
    if (length <= 0 || der == nullptr) return PTLS_ALERT_BAD_CERTIFICATE;
    const auto* begin = reinterpret_cast<const std::byte*>(der);
    std::vector<std::byte> key(begin, begin + length);
    OPENSSL_free(der);
    auto* connection = static_cast<picoquic_cnx_t*>(*ptls_get_data_ptr(tls));
    const auto pinned = state.expected.find(connection);
    if (pinned != state.expected.end() && dv::net::key_fingerprint(std::span<const std::byte>(key)) != pinned->second) {
        state.rejected.insert(connection);
        return PTLS_ALERT_BAD_CERTIFICATE;
    }
    if (!state.hook || !state.hook(std::span<const std::byte>(key))) {
        state.rejected.insert(connection);
        return PTLS_ALERT_BAD_CERTIFICATE;
    }
    state.keys[connection] = std::move(key);
    return 0;
}

} // namespace

PeerVerifier::PeerVerifier(PeerKeyHook hook) : state_(new State()) {
    state_->hook = std::move(hook);
    X509_STORE* store = X509_STORE_new();
    ptls_openssl_init_verify_certificate(&state_->base, store);
    X509_STORE_free(store);
    state_->override_hook.super.cb = judge;
    state_->override_hook.state = state_.get();
    state_->base.override_callback = &state_->override_hook.super;
}

PeerVerifier::~PeerVerifier() { ptls_openssl_dispose_verify_certificate(&state_->base); }

ptls_verify_certificate_t* PeerVerifier::verifier() { return &state_->base.super; }

void PeerVerifier::expect(picoquic_cnx_t* connection, const std::string& fingerprint) { state_->expected[connection] = fingerprint; }

bool PeerVerifier::take_key(picoquic_cnx_t* connection, std::vector<std::byte>& key) {
    const auto found = state_->keys.find(connection);
    if (found == state_->keys.end()) return false;
    key = std::move(found->second);
    state_->keys.erase(found);
    return true;
}

bool PeerVerifier::take_rejection(picoquic_cnx_t* connection) { return state_->rejected.erase(connection) != 0; }

void PeerVerifier::forget(picoquic_cnx_t* connection) {
    state_->keys.erase(connection);
    state_->rejected.erase(connection);
    state_->expected.erase(connection);
}

} // namespace dv::net::quic

namespace dv::net {

std::string key_fingerprint(std::span<const std::byte> key) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(key.data()), key.size(), digest);
    static const char hex[] = "0123456789abcdef";
    std::string text;
    for (unsigned char byte : digest) {
        text.push_back(hex[byte >> 4]);
        text.push_back(hex[byte & 15]);
    }
    return text;
}

} // namespace dv::net
