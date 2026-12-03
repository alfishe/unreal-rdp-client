# Streams for the decoders that keep the reference pictures themselves

30 pictures of 320x240 each, made with ffmpeg 6.1 and x264 (164) from
`-f lavfi -i testsrc2=s=320x240:r=30,noise=alls=6:allf=t -frames:v 30`,
`-c:v libx264 -preset medium -crf 30 -f h264` and:

| File | Options | What it tries |
|---|---|---|
| refs4_weightp.h264 | `-tune zerolatency -profile:v high -bf 0 -refs 4 -x264-params weightp=2:keyint=15:aud=1` | 4 reference frames, weighted P prediction, a second IDR picture; 3 slices per picture (zerolatency's sliced threads) |
| cqm_jvt.h264 | `-tune zerolatency -profile:v high -bf 0 -x264-params cqm=jvt:keyint=30:aud=1` | the default scaling lists, sent as "use the default" |
| cqm_custom.h264 | `-tune zerolatency -profile:v high -bf 0 -x264-params cqm4i=...:cqm8p=...:keyint=30:aud=1` | scaling lists of its own, and the fall-backs for those not sent |
| slices_cavlc.h264 | `-tune zerolatency -profile:v main -coder 0 -bf 0 -refs 2 -x264-params slices=4:keyint=30:aud=1` | CAVLC, several slices per picture (x264 makes 3 of 300 macroblocks here) |
| bframes.h264 | `-profile:v high -bf 2 -refs 3 -x264-params b-pyramid=none:weightb=1:keyint=30:aud=1` | B pictures (reordered output), weighted B prediction |
| bpyramid.h264 | `-preset slow -profile:v high -bf 3 -refs 4 -x264-params b-pyramid=normal:keyint=30:aud=1` | B pictures used as references: list modifications, memory management operations |

cqm4i: `6,12,19,26,12,19,26,31,19,26,31,35,26,31,35,40`; cqm8p: 9 to 65 rising by 4
along each row and column (`9,13,...,37, 13,17,...,41, ..., 37,...,65`).

`bframes.fnv` and `bpyramid.fnv`: FNV-1a 64 of each picture as ffmpeg (6.1 and
8.0 alike) decodes it, in the order shown, over its Y, U and V planes
(`ffmpeg -i F.h264 -f rawvideo -pix_fmt yuv420p -`, 115200 bytes a picture),
one per line in hex.

`ltr_openh264.h264`: long-term reference pictures, which x264 does not make: OpenH264's
own encoder (2.4.1, camera mode, `bEnableLongTermReference`, 2 of them, marked every 5
pictures; `tools/make_ltr_stream.cpp`) on the same 30 pictures of 320x240. Its IDR picture
is marked long-term, memory management operations 1, 4 and 6 come up, and two P pictures
pick a long-term picture by list modification. No B pictures: checked against OpenH264's
decoder as the other streams.
