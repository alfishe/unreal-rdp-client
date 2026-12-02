// SPDX-License-Identifier: GPL-3.0-or-later
// The TLS client against an mbedtls server on loopback:
// The server runs in a child process (a thread on Windows).
// - the cipher order: AES-GCM (hardware on the CPUs this runs on) before
//   ChaCha20-Poly1305, the server taking the client's order (TLS 1.3);
//   mbedtls's own order on request (A/B);
// - the receive buffer: records that came in one burst are read with one recv,
//   and pending() counts the ones still raw in the buffer, else the connection
//   loop would wait in poll for data it already has;
// - what CredSSP binds: public_key() is the contents of the certificate's
//   SubjectPublicKey BIT STRING (not the SubjectPublicKeyInfo), and
//   cert_sha256() the SHA-256 of the certificate.
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "net/socket.h"
#include "net/tls.h"

using namespace urdpc;

namespace {

// the A/B switches, on every platform (an empty value clears one on Windows)
void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

// a self-signed certificate on a fresh P-256 key, the server's
struct Identity
{
    mbedtls_pk_context key;
    mbedtls_x509_crt crt;
    Identity()
    {
        mbedtls_pk_init(&key);
        mbedtls_x509_crt_init(&crt);
    }
    ~Identity()
    {
        mbedtls_pk_free(&key);
        mbedtls_x509_crt_free(&crt);
    }
    bool make(mbedtls_ctr_drbg_context* drbg)
    {
        if (mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) ||
            mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), mbedtls_ctr_drbg_random, drbg))
            return false;
        mbedtls_x509write_cert w;
        mbedtls_x509write_crt_init(&w);
        mbedtls_x509write_crt_set_subject_key(&w, &key);
        mbedtls_x509write_crt_set_issuer_key(&w, &key);
        mbedtls_x509write_crt_set_subject_name(&w, "CN=test");
        mbedtls_x509write_crt_set_issuer_name(&w, "CN=test");
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_validity(&w, "20250101000000", "20350101000000");
        const unsigned char serial[] = {1};
        mbedtls_x509write_crt_set_serial_raw(&w, const_cast<unsigned char*>(serial), sizeof serial);
        unsigned char buf[2048];
        const int n = mbedtls_x509write_crt_der(&w, buf, sizeof buf, mbedtls_ctr_drbg_random, drbg);
        mbedtls_x509write_crt_free(&w);
        return n > 0 && mbedtls_x509_crt_parse_der(&crt, buf + sizeof buf - n, static_cast<size_t>(n)) == 0;
    }
};

struct Result
{
    std::string cipher;
    size_t pending_after_first = 0;  // pending() after the first of the records
    bool data_ok = false;            // every record read back in order
    bool key_ok = false;             // public_key() and cert_sha256() are the server's
};

// the contents of the BIT STRING in a SubjectPublicKeyInfo, by hand
std::vector<uint8_t> subject_public_key(const uint8_t* p, size_t n)
{
    size_t i = 0;
    auto header = [&](uint8_t tag, size_t* len) {
        if (i + 2 > n || p[i] != tag)
            return false;
        size_t l = p[i + 1];
        i += 2;
        if (l & 0x80) {
            const size_t k = l & 0x7F;
            l = 0;
            for (size_t j = 0; j < k && i < n; ++j)
                l = l << 8 | p[i++];
        }
        *len = l;
        return i + l <= n;
    };
    size_t l = 0;
    if (!header(0x30, &l) || !header(0x30, &l))
        return {};
    i += l;  // the algorithm
    if (!header(0x03, &l) || l < 1 || p[i] != 0)
        return {};
    return std::vector<uint8_t>(p + i + 1, p + i + l);
}

constexpr int kRecords = 20;
constexpr size_t kRecordSize = 1000;

