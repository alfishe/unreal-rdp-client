// SPDX-License-Identifier: GPL-3.0-or-later
#include "net/tls.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace urdpc {

struct TlsClient::Impl
{
    std::vector<int> suites;  // the configuration points into it
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    TcpSocket* sock = nullptr;
    // Received bytes not yet taken by mbedTLS: it asks for a record's 5 byte header and then its
    // body, two recv calls (and a poll before each record) per record without this buffer.
    // URDPC_TLS_RX_BUFFER=0 reads straight from the socket (A/B).
    std::vector<uint8_t> rx;
    size_t rx_pos = 0;
    size_t rx_end = 0;

    Impl()
    {
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
    }
    ~Impl()
    {
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }
};

namespace {

// mbedtls's order with AES-GCM before ChaCha20-Poly1305: the CPUs this runs
// on do AES in hardware (ARMv8 crypto, AES-NI), ChaCha20 is software (a
// tenth of the client's CPU at 20 Mbit/s); servers mostly take the client's
// order. URDPC_TLS_DEFAULT_ORDER=1: mbedtls's own order (A/B).
std::vector<int> preferred_suites()
{
    std::vector<int> v;
    if (const char* e = std::getenv("URDPC_TLS_DEFAULT_ORDER"); e && std::string_view(e) == "1")
        return v;
    const int aes_first[] = {MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
                             MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
                             MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
                             MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
                             MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
                             MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384};
    for (const int s : aes_first)
        if (mbedtls_ssl_ciphersuite_from_id(s))  // built in
            v.push_back(s);
    for (const int* s = mbedtls_ssl_list_ciphersuites(); *s; s++)
        if (std::find(v.begin(), v.end(), *s) == v.end())
            v.push_back(*s);
    v.push_back(0);
    return v;
}

std::string mbed_error(int rc)
{
    char buf[160];
    mbedtls_strerror(rc, buf, sizeof(buf));
    return buf;
}

int bio_send(void* ctx, const unsigned char* buf, size_t len)
{
    auto* s = static_cast<TcpSocket*>(ctx);
    return s->send_all(buf, len) ? static_cast<int>(len) : MBEDTLS_ERR_NET_SEND_FAILED;
}

int bio_recv(void* ctx, unsigned char* buf, size_t len)
{
    auto* s = static_cast<TcpSocket*>(ctx);
    const long k = s->recv_some(buf, len);
    if (k < 0)
        return MBEDTLS_ERR_NET_RECV_FAILED;
    return static_cast<int>(k);
}

}  // namespace

// One recv fills the buffer with as much as the socket holds; mbedTLS's small reads are served
// from it.
int TlsClient::bio_recv_buffered(void* ctx, unsigned char* buf, size_t len)
{
    auto* d = static_cast<Impl*>(ctx);
    if (d->rx_pos == d->rx_end) {
        const long k = d->sock->recv_some(d->rx.data(), d->rx.size());
        if (k < 0)
            return MBEDTLS_ERR_NET_RECV_FAILED;
        if (k == 0)
            return 0;
        d->rx_pos = 0;
        d->rx_end = static_cast<size_t>(k);
    }
    const size_t n = std::min(len, d->rx_end - d->rx_pos);
    std::memcpy(buf, d->rx.data() + d->rx_pos, n);
    d->rx_pos += n;
    return static_cast<int>(n);
}

int TlsClient::bio_send_impl(void* ctx, const unsigned char* buf, size_t len)
{
    return bio_send(static_cast<Impl*>(ctx)->sock, buf, len);
}

namespace {

}  // namespace

std::string hex(const std::vector<uint8_t>& b, char sep)
{
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < b.size(); i++) {
        if (i && sep)
            s += sep;
        s += d[b[i] >> 4];
        s += d[b[i] & 15];
    }
    return s;
}

TlsClient::TlsClient() : d_(std::make_unique<Impl>()) {}
TlsClient::~TlsClient() = default;

