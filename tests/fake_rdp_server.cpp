// SPDX-License-Identifier: GPL-3.0-or-later
// A small RDP server for integration tests of urdpc's connection handling
// (tests/integration/reconnect.sh, scaled_output.sh, unattended.sh): TLS without NLA, no login check, a
// desktop of one colour that changes ten times a second. A process for each
// connection. POSIX only.
//
// usage: fake_rdp_server PORT CERT.pem KEY.pem [END_AFTER_MS HOW]
//   HOW: close  the server closes the connection (FIN)
//        reset  its system resets it (RST)
//        other  "another connection took over the session", then closed
//        denied "the server denied the connection" (a refused login), then closed
//        silent accepts and never says anything
//        scaled=STREAM.h264  surfaces mapped to targets of another size
//               (scaled_scene() below; END_AFTER_MS is not used)
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "check.h"
#include "codec/h264.h"
#include "fake_server.h"
#include "proto/gfx.h"
#include "proto/mcs.h"
#include "proto/x224.h"

using namespace urdpc;

namespace {

constexpr uint16_t kUser = 1007, kIo = 1003;
constexpr uint32_t kShare = 0x103EA;
constexpr uint8_t kGfxId = 3;
constexpr uint16_t kWidth = 800, kHeight = 600;

long now_ms()
{
    using namespace std::chrono;
    return static_cast<long>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Connection
{
    mbedtls_net_context net;
    mbedtls_ssl_context* ssl;
    bool tls = false;
    Bytes in;
    std::vector<uint16_t> channels;
    uint16_t dvc = 0;
    const char* step = "the connection request";  // what start() is at

    bool send(ByteView b)
    {
        while (!b.empty()) {
            const int n = tls ? mbedtls_ssl_write(ssl, b.data(), b.size()) : mbedtls_net_send(&net, b.data(), b.size());
            if (n <= 0)
                return false;
            b = b.subspan(static_cast<size_t>(n));
        }
        return true;
    }
    // one client PDU; empty: the connection is over
    Bytes read()
    {
        for (;;) {
            const auto len = frame_length(in);
            if (!len)
                return {};
            if (*len && *len <= in.size()) {
                Bytes f(in.begin(), in.begin() + static_cast<ptrdiff_t>(*len));
                in.erase(in.begin(), in.begin() + static_cast<ptrdiff_t>(*len));
                return f;
            }
            uint8_t b[4096];
            const int n = tls ? mbedtls_ssl_read(ssl, b, sizeof b) : mbedtls_net_recv(&net, b, sizeof b);
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;
            if (n <= 0)
                return {};
            in.insert(in.end(), b, b + n);
        }
    }
    bool io(ByteView pdu) { return send(fake::send_data_indication(kIo, pdu)); }
    bool dynamic(ByteView msg) { return send(fake::send_data_indication(dvc, fake::channel_message(msg))); }
    bool gfx(const std::vector<Bytes>& pdus)
    {
        Writer m;
        for (const uint8_t b : {uint8_t{0x30}, kGfxId, uint8_t{0xE0}, uint8_t{0x04}})
            m.u8(b);
        for (const auto& p : pdus)
            m.bytes(p);
        return dynamic(m.data());
    }

    // the channels the client asks for (CS_NET of its Connect Initial)
    void take_channels(const Bytes& f)
    {
        for (size_t i = 0; i + 8 <= f.size(); i++) {
            if (f[i] != 0x03 || f[i + 1] != 0xC0)
                continue;
            const size_t n = f[i + 4];
            if (f[i + 5] || f[i + 6] || f[i + 7] || static_cast<size_t>(f[i + 2] | f[i + 3] << 8) != 8 + 12 * n ||
                i + 8 + 12 * n > f.size())
                continue;
            for (size_t c = 0; c < n; c++) {
                channels.push_back(static_cast<uint16_t>(1004 + c));
                if (std::memcmp(f.data() + i + 8 + 12 * c, "drdynvc", 7) == 0)
                    dvc = channels.back();
            }
            return;
        }
    }

    // until the desktop shows
    bool start(bool (*handshake)(mbedtls_ssl_context*))
    {
        if (read().empty() || !send(fake::connection_confirm(kProtocolSsl)) || !handshake(ssl))
            return false;
        step = "the channel list";
        tls = true;
        const Bytes initial = read();
        take_channels(initial);
        if (!dvc)
            return false;
        fake::ServerBlocks sb;
        sb.io = kIo;
        sb.channels = channels;
        if (!send(x224_data(fake::connect_response_payload(fake::server_blocks(sb)))))
            return false;
        step = "attaching the user";
        if (read().empty() || read().empty() || !send(fake::attach_user_confirm(kUser)))  // erect domain, attach user
            return false;
        step = "joining the channels";
        for (size_t i = 0; i < channels.size() + 2; i++) {
            const Bytes j = read();
            if (j.size() < 12 || !send(fake::channel_join_confirm(kUser, static_cast<uint16_t>(j[10] << 8 | j[11]))))
                return false;
        }
        step = "the login";
        if (read().empty() || !io(fake::license_valid_client()) || !io(fake::demand_active(kShare, kWidth, kHeight)))
            return false;
        step = "the activation";
        for (int i = 0; i < 5; i++)  // confirm active, synchronize, control twice, font list
            if (read().empty())
                return false;
        step = "the graphics";
        Writer create;
        create.u8(0x10);
        create.u8(kGfxId);
        create.bytes(kGfxChannelName, std::strlen(kGfxChannelName) + 1);
        return io(fake::font_map(kShare)) && dynamic(test::from_hex("50000200 0000 0000 0000 0000")) &&
               dynamic(create.data()) &&
               gfx({fake::gfx_pdu(kGfxCapsConfirm, test::from_hex("0107 0a00 04000000 00000000"))}) &&
               gfx({fake::gfx_pdu(kGfxResetGraphics, test::from_hex("20030000 58020000 01000000 00000000 00000000 "
                                                                    "1f030000 57020000 01000000")),
                    fake::gfx_pdu(kGfxCreateSurface, test::from_hex("0100 2003 5802 20")),
                    fake::gfx_pdu(kGfxMapSurfaceToOutput, test::from_hex("0100 0000 00000000 00000000"))});
    }

    bool frame(uint32_t id)
    {
        Writer start, fill, end;
        start.u32le(0);
        start.u32le(id);
        fill.u16le(1);
        fill.u32le(0xFF000000u | (id * 5 & 0xFF) << 8 | 0x40);
        fill.u16le(1);
        for (const uint16_t v : {uint16_t{0}, uint16_t{0}, kWidth, kHeight})
            fill.u16le(v);
        end.u32le(id);
        return gfx({fake::gfx_pdu(kGfxStartFrame, start.data()), fake::gfx_pdu(kGfxSolidFill, fill.data()),
                    fake::gfx_pdu(kGfxEndFrame, end.data())});
    }
};

// ---- scaled=STREAM: MAP_SURFACE_TO_SCALED_OUTPUT ([MS-RDPEGFX] 2.2.2.22) ----
// tests/integration/check_scaled.py knows this scene. Three phases of three
// seconds each, over and over; the marker's colour says which one is shown.

Bytes create_surface(uint16_t id, uint16_t w, uint16_t h)
{
    Writer b;
    for (const uint16_t v : {id, w, h})
        b.u16le(v);
    b.u8(0x20);
    return fake::gfx_pdu(kGfxCreateSurface, b.data());
}

Bytes map_plain(uint16_t id, uint32_t x, uint32_t y)
{
    Writer b;
    b.u16le(id);
    b.u16le(0);
    b.u32le(x);
    b.u32le(y);
    return fake::gfx_pdu(kGfxMapSurfaceToOutput, b.data());
}

Bytes map_scaled(uint16_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    Writer b;
    b.u16le(id);
    b.u16le(0);
    for (const uint32_t v : {x, y, w, h})
        b.u32le(v);
    return fake::gfx_pdu(kGfxMapSurfaceToScaledOutput, b.data());
}

Bytes solid(uint16_t id, uint32_t bgra, GfxRect at)
{
    Writer b;
    b.u16le(id);
    b.u32le(bgra);
    b.u16le(1);
    for (const uint16_t v : {at.left, at.top, at.right, at.bottom})
        b.u16le(v);
    return fake::gfx_pdu(kGfxSolidFill, b.data());
}

Bytes avc420(uint16_t id, uint16_t w, uint16_t h, const Bytes& unit)
{
    Writer b;
    b.u16le(id);
    b.u16le(kCodecAvc420);
    b.u8(0x20);
    for (const uint16_t v : {uint16_t{0}, uint16_t{0}, w, h})
        b.u16le(v);
    b.u32le(static_cast<uint32_t>(4 + 8 + 2 + unit.size()));
    b.u32le(1);  // one region: all of it
    for (const uint16_t v : {uint16_t{0}, uint16_t{0}, w, h})
        b.u16le(v);
    b.u8(22);
    b.u8(100);
    b.bytes(unit);
    return fake::gfx_pdu(kGfxWireToSurface1, b.data());
}

constexpr uint16_t kQuarters = 1, kVideo = 2, kVideoScaled = 3, kMarker = 4, kLeft = 5, kRight = 6;
constexpr uint16_t kVideoW = 176, kVideoH = 144;

// where the scaled surfaces are in a phase
std::vector<Bytes> maps(int phase)
{
    if (phase == 0)
        return {map_scaled(kQuarters, 20, 20, 360, 180), map_scaled(kVideoScaled, 220, 300, 352, 288)};
    if (phase == 1)
        return {map_scaled(kQuarters, 500, 30, 40, 30), map_scaled(kVideoScaled, 220, 300, 528, 144)};
    return {map_plain(kQuarters, 20, 20), map_scaled(kVideoScaled, 220, 300, 88, 72)};
}

bool scaled_scene(Connection& c, const std::string& stream, uint32_t id)
{
    const int phase = static_cast<int>((id - 1) / 30 % 3);
    const bool turn = (id - 1) % 30 == 0;
    std::vector<Bytes> pdus;
    if (id == 1) {
        pdus = {fake::gfx_pdu(kGfxDeleteSurface, test::from_hex("0100")), create_surface(kQuarters, 80, 60),
                create_surface(kVideo, kVideoW, kVideoH), create_surface(kVideoScaled, kVideoW, kVideoH),
                create_surface(kMarker, 20, 20), create_surface(kLeft, 30, 30), create_surface(kRight, 30, 30),
                map_plain(kVideo, 20, 300), map_plain(kMarker, 770, 570),
                map_scaled(kLeft, 600, 20, 75, 101), map_scaled(kRight, 675, 20, 75, 101)};
    }
    const std::vector<Bytes> moved = turn ? maps(phase) : std::vector<Bytes>{};
    // both ways a server may do it: before the frame, and inside it
    if (phase != 2)
        pdus.insert(pdus.end(), moved.begin(), moved.end());
    Writer start, end;
    start.u32le(0);
    start.u32le(id);
    end.u32le(id);
    pdus.push_back(fake::gfx_pdu(kGfxStartFrame, start.data()));
    if (id == 1) {
        Bytes file;
        if (FILE* f = std::fopen(stream.c_str(), "rb")) {
            uint8_t b[4096];
            for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;)
                file.insert(file.end(), b, b + n);
            std::fclose(f);
        }
        const auto units = split_access_units(file);
        if (units.empty()) {
            std::printf("no pictures in %s\n", stream.c_str());
            return false;
        }
        for (const uint16_t s : {kVideo, kVideoScaled})
            pdus.push_back(avc420(s, kVideoW, kVideoH, Bytes(units[0].begin(), units[0].end())));
        pdus.push_back(solid(kQuarters, 0xFFFF0000, {0, 0, 40, 30}));
        pdus.push_back(solid(kQuarters, 0xFF00FF00, {40, 0, 80, 30}));
        pdus.push_back(solid(kQuarters, 0xFF0000FF, {0, 30, 40, 60}));
        pdus.push_back(solid(kQuarters, 0xFFFFFFFF, {40, 30, 80, 60}));
        pdus.push_back(solid(kLeft, 0xFF808080, {0, 0, 30, 30}));
        pdus.push_back(solid(kRight, 0xFF808080, {0, 0, 30, 30}));
    }
    if (phase == 2)
        pdus.insert(pdus.end(), moved.begin(), moved.end());
    constexpr uint32_t kMarks[] = {0xFFFFFF00, 0xFF00FFFF, 0xFFFF00FF};
    pdus.push_back(solid(kMarker, kMarks[phase], {0, 0, 20, 20}));
    pdus.push_back(fake::gfx_pdu(kGfxEndFrame, end.data()));
    return c.gfx(pdus);
}

bool handshake(mbedtls_ssl_context* ssl)
{
    int rc;
    while ((rc = mbedtls_ssl_handshake(ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
    }
    if (rc)
        std::printf("TLS: error -0x%04x\n", static_cast<unsigned>(-rc));
    return rc == 0;
}

void serve(Connection& c, int number, long end_after, const std::string& how, pid_t parent)
{
    if (how == "silent") {
        // until the client goes, or the server itself: a process left behind
        // waited for ever
        while (getppid() == parent) {
            pollfd p{c.net.fd, POLLIN, 0};
            uint8_t b[4096];
            if (poll(&p, 1, 500) > 0 && recv(c.net.fd, b, sizeof b, 0) <= 0)
                break;
        }
        return;
    }
    if (!c.start(handshake)) {
        std::printf("connection %d: failed at %s\n", number, c.step);
        return;
    }
    std::printf("connection %d: desktop up\n", number);
    const long t0 = now_ms();
    for (uint32_t id = 1; getppid() == parent; id++) {
        if (how.rfind("scaled=", 0) == 0 ? !scaled_scene(c, how.substr(7), id) : !c.frame(id))
            break;
        const long next = t0 + 100 * static_cast<long>(id);
        while (now_ms() < next) {
            pollfd p{c.net.fd, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(std::max(1l, next - now_ms()))) > 0) {
                uint8_t b[4096];
                if (mbedtls_ssl_read(c.ssl, b, sizeof b) <= 0) {
                    std::printf("connection %d: ended by the client\n", number);
                    return;
                }
            }
        }
        if (end_after && now_ms() - t0 >= end_after) {
            std::printf("connection %d: ended by the server (%s)\n", number, how.c_str());
            if (how == "reset") {
                linger l{1, 0};
                setsockopt(c.net.fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
            } else if (how == "other") {
                (void)c.io(fake::share_data(kShare, 0x2F, test::from_hex("05000000")));  // Set Error Info
            } else if (how == "denied") {
                (void)c.io(fake::share_data(kShare, 0x2F, test::from_hex("07000000")));
            }
            return;
        }
    }
    std::printf("connection %d: lost\n", number);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 4 && argc != 6) {
        std::fprintf(stderr, "usage: %s PORT CERT KEY [END_AFTER_MS close|reset|other|denied|silent|scaled=STREAM]\n", argv[0]);
        return 2;
    }
    const long end_after = argc == 6 ? std::atol(argv[4]) : 0;
    const std::string how = argc == 6 ? argv[5] : "";
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    psa_crypto_init();
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    mbedtls_net_context listener;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&key);
    mbedtls_net_init(&listener);
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, nullptr, 0) ||
        mbedtls_x509_crt_parse_file(&crt, argv[2]) ||
        mbedtls_pk_parse_keyfile(&key, argv[3], nullptr, mbedtls_ctr_drbg_random, &drbg) ||
        mbedtls_net_bind(&listener, "127.0.0.1", argv[1], MBEDTLS_NET_PROTO_TCP)) {
        std::fprintf(stderr, "cannot start (port, certificate, key)\n");
        return 1;
    }
    std::printf("listening\n");
    for (int n = 1;; n++) {
        Connection c;
        mbedtls_net_init(&c.net);
        if (mbedtls_net_accept(&listener, &c.net, nullptr, 0, nullptr))
            return 1;
        std::printf("connection %d: accepted\n", n);
        const pid_t parent = getpid();
        if (fork() == 0) {
            close(listener.fd);  // mbedtls_net_free() would shut it down for both processes
            const unsigned char salt[] = {static_cast<unsigned char>(n)};
            mbedtls_ctr_drbg_reseed(&drbg, salt, sizeof salt);
            mbedtls_ssl_config conf;
            mbedtls_ssl_context ssl;
            mbedtls_ssl_config_init(&conf);
            mbedtls_ssl_init(&ssl);
            mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT);
            mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
            mbedtls_ssl_conf_own_cert(&conf, &crt, &key);
            mbedtls_ssl_setup(&ssl, &conf);
            mbedtls_ssl_set_bio(&ssl, &c.net, mbedtls_net_send, mbedtls_net_recv, nullptr);
            c.ssl = &ssl;
            serve(c, n, end_after, how, parent);
            std::fflush(nullptr);
            _exit(0);
        }
        close(c.net.fd);
    }
}
