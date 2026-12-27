#include "tls.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <picotls.h>
#include <picotls/openssl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace dv::net::quic {

static_assert(kUndecidedClose == (0x100u | PTLS_ALERT_USER_CANCELED));

struct PeerVerifier::State {
    struct Override {
        ptls_openssl_override_verify_certificate_t super;
        State* state = nullptr;
    };

    // The hook's answer for one key: asked once, kept until a handshake of that key takes it.
    struct Decision {
        bool done = false;
        bool accepted = false;
        std::chrono::steady_clock::time_point asked;
    };

    ptls_openssl_verify_certificate_t base{};
    Override override_hook{};
    PeerKeyHook hook;
    std::unordered_map<picoquic_cnx_t*, std::vector<std::byte>> keys;
    std::unordered_set<picoquic_cnx_t*> rejected;
    std::unordered_map<picoquic_cnx_t*, std::string> expected;
    std::atomic<std::uint64_t> slow_hooks{0};
    std::atomic<std::uint64_t> slowest_us{0};
    std::atomic<std::uint64_t> undecided{0};

    std::mutex lock;
    std::condition_variable asked;
    std::condition_variable answered;
    std::deque<std::pair<std::string, std::vector<std::byte>>> waiting;
    std::unordered_map<std::string, Decision> decisions;
    std::unordered_map<std::string, int> trusted;
    bool stopping = false;
    std::thread worker;

    void serve();
};

namespace {

constexpr std::uint64_t kSlowHookUs = 5000; // A key hook that takes longer holds up every connection's handshake and the whole loop.
constexpr auto kHookWait = std::chrono::microseconds(kSlowHookUs); // The most a handshake, and so the network thread, waits for the hook.
constexpr auto kDecisionKept = std::chrono::seconds(30); // How long an answer waits for the peer's next attempt.
constexpr std::size_t kWaitingKeys = 256;

// The hook's answer for a key, waiting at most a few milliseconds; a key it has not answered yet is refused for now, and the peer dials again.
int decide(PeerVerifier::State& state, const std::string& fingerprint, std::vector<std::byte> key) {
    const auto now = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> guard(state.lock);
    for (auto it = state.decisions.begin(); it != state.decisions.end();) {
        if (now - it->second.asked > kDecisionKept) it = state.decisions.erase(it);
        else ++it;
    }
    auto found = state.decisions.find(fingerprint);
    if (found == state.decisions.end()) {
        if (state.waiting.size() >= kWaitingKeys) {
            state.undecided.fetch_add(1);
            return PTLS_ALERT_USER_CANCELED;
        }
        found = state.decisions.emplace(fingerprint, PeerVerifier::State::Decision{false, false, now}).first;
        state.waiting.emplace_back(fingerprint, std::move(key));
        state.asked.notify_one();
    }
    state.answered.wait_until(guard, now + kHookWait, [&] { return found->second.done; });
    if (!found->second.done) {
        state.undecided.fetch_add(1);
        return PTLS_ALERT_USER_CANCELED;
    }
    const bool accepted = found->second.accepted;
    state.decisions.erase(found);
    return accepted ? 0 : PTLS_ALERT_BAD_CERTIFICATE;
}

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
    const std::string fingerprint = dv::net::key_fingerprint(std::span<const std::byte>(key));
    bool trusted = false;
    {
        std::lock_guard<std::mutex> guard(state.lock);
        trusted = state.trusted.count(fingerprint) != 0;
    }
    const int verdict = trusted ? 0 : decide(state, fingerprint, key);
    if (verdict == PTLS_ALERT_BAD_CERTIFICATE) state.rejected.insert(connection);
    if (verdict != 0) return verdict;
    state.keys[connection] = std::move(key);
    return 0;
}

} // namespace

// The key thread: asks the hook about one key at a time, so a slow hook holds up no handshake past the wait.
void PeerVerifier::State::serve() {
    std::unique_lock<std::mutex> guard(lock);
    for (;;) {
        asked.wait(guard, [&] { return stopping || !waiting.empty(); });
        if (stopping) return;
        auto [fingerprint, key] = std::move(waiting.front());
        waiting.pop_front();
        guard.unlock();
        const auto begun = std::chrono::steady_clock::now();
        const bool accepted = hook && hook(std::span<const std::byte>(key));
        const std::uint64_t took = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begun).count());
        if (took > kSlowHookUs) slow_hooks.fetch_add(1);
        if (took > slowest_us.load()) slowest_us.store(took);
        guard.lock();
        const auto found = decisions.find(fingerprint);
        if (found != decisions.end()) {
            found->second.done = true;
            found->second.accepted = accepted;
            found->second.asked = std::chrono::steady_clock::now();
        }
        answered.notify_all();
    }
}

