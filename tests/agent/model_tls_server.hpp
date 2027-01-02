#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>

namespace model_test {

class TlsServer {
public:
    TlsServer(const std::string& certificate_file, std::string body, bool wrong_host = false) : body_(std::move(body)) {
        EVP_PKEY_CTX* generator = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        EVP_PKEY* key = nullptr;
        X509* certificate = X509_new();
        X509_NAME* subject = X509_NAME_new();
        X509_EXTENSION* extension = nullptr;
        if (!generator || !certificate || !subject || EVP_PKEY_keygen_init(generator) <= 0 ||
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(generator, NID_X9_62_prime256v1) <= 0 || EVP_PKEY_keygen(generator, &key) <= 0)
            goto done;
        if (X509_set_version(certificate, 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1) != 1 ||
            !X509_gmtime_adj(X509_getm_notBefore(certificate), -60) || !X509_gmtime_adj(X509_getm_notAfter(certificate), 3600) ||
            X509_set_pubkey(certificate, key) != 1)
            goto done;
        if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                       reinterpret_cast<const unsigned char*>("local fixture"), -1, -1, 0) != 1 ||
            X509_set_subject_name(certificate, subject) != 1 || X509_set_issuer_name(certificate, subject) != 1)
            goto done;
        extension = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name,
                                        const_cast<char*>(wrong_host ? "IP:127.0.0.2" : "IP:127.0.0.1"));
        if (!extension || X509_add_ext(certificate, extension, -1) != 1 || X509_sign(certificate, key, EVP_sha256()) <= 0) goto done;
        context_ = SSL_CTX_new(TLS_server_method());
        if (!context_ || SSL_CTX_use_certificate(context_, certificate) != 1 || SSL_CTX_use_PrivateKey(context_, key) != 1) goto done;
        {
            FILE* file = std::fopen(certificate_file.c_str(), "wb");
            if (!file) goto done;
            const bool written = PEM_write_X509(file, certificate) == 1;
            std::fclose(file);
            if (!written) goto done;
        }
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) goto done;
        {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || listen(listener_, 4) != 0) goto done;
            socklen_t size = sizeof(address);
            if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) != 0) goto done;
            port_ = ntohs(address.sin_port);
        }
        worker_ = std::thread([this] { serve(); });
    done:
        X509_EXTENSION_free(extension);
        X509_NAME_free(subject);
        X509_free(certificate);
        EVP_PKEY_free(key);
        EVP_PKEY_CTX_free(generator);
    }

    ~TlsServer() {
        stopping_ = true;
        if (const int peer = peer_.load(); peer >= 0) shutdown(peer, SHUT_RDWR);
        if (worker_.joinable()) worker_.join();
        if (listener_ >= 0) close(listener_);
        SSL_CTX_free(context_);
    }

    TlsServer(const TlsServer&) = delete;
    TlsServer& operator=(const TlsServer&) = delete;
    bool ready() const { return port_ != 0; }
    bool received() const { return received_; }
    bool connected() const { return connected_; }
    std::string url() const { return "https://127.0.0.1:" + std::to_string(port_); }

private:
    void serve() {
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        while (!stopping_) {
            pollfd wait{listener_, POLLIN, 0};
            if (poll(&wait, 1, 50) <= 0 || !(wait.revents & POLLIN)) continue;
            const int peer = accept(listener_, nullptr, nullptr);
            if (peer < 0) return;
            peer_ = peer;
            connected_ = true;
#ifdef SO_NOSIGPIPE
            int enabled = 1;
            setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
            timeval timeout{5, 0};
            setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(peer, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            SSL* ssl = SSL_new(context_);
            if (ssl) {
                SSL_set_fd(ssl, peer);
                if (SSL_accept(ssl) == 1) {
                    char bytes[8192];
                    const int count = SSL_read(ssl, bytes, sizeof(bytes));
                    if (count > 0) {
                        received_ = true;
                        const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\nContent-Length: " +
                            std::to_string(body_.size()) + "\r\n\r\n" + body_;
                        size_t written = 0;
                        while (written < response.size()) {
                            const int sent = SSL_write(ssl, response.data() + written, int(response.size() - written));
                            if (sent <= 0) break;
                            written += size_t(sent);
                        }
                    }
                }
                SSL_free(ssl);
            }
            peer_ = -1;
            shutdown(peer, SHUT_RDWR);
            close(peer);
            return;
        }
    }

    SSL_CTX* context_ = nullptr;
    int listener_ = -1;
    unsigned port_ = 0;
    std::atomic<int> peer_{-1};
    std::atomic<bool> stopping_{false}, connected_{false}, received_{false};
    std::string body_;
    std::thread worker_;
};

} // namespace model_test
