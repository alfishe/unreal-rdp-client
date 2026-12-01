# AVC444 test streams

The two views of AVC444 ([MS-RDPEGFX] 3.3.8.3.2/3.3.8.3.3, `src/codec/avc444.h`) of 12 frames of
`tests/avc444_pattern.h` at 320x240: screen content with one and two pixel chroma detail, scrolling.

| File | What |
|---|---|
| `main.h264` | the main view (the same for both versions) |
| `aux_v1.h264` | the auxiliary view, AVC444 |
| `aux_v2.h264` | the auxiliary view, AVC444v2 |

Made with ffmpeg's libx264 (High profile, CABAC, no B-frames, 3 references, QP 22, full range BT.709):

```sh
S=build/urdpc-avc444-split
$S -p 12 320 240 > src.yuv
$S v1 320 240 main.yuv aux_v1.yuv < src.yuv
$S v2 320 240 main.yuv aux_v2.yuv < src.yuv
enc() { ffmpeg -f rawvideo -pix_fmt yuv420p -s 320x240 -r 30 -i "$1" -c:v libx264 -profile:v high \
        -preset medium -bf 0 -refs 3 -qp 22 -g 60 -threads 1 -x264-params fullrange=on:colormatrix=bt709 \
        -f h264 "$2"; }
enc main.yuv main.h264; enc aux_v1.yuv aux_v1.h264; enc aux_v2.yuv aux_v2.h264
```

Chroma PSNR of the decoded streams against the source (`urdpc-avc444-split -c`/`-cr` combines,
4:2:0 upsampled by repetition), frames averaged:

| | U | V |
|---|---|---|
| AVC420 (the main view alone) | 15.7 dB | 10.4 dB |
| AVC444, the even samples averaged | 21.7 dB | 16.4 dB |
| AVC444 v1, reverse filter | 44.0 dB | 42.9 dB |
| AVC444 v2, reverse filter | 43.2 dB | 42.7 dB |

## One stream

`one_stream_v2.h264` (1008x128, 2 frames): AVC444v2 as the server sends it, both views in one
stream (main, aux, main, aux), from NVENC with long-term references and the server's MMCO 4 fix
(`unreal-rdp`: `tests/test_nvenc_avc444.cpp`, the still case, `src/encode/h264_ltr_fix.*`).
`tests/test_decode_pool_streams.cpp` feeds both views to one decoder lane and checks each with every
decoder; OpenH264 fails on the stream without the fix.