PeerVerifier::PeerVerifier(PeerKeyHook hook) : state_(new State()) {
    state_->hook = std::move(hook);
    X509_STORE* store = X509_STORE_new();
    ptls_openssl_init_verify_certificate(&state_->base, store);
    X509_STORE_free(store);
    state_->override_hook.super.cb = judge;
    state_->override_hook.state = state_.get();
    state_->base.override_callback = &state_->override_hook.super;
    state_->worker = std::thread([state = state_.get()] { state->serve(); });
}

PeerVerifier::~PeerVerifier() {
    {
        std::lock_guard<std::mutex> guard(state_->lock);
        state_->stopping = true;
    }
    state_->asked.notify_all();
    state_->worker.join();
    ptls_openssl_dispose_verify_certificate(&state_->base);
}

ptls_verify_certificate_t* PeerVerifier::verifier() { return &state_->base.super; }

void PeerVerifier::expect(picoquic_cnx_t* connection, const std::string& fingerprint) { state_->expected[connection] = fingerprint; }

void PeerVerifier::trust(const std::string& fingerprint) {
    std::lock_guard<std::mutex> guard(state_->lock);
    ++state_->trusted[fingerprint];
}

void PeerVerifier::untrust(const std::string& fingerprint) {
    std::lock_guard<std::mutex> guard(state_->lock);
    const auto found = state_->trusted.find(fingerprint);
    if (found != state_->trusted.end() && --found->second <= 0) state_->trusted.erase(found);
}

bool PeerVerifier::take_key(picoquic_cnx_t* connection, std::vector<std::byte>& key) {
    const auto found = state_->keys.find(connection);
    if (found == state_->keys.end()) return false;
    key = std::move(found->second);
    state_->keys.erase(found);
    return true;
}

std::uint64_t PeerVerifier::slow_hooks() const { return state_->slow_hooks.load(); }

std::uint64_t PeerVerifier::slowest_hook_us() const { return state_->slowest_us.load(); }

std::uint64_t PeerVerifier::undecided() const { return state_->undecided.load(); }

bool PeerVerifier::take_rejection(picoquic_cnx_t* connection) { return state_->rejected.erase(connection) != 0; }

void PeerVerifier::forget(picoquic_cnx_t* connection) {
    state_->keys.erase(connection);
    state_->rejected.erase(connection);
    state_->expected.erase(connection);
}

std::string certificate_key(const std::string& certificate_file) {
    FILE* file = std::fopen(certificate_file.c_str(), "r");
    if (file == nullptr) return {};
    X509* certificate = PEM_read_X509(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    if (certificate == nullptr) return {};
    unsigned char* der = nullptr;
    const int length = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(certificate), &der);
    std::string fingerprint;
    if (length > 0 && der != nullptr)
        fingerprint = dv::net::key_fingerprint(std::span<const std::byte>(reinterpret_cast<const std::byte*>(der), static_cast<std::size_t>(length)));
    OPENSSL_free(der);
    X509_free(certificate);
    return fingerprint;
}

std::optional<ResetSeed> reset_seed(const std::string& key_file, std::uint16_t port) {
    const std::string label = "davinci stateless reset, port " + std::to_string(port);
    FILE* file = std::fopen(key_file.c_str(), "r");
    if (file == nullptr) return {};
    EVP_PKEY* key = PEM_read_PrivateKey(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    if (key == nullptr) return {};
    unsigned char* der = nullptr;
    const int length = i2d_PrivateKey(key, &der);
    EVP_PKEY_free(key);
    if (length <= 0) return {};
    unsigned char digest[SHA256_DIGEST_LENGTH];
    const bool made = HMAC(EVP_sha256(), der, length, reinterpret_cast<const unsigned char*>(label.data()), label.size(), digest, nullptr) != nullptr;
    OPENSSL_clear_free(der, static_cast<std::size_t>(length));
    if (!made) return {};
    ResetSeed seed;
    std::copy_n(digest, seed.size(), seed.begin());
    return seed;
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
