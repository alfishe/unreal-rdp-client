# Sound test vectors

Encoded by other encoders, to check the client's decoders
(`tests/test_audio_codec.cpp`) against something they were not written
with.

| File | Made by |
|---|---|
| `pcm_alaw.wav`, `pcm_mulaw.wav`, `adpcm_ima_wav.wav`, `adpcm_ms.wav` | ffmpeg 6.1 (`-c:a CODEC`) from a synthetic 16 kHz stereo signal: 440/1234 Hz tones, noise, a clipped square wave (0.1 s) |
| `*.dec` | ffmpeg's decoding of the `.wav` beside it (`-f s16le`) |
| `urdp_ima_adpcm.wav`, `urdp_ms_adpcm.wav` | the unreal-rdp server's encoder (`URDP_DUMP_CODEC_DIR=DIR test_audio_codec`), 48 kHz stereo |

ffmpeg decodes IMA ADPCM with the step multiplied out, the IMA reference and
Microsoft's codec with shifted additions; the two differ by an LSB or so, so
`adpcm_ima_wav.dec` is compared loosely and the server's IMA stream by the
hash of the reference decoding.
