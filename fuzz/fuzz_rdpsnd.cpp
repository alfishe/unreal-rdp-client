// SPDX-License-Identifier: GPL-3.0-or-later
// Sound channel, client side: a sequence of messages (2-byte length
// prefixes) after a fixed format exchange, and the formats parser alone.
#include "proto/rdpsnd.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    using namespace urdpc;
    (void)parse_rdpsnd_formats(ByteView(data, size));
    static const std::vector<AudioCodec> codecs(std::begin(kAllAudioCodecs), std::end(kAllAudioCodecs));
    RdpsndClient::Handlers h;
    h.on_sound = [](const SoundBlock& b) -> uint32_t {
        if (!b.format || !b.wire_format || b.data.size() % b.format->block_align ||
            !rdpsnd_playable(*b.wire_format, codecs))
            __builtin_trap();
        return 0;
    };
    RdpsndClient c(std::move(h));
    std::vector<Bytes> out;
    Reader r(data, size);
    while (r.remaining() >= 2) {
        const uint16_t n = r.u16le();
        const ByteView m = r.bytes(std::min<size_t>(n, r.remaining()));
        if (!c.receive(m, &out))
            break;
    }
    for (const Bytes& o : out)
        if (o.size() < 4 || static_cast<size_t>(o[2] | o[3] << 8) != o.size() - 4)
            __builtin_trap();
    return 0;
}
