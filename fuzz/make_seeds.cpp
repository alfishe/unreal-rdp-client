// SPDX-License-Identifier: GPL-3.0-or-later
// Writes seed corpora for the fuzz targets: valid messages of every kind,
// built with the scripted server, so fuzzing starts from deep states.
// usage: urdpc-make-seeds DIR   (creates DIR/<target>/seed-N)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>

#include "check.h"
#include "codec/canvas.h"
#include "codec/nscodec.h"
#include "codec/planar.h"
#include "codec/progressive.h"
#include "fake_server.h"
#include "proto/disp.h"
#include "proto/rdpsnd.h"
#include "proto/dvc.h"
#include "proto/fastpath.h"
#include "proto/gfx.h"
#include "proto/rdp.h"
#include "proto/zgfx.h"

using namespace urdpc;
namespace fs = std::filesystem;

namespace {

fs::path g_root;

void seed(const char* target, const Bytes& b)
{
    static std::map<std::string, int> count;
    const fs::path dir = g_root / target;
    fs::create_directories(dir);
    const fs::path f = dir / ("seed-" + std::to_string(count[target]++));
    FILE* fp = std::fopen(f.string().c_str(), "wb");
    if (!fp) {
        std::perror(f.string().c_str());
        std::exit(1);
    }
    std::fwrite(b.data(), 1, b.size(), fp);
    std::fclose(fp);
}

Bytes cat(std::initializer_list<Bytes> parts)
{
    Bytes all;
    for (const auto& p : parts)
        all.insert(all.end(), p.begin(), p.end());
    return all;
}

Bytes payload(const Bytes& frame) { return Bytes(frame.begin() + 7, frame.end()); }  // TPKT + X.224 DT

Bytes fp_update(uint8_t code, const Bytes& data)
{
    Writer w;
    w.u8(0);
    w.u16be(static_cast<uint16_t>((6 + data.size()) | 0x8000));
    w.u8(code);
    w.u16le(static_cast<uint16_t>(data.size()));
    w.bytes(data);
    return w.take();
}

Bytes color_pointer(uint16_t w, uint16_t h)
{
    const size_t stride = (w * 3u + 1) & ~1u;
    const size_t and_stride = ((w + 15) / 16) * 2u;
    Writer p;
    p.u16le(1);
    p.u16le(0);
    p.u16le(0);
    p.u16le(w);
    p.u16le(h);
    p.u16le(static_cast<uint16_t>(and_stride * h));
    p.u16le(static_cast<uint16_t>(stride * h));
    p.zeros(stride * h);
    p.zeros(and_stride * h);
    return p.take();
}

Bytes gfx_pdus()
{
    auto h = [](const char* x) {
        Bytes b;
        for (size_t i = 0; x[i] && x[i + 1]; i += 2) {
            if (x[i] == ' ') {
                i--;
                continue;
            }
            b.push_back(static_cast<uint8_t>(std::stoi(std::string(x + i, 2), nullptr, 16)));
        }
        return b;
    };
    return cat({fake::gfx_pdu(kGfxResetGraphics, h("00050000d002000001000000000000000000000000ff040000cf02000001000000")),
                fake::gfx_pdu(kGfxCreateSurface, h("0100800738042000")),
                fake::gfx_pdu(kGfxMapSurfaceToOutput, h("010000001000000020000000")),
                fake::gfx_pdu(kGfxStartFrame, h("0000000007000000")),
                fake::gfx_pdu(kGfxWireToSurface1, h("01000b00200000000040004000 13000000"
                                                    "01000000000000004000400016640000000167")),
                fake::gfx_pdu(kGfxSolidFill, h("0100ff000000010000000000100010 00")),
                fake::gfx_pdu(kGfxSurfaceToSurface, h("010002000000000010001000010020002000")),
                fake::gfx_pdu(kGfxSurfaceToCache, h("0100010000000200000003000000000010001000")),
                fake::gfx_pdu(kGfxCacheToSurface, h("030001000100100010 00")),
                fake::gfx_pdu(kGfxEvictCacheEntry, h("0300")),
                fake::gfx_pdu(kGfxEndFrame, h("07000000"))});
}

// A graphics message for the client: DVC data on channel 3, ZGFX wrapped.
Bytes gfx_message(const Bytes& pdus, bool compress)
{
    ZgfxEncoder e(compress);
    const Bytes z = e.compress(pdus);
    Writer m;
    m.u8(0x30);
    m.u8(3);
    m.bytes(z);
    return fake::send_data_indication(1004, fake::channel_message(m.data()));
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    g_root = argv[1];
    const uint32_t share = 0x103EA;
    const Bytes conn_resp = urdpc::x224_data(fake::connect_response_payload(fake::server_blocks({})));

    // x224
    seed("x224", fake::connection_confirm(kProtocolSsl));
    seed("x224", fake::connection_confirm(kProtocolRdp));
    seed("x224", conn_resp);
    seed("x224", fake::attach_user_confirm(1007));
    seed("x224", Bytes{0x03, 0x00, 0x00, 0x0b, 0x06, 0x80, 0, 0, 0, 0, 0});

    // mcs: X.224 payloads
    seed("mcs", payload(conn_resp));
    {
        fake::ServerBlocks sb;
        sb.channels = {1004, 1005, 1006};
        seed("mcs", fake::connect_response_payload(fake::server_blocks(sb)));
    }
    seed("mcs", payload(fake::attach_user_confirm(1007)));
    seed("mcs", payload(fake::channel_join_confirm(1007, 1003)));
    seed("mcs", payload(fake::send_data_indication(1003, fake::license_valid_client())));
    seed("mcs", Bytes{0x21, 0x80});

    // rdp: licensing, share control sequences, channel chunks
    seed("rdp", fake::license_valid_client());
    seed("rdp", fake::demand_active(share, 1280, 720));
    seed("rdp", cat({fake::font_map(share), fake::share_data(share, kData2SetErrorInfo, Bytes{1, 0, 0, 0}),
                     fake::share_data(share, kData2Pointer, Bytes{1, 0, 0, 0, 0, 0, 0, 0})}));
    seed("rdp", fake::channel_message(Bytes(40, 0x41)));

    // fast-path output, and pointer shape bodies
    seed("fastpath", fp_update(kFpUpdatePtrPosition, Bytes{10, 0, 20, 0}));
    seed("fastpath", fp_update(kFpUpdateColor, color_pointer(32, 32)));
    seed("fastpath", color_pointer(16, 16));
    seed("fastpath", cat({Bytes{24, 0}, color_pointer(8, 8)}));  // new pointer
    {
        Writer l;
        l.u16le(32);
        l.u16le(1);
        l.u32le(0);
        l.u16le(4);
        l.u16le(4);
        l.u32le(8);
        l.u32le(64);
        l.zeros(72);
        seed("fastpath", l.data());
    }

    // dvc: [len][message] sequences
    {
        Writer d;
        auto msg = [&](const Bytes& m) {
            d.u8(static_cast<uint8_t>(m.size()));
            d.bytes(m);
        };
        msg(Bytes{0x50, 0x00, 0x02, 0x00});
        msg(Bytes{0x10, 0x07, 'g', 'f', 'x', 0});
        msg(Bytes{0x20, 0x07, 0x06, 1, 2, 3});
        msg(Bytes{0x30, 0x07, 4, 5, 6});
        msg(Bytes{0x30, 0x07, 7});
        msg(Bytes{0x40, 0x07});
        seed("dvc", d.data());
    }

    // gfx
    seed("gfx", gfx_pdus());
    seed("gfx", gfx_caps_advertise(default_gfx_caps(true)));

    // zgfx: encoder output, compressed and raw, single and multipart
    {
        std::string text;
        for (int i = 0; i < 400; i++)
            text += "surface frame codec AVC420 " + std::to_string(i * 7);
        const Bytes t(text.begin(), text.end());
        seed("zgfx", ZgfxEncoder(true).compress(t));
        seed("zgfx", ZgfxEncoder(false).compress(Bytes(t.begin(), t.begin() + 100)));
        seed("zgfx", ZgfxEncoder(true).compress(Bytes(70000, 0x5A)));
        seed("zgfx", ZgfxEncoder(true).compress(gfx_pdus()));
    }

    // rdp_client: server bytes after the connection is active with the
    // graphics channel open
    seed("rdp_client", gfx_message(cat({fake::gfx_pdu(kGfxCapsConfirm, Bytes{1, 7, 10, 0, 4, 0, 0, 0, 0, 0, 0, 0}),
                                        gfx_pdus()}),
                                   true));
    seed("rdp_client", gfx_message(gfx_pdus(), false));
    seed("rdp_client", cat({fp_update(kFpUpdateColor, color_pointer(32, 32)),
                            fp_update(kFpUpdateCached, Bytes{1, 0}),
                            fp_update(kFpUpdatePtrPosition, Bytes{1, 0, 2, 0})}));
    seed("rdp_client", fake::send_data_indication(
                           1003, cat({fake::share_data(share, kData2Pointer, cat({Bytes{6, 0, 0, 0}, color_pointer(8, 8)})),
                                      fake::share_control(kPduDeactivateAll, Bytes{0xEA, 3, 1, 0, 1, 0, 0}),
                                      fake::demand_active(share, 1024, 768), fake::font_map(share)})));
    // display control: the channel opens, the server sends its limits
    {
        Bytes create = {0x10, 0x05};
        const char* n = kDispChannelName;
        create.insert(create.end(), n, n + std::strlen(n) + 1);
        seed("rdp_client", cat({fake::send_data_indication(1004, fake::channel_message(create)),
                                fake::send_data_indication(1004, fake::channel_message(
                                    test::from_hex("3005 05000000 14000000 10000000 00200000 00200000")))}));
        seed("disp", test::from_hex("05000000 14000000 10000000 00200000 00200000"));
        seed("disp", test::from_hex("10 ffffffff ffffffff"
                       "01000000 00000000 00000000 80070000 38040000 08020000 22010000 00000000 64000000 64000000"));
    }
    {
        // sound: messages with 2-byte length prefixes, as fuzz_rdpsnd reads them
        auto msgs = [](std::initializer_list<Bytes> ms) {
            Writer w;
            for (const Bytes& m : ms) {
                w.u16le(static_cast<uint16_t>(m.size()));
                w.bytes(m.data(), m.size());
            }
            return w.take();
        };
        AudioFormat pcm;
        pcm.tag = kWaveFormatPcm;
        pcm.channels = 2;
        pcm.rate = 48000;
        pcm.bits = 16;
        pcm.block_align = 4;
        pcm.avg_bytes_per_sec = 192000;
        RdpsndServerFormats sf;
        sf.version = 8;
        sf.formats = {pcm};
        const Bytes formats = rdpsnd_server_formats(sf);
        const Bytes training = test::from_hex("06 00 04 00 34 12 00 01");
        const auto [info, wave] = rdpsnd_wave_info(5, 0, 1, Bytes(64, 7));
        seed("rdpsnd", formats);
        seed("rdpsnd", msgs({formats, training, rdpsnd_wave2(1, 0, 0, 1000, Bytes(1920, 3)), info, wave,
                             test::from_hex("03 00 04 00 ff ff ff ff"), test::from_hex("01 00 00 00")}));
        sf.version = 5;
        AudioFormat mono = pcm;
        mono.channels = 1;
        mono.bits = 8;
        mono.block_align = 1;
        mono.rate = 22050;
        sf.formats = {mono, pcm};
        seed("rdpsnd", msgs({rdpsnd_server_formats(sf), info, wave}));
    }
    // bitmaps: byte 0 the codec, 1-2 the size - 1, 3 the split, the bitmap
    {
        auto bm = [](uint8_t codec, uint8_t w, uint8_t h, uint8_t split, const Bytes& b) {
            Bytes out{codec, static_cast<uint8_t>(w - 1), static_cast<uint8_t>(h - 1), split};
            out.insert(out.end(), b.begin(), b.end());
            return out;
        };
        // planar: raw RGB; RLE with alpha; YCoCg subsampled
        Bytes raw{0x20};
        for (int i = 0; i < 3 * 16; ++i)
            raw.push_back(static_cast<uint8_t>(i * 5));
        seed("bitmaps", bm(0, 4, 4, 0, raw));
        Bytes plane(8 * 8);
        for (size_t i = 0; i < plane.size(); ++i)
            plane[i] = static_cast<uint8_t>(i / 3);
        Bytes rle{0x10};
        for (int k = 0; k < 4; ++k) {
            const Bytes p = planar_rle_plane(plane.data(), 8, 8);
            rle.insert(rle.end(), p.begin(), p.end());
        }
        seed("bitmaps", bm(0, 8, 8, 0, rle));
        seed("bitmaps", bm(0, 3, 3, 0, cat({Bytes{0x29}, Bytes(9, 100), Bytes{0, 0, 0, 10}, Bytes(4, 0)})));
        // NSCodec
        Image im(5, 3);
        for (size_t i = 0; i < im.px.size(); ++i)
            im.px[i] = static_cast<uint8_t>(i * 7);
        seed("bitmaps", bm(1, 5, 3, 0, nscodec_encode_raw(im, 2)));
        // ClearCodec: residual + raw and RLEX subcodecs, then bands with
        // vbar misses and hits (two bitmaps)
        auto clear = [](uint8_t seq, const Bytes& res, const Bytes& bands, const Bytes& subs) {
            Writer w;
            w.u8(0);
            w.u8(seq);
            w.u32le(static_cast<uint32_t>(res.size()));
            w.u32le(static_cast<uint32_t>(bands.size()));
            w.u32le(static_cast<uint32_t>(subs.size()));
            w.bytes(res);
            w.bytes(bands);
            w.bytes(subs);
            return w.take();
        };
        const Bytes subs = test::from_hex("0000 0000 0100 0100 03000000 00 aabbcc"
                                          "0200 0000 0200 0200 0c000000 02 03 010101 020202 030303 0a 01");
        const Bytes c1 = clear(0, test::from_hex("010203 10"), {}, subs);
        const Bytes bands = test::from_hex("0000 0100 0000 0300 102030 0103 010203 040506 0080"
                                           "0200 0200 0000 0300 405060 0040 02");
        const Bytes c2 = clear(1, {}, bands, {});
        seed("bitmaps", bm(2, 4, 4, static_cast<uint8_t>(c1.size() * 255 / (c1.size() + c2.size())), cat({c1, c2})));
        // progressive: sync, context, a region with a simple tile of LL3
        // only, then an upgrade of it (two bitmaps)
        {
            auto block = [](uint16_t type, const Bytes& body) {
                Writer w;
                w.u16le(type);
                w.u32le(static_cast<uint32_t>(body.size() + 6));
                w.bytes(body);
                return w.take();
            };
            std::vector<int16_t> y(4096, 0), z(4096, 0);
            y[4015] = 72;
            const Bytes ey = rfx::rlgr1_encode(y.data(), 4096), ez = rfx::rlgr1_encode(z.data(), 4096);
            auto region = [&](const Bytes& tile) {
                Writer r;
                r.u8(64);
                r.u16le(1);
                r.u8(1);
                r.u8(2);
                r.u8(1);
                r.u16le(1);
                r.u32le(static_cast<uint32_t>(tile.size()));
                r.bytes(test::from_hex("0000 0000 4000 4000 6666666666"
                                       "00 1111111111 1111111111 1111111111"
                                       "01 0000000000 0000000000 0000000000"));
                r.bytes(tile);
                return block(0xCCC4, r.take());
            };
            Writer t;
            t.bytes(Bytes{0, 0, 0, 0, 0, 0, 0, 0, 0});  // quant indexes, x, y, flags
            t.u8(0);  // quality
            t.u16le(static_cast<uint16_t>(ey.size()));
            t.u16le(static_cast<uint16_t>(ez.size()));
            t.u16le(static_cast<uint16_t>(ez.size()));
            t.u16le(0);
            t.bytes(ey);
            t.bytes(ez);
            t.bytes(ez);
            const Bytes p1 = cat({block(0xCCC0, test::from_hex("caaccaca 0001")), block(0xCCC3, Bytes{0, 64, 0, 0}),
                                  block(0xCCC1, Bytes{0, 0, 0, 0, 1, 0}), region(block(0xCCC6, t.take())),
                                  block(0xCCC2, {})});
            Writer u;
            u.bytes(Bytes{0, 0, 0, 0, 0, 0, 0, 1});  // quant indexes, x, y, quality 1
            for (int c = 0; c < 6; ++c)
                u.u16le(8);
            for (int c = 0; c < 6; ++c)
                u.bytes(Bytes{0x5A, 0, 0xA5, 0, 0x5A, 0, 0xA5, 0});
            const Bytes p2 = region(block(0xCCC7, u.take()));
            seed("bitmaps", bm(3, 64, 64, static_cast<uint8_t>(p1.size() * 255 / (p1.size() + p2.size())), cat({p1, p2})));
        }
        // round trips
        seed("bitmaps", bm(4, 16, 1, 0, test::from_hex("0000 0100 ffff 0000 0000 0000 3412 00 80")));
    }
    std::printf("seeds written to %s\n", argv[1]);
    return 0;
}