// a session with a server that offers all of mbedtls's ciphers and sends kRecords records at once
Result session()
{
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, nullptr, 0);
    Identity id;
    CHECK(id.make(&drbg));
    mbedtls_net_context listen, conn;
    mbedtls_net_init(&listen);
    mbedtls_net_init(&conn);
    CHECK(mbedtls_net_bind(&listen, "127.0.0.1", "0", MBEDTLS_NET_PROTO_TCP) == 0);
    sockaddr_storage a{};
    socklen_t len = sizeof a;
    getsockname(static_cast<socket_t>(listen.fd), reinterpret_cast<sockaddr*>(&a), &len);
    const uint16_t port = ntohs(reinterpret_cast<sockaddr_in*>(&a)->sin_port);

    auto serve = [&] {
        mbedtls_ssl_config conf;
        mbedtls_ssl_context ssl;
        mbedtls_ssl_config_init(&conf);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
        mbedtls_ssl_conf_own_cert(&conf, &id.crt, &id.key);
        mbedtls_ssl_setup(&ssl, &conf);
        if (mbedtls_net_accept(&listen, &conn, nullptr, 0, nullptr) == 0) {
            // as an RDP server: else Nagle holds the burst's records back until the first is
            // acknowledged, and they reach the client after the server thread ended (Linux)
            int one = 1;
            setsockopt(static_cast<socket_t>(conn.fd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                       sizeof one);
            mbedtls_ssl_set_bio(&ssl, &conn, mbedtls_net_send, mbedtls_net_recv, nullptr);
            int rc;
            while ((rc = mbedtls_ssl_handshake(&ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            }
            // the records only after the client's go: else the client's handshake may read the first
            // record on its own (the burst then comes in two reads, seen on Linux)
            unsigned char go = 0;
            while ((rc = mbedtls_ssl_read(&ssl, &go, 1)) == MBEDTLS_ERR_SSL_WANT_READ ||
                   rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            }
            std::string rec(kRecordSize, 0);
            for (int i = 0; i < kRecords; ++i) {
                rec.assign(kRecordSize, static_cast<char>('a' + i));
                mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(rec.data()), rec.size());
            }
        }
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
    };
#ifdef _WIN32
    std::thread server(serve);
#else
    // the server in a process of its own: mbedtls is built without MBEDTLS_THREADING_C (one TLS
    // session a process in urdpc), and two threads at once raced in its PSA key slots (TSan)
    const pid_t child = fork();
    if (child == 0) {
        serve();
        mbedtls_net_free(&conn);
        _exit(0);
    }
    CHECK(child > 0);
#endif
    TcpSocket sock;
    std::string err;
    CHECK(sock.connect("127.0.0.1", port, &err));
    TlsClient tls;
    const bool ok = tls.handshake(&sock, "test", &err);
    CHECK(ok);
    Result r;
    const uint8_t go = 1;
    if (ok)
        CHECK(tls.write_all(&go, 1));
    // all records are on the client's socket when the server has ended
#ifdef _WIN32
    server.join();
#else
    int status = 0;
    waitpid(child, &status, 0);
#endif
    if (ok) {
        uint8_t buf[kRecordSize];
        r.data_ok = true;
        for (int i = 0; i < kRecords; ++i) {
            size_t got = 0;
            while (got < kRecordSize) {
                const long n = tls.read_some(buf + got, kRecordSize - got);
                CHECK(n > 0);
                if (n <= 0)
                    break;
                got += static_cast<size_t>(n);
            }
            for (size_t j = 0; j < got; ++j)
                r.data_ok = r.data_ok && got == kRecordSize && buf[j] == static_cast<uint8_t>('a' + i);
            if (i == 0)
                r.pending_after_first = tls.pending();
        }
        CHECK(tls.pending() == 0);
    }
    if (ok) {
        const auto want = subject_public_key(id.crt.pk_raw.p, id.crt.pk_raw.len);
        uint8_t h[32];
        mbedtls_sha256(id.crt.raw.p, id.crt.raw.len, h, 0);
        r.key_ok = !want.empty() && tls.public_key() == want && tls.cert_sha256() == std::vector<uint8_t>(h, h + 32);
    }
    r.cipher = ok ? tls.cipher() : "";
    mbedtls_net_free(&conn);
    mbedtls_net_free(&listen);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    std::printf("cipher %s, %s, pending after the first record %zu\n", r.cipher.c_str(),
                ok ? tls.version().c_str() : err.c_str(), r.pending_after_first);
    return r;
}

}  // namespace

int main()
{
    CHECK(psa_crypto_init() == PSA_SUCCESS);
    Result r = session();
    CHECK(r.cipher.find("AES-128-GCM") != std::string::npos);
    CHECK(r.data_ok);
    CHECK(r.pending_after_first > 0);  // the other records came with the first recv
    CHECK(r.key_ok);
    set_env("URDPC_TLS_RX_BUFFER", "0");
    r = session();
    CHECK(r.data_ok);
    set_env("URDPC_TLS_RX_BUFFER", "");
    set_env("URDPC_TLS_DEFAULT_ORDER", "1");
    r = session();
    CHECK(r.cipher.find("CHACHA20") != std::string::npos);
    CHECK(r.data_ok);
    return test::result();
}