bool TlsClient::handshake(TcpSocket* sock, const std::string& server_name, std::string* err)
{
    auto set_err = [&](const std::string& what, int rc) {
        if (err)
            *err = what + ": " + mbed_error(rc);
        return false;
    };
    static const psa_status_t psa = psa_crypto_init();
    if (psa != PSA_SUCCESS) {
        if (err)
            *err = "psa_crypto_init failed";
        return false;
    }
    d_->sock = sock;
    static const char pers[] = "urdpc-tls";
    int rc = mbedtls_ctr_drbg_seed(&d_->drbg, mbedtls_entropy_func, &d_->entropy,
                                   reinterpret_cast<const unsigned char*>(pers), sizeof(pers) - 1);
    if (rc != 0)
        return set_err("random generator", rc);
    rc = mbedtls_ssl_config_defaults(&d_->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0)
        return set_err("TLS config", rc);
    // RDP servers present self-signed certificates; the caller pins the
    // fingerprint instead.
    mbedtls_ssl_conf_authmode(&d_->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&d_->conf, mbedtls_ctr_drbg_random, &d_->drbg);
    mbedtls_ssl_conf_min_tls_version(&d_->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    d_->suites = preferred_suites();
    if (!d_->suites.empty())
        mbedtls_ssl_conf_ciphersuites(&d_->conf, d_->suites.data());
    rc = mbedtls_ssl_setup(&d_->ssl, &d_->conf);
    if (rc != 0)
        return set_err("TLS setup", rc);
    if (!server_name.empty())
        mbedtls_ssl_set_hostname(&d_->ssl, server_name.c_str());
    const char* rxe = std::getenv("URDPC_TLS_RX_BUFFER");
    if (rxe && std::string_view(rxe) == "0") {
        mbedtls_ssl_set_bio(&d_->ssl, sock, bio_send, bio_recv, nullptr);
    } else {
        d_->rx.resize(64 * 1024);
        d_->rx_pos = d_->rx_end = 0;
        mbedtls_ssl_set_bio(&d_->ssl, d_.get(), bio_send_impl, bio_recv_buffered, nullptr);
    }
    while ((rc = mbedtls_ssl_handshake(&d_->ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE)
            return set_err("TLS handshake", rc);
    }
    const mbedtls_x509_crt* crt = mbedtls_ssl_get_peer_cert(&d_->ssl);
    if (crt) {
        cert_sha256_.resize(32);
        mbedtls_sha256(crt->raw.p, crt->raw.len, cert_sha256_.data(), 0);
        // CredSSP binds the SubjectPublicKey's contents (an RSAPublicKey, an
        // EC point), not the whole SubjectPublicKeyInfo with its algorithm
        unsigned char buf[8192];
        unsigned char* p = buf + sizeof(buf);
        const int n = mbedtls_pk_write_pubkey(&p, buf, &crt->pk);
        if (n > 0)
            public_key_.assign(p, buf + sizeof(buf));
    }
    return true;
}

bool TlsClient::write_all(const uint8_t* p, size_t n)
{
    while (n > 0) {
        const int k = mbedtls_ssl_write(&d_->ssl, p, n);
        if (k == MBEDTLS_ERR_SSL_WANT_READ || k == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (k <= 0)
            return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

long TlsClient::read_some(uint8_t* p, size_t n)
{
    for (;;) {
        const int k = mbedtls_ssl_read(&d_->ssl, p, n);
        if (k > 0)
            return k;
        if (k == 0 || k == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        if (k == MBEDTLS_ERR_SSL_WANT_READ || k == MBEDTLS_ERR_SSL_WANT_WRITE ||
            k == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            continue;
        return -1;
    }
}

size_t TlsClient::pending() const
{
    return mbedtls_ssl_get_bytes_avail(&d_->ssl) + (d_->rx_end - d_->rx_pos);
}

std::string TlsClient::version() const { return mbedtls_ssl_get_version(&d_->ssl); }

std::string TlsClient::cipher() const { return mbedtls_ssl_get_ciphersuite(&d_->ssl); }

}  // namespace urdpc
