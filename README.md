# unreal-rdp-client

A fast RDP client with its own protocol stack, written in C++20: a
clean-room implementation of RDP from Microsoft's open specifications,
aimed at high frame rates, low latency and maximum compatibility. It
decodes AVC444v2 full-colour video with multi-surface (banded) streams,
presents pictures in step with the display, and plays sound in step with
the server's clock. It is the counterpart of the
[unreal-rdp](https://github.com/alfishe/unreal-rdp) server, and also works
with other RDP servers that accept TLS security and send H.264 over the
graphics pipeline (FreeRDP's server, for example).

Status: v0.1.0, first public release.

| Platform | State |
|---|---|
| macOS | Complete: VideoToolbox decoding, Metal / Core Animation presentation straight from the decoder's surfaces, AVC444 combined on the GPU, login form and connection manager in the system's web view, clipboard, sound. |
| Linux | SDL3 (X11 and Wayland). NVDEC or VA-API decoding (loaded at run time), else software. Login form and connection manager in WebKitGTK, clipboard, sound. |
| Windows | Early: SDL3, software decoding, login in the terminal. |

## Works best together

unreal-rdp-client is one of three projects:

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | The compositor for the server's headless sessions: applications keep every frame while GNOME's UI stalls (Linux) |

urdpc works with any RDP server that accepts TLS and sends H.264. With
unreal-rdp it also asks for a server monitor at its display's refresh
rate and tells the server when to send so each picture arrives just before
a refresh. It reports its frame timings to the server (QoE), and its sound
blocks and pictures share the server's clock. With mutter-rt on the
server, the GNOME shell cannot delay the applications' frames.

Installing the server side on Ubuntu 24.04 LTS (the only supported
release for now), with or without mutter-rt:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

## Goals

- **Own stack, clean room.** Written from the specifications. No code from
  FreeRDP or any other RDP implementation, and no RDP library underneath.
  Other clients and servers serve only as interoperability partners in
  tests.
- **Every frame on time.** Pictures are presented on the display's
  refresh, each the newest one, handed over just early enough for the
  system compositor. Frame pacing, jitter buffering and A/V sync are
  measured per frame, not guessed.
- **Lowest latency the link allows.** Decoded pictures go to the screen
  at once, without waiting for sound unless asked (`--av-sync`). Frames are
  acknowledged when decoded, so the server's flow control sees the network
  and not the display.
- **Maximum compatibility on the H.264 path.** Graphics pipeline 8.0 to
  10.7 with AVC420, AVC444 and AVC444v2, every message parsed and checked,
  Wave and Wave2 sound, the whole clipboard. Where real servers differ from
  the letter of the specification, the client takes what they send.
- **Hard to break.** Every parser has unit tests with specification
  examples and malformed input, a libFuzzer target and mutation testing.
  The protocol core is sans-IO. Every bug fixed gets a regression test.

## Problems and how they are solved

| Problem | Solution |
|---|---|
| RDP clients show 4:2:0 colour, so text and thin coloured lines smear | AVC444 and AVC444v2: the main and auxiliary views are decoded and combined into 4:4:4, on the GPU on macOS (Metal, with the specification's reverse filter) and on the CPU elsewhere. |
| Servers that split the frame into bands (several surfaces per frame) need the surfaces decoded side by side | A decode pool decodes the surfaces in parallel (`--decode-threads`), and the frame is shown when all its surfaces are ready. |
| Copying decoded pictures costs CPU and memory bandwidth | macOS draws straight from VideoToolbox's IOSurfaces, and the software decoder's buffers are shown as they are (`--no-sw-zero-copy` to compare). |
| Pictures that arrive unevenly (encoder, network) miss their refresh: a repeated frame, then two in one (a jerk) | A jitter buffer shows each picture a fixed delay after the server drew it, the delay pictures took lately (p99.5 over 10 s), within a cap. The presenter hands each refresh the newest picture just in time. |
| The server's sending rhythm drifts against the client's display | With unreal-rdp the client asks for a monitor at its display's refresh rate (`urhz`) and tells the server how to shift its sending grid (`urvsync`). Standard servers ignore both. |
| Sound late, in bursts, or drifting from the picture | Wave2 blocks carry the server's time of play. The player keeps a small cushion (40 ms), drops back to it after a burst, follows clock drift through the playback speed (up to 0.5 %), and widens its limit only when the sound arrives unevenly. With `--av-sync` each picture waits for its sound. |
| Washed out or too contrasty colours | RDP's AVC is BT.709 full range. The range is read from the stream's SPS, and an untagged stream is taken as full range, as Windows clients do. Hardware decoders are given an SPS that says so. |
| Self-signed server certificates and no CA to check them against | The first certificate of a server is remembered (`known_hosts`), and a changed one is refused with both fingerprints. |
| Remote clipboards that can exhaust disk or write outside their place | Everything from the server is checked: safe relative names, sizes (at most 4 GB in all), chunk lengths. Nothing is followed through links or overwritten. Data is fetched only when something pastes. |

## Compared with other clients

- **FreeRDP** is the reference open-source stack, with a wide feature set
  (NLA, smart cards, RemoteApp, many codecs). unreal-rdp-client covers the
  desktop-streaming path and goes deeper on timing: presentation on the
  display's refresh with a jitter buffer, A/V sync from the server's
  timestamps, QoE reports, and per-frame timing logs to find a late frame.
  It also decodes AVC444v2 correctly where FreeRDP's SIMD combine (3.10)
  showed dotted lines in our tests.
- **Microsoft's clients** (mstsc, Windows App) are closed and uneven
  across platforms. In our measurements, Windows App on macOS copied every
  frame on the CPU into a texture and took considerably more CPU under
  video than urdpc.
- **Moonlight** is excellent at game streaming, but needs a Sunshine
  server and its own protocol. unreal-rdp-client speaks RDP.

## Features

- Protocol: X.224 / TPKT, TLS 1.2/1.3 (mbedTLS), MCS / GCC, licensing,
  capability exchange, fast-path input and output, static and dynamic
  virtual channels (drdynvc v2), Set Error Info (the reason for a
  disconnect is shown).
- Graphics pipeline ([MS-RDPEGFX]) 8.0 to 10.7: ZGFX, surfaces, AVC420,
  AVC444, AVC444v2, frame and QoE acknowledgements. Every other command is
  parsed and validated.
- Display control ([MS-RDPEDISP]): the desktop follows the window size.
- Sound ([MS-RDPEA]): PCM, G.711 A-law/mu-law, IMA and Microsoft ADPCM
  (own decoders), Opus, MP3, and AAC in builds with FDK AAC.
- Clipboard ([MS-RDPECLIP]) both ways: text, HTML, RTF, images, files with
  directories.
- H.264 decoding: VideoToolbox (macOS), NVDEC and VA-API (Linux, loaded at
  run time), FFmpeg's decoder with slice threads (a shared library of its
  own, `urdpc-lavc`, loaded at run time), OpenH264.
- Connection manager (saved connections as icons or a list) and login
  form, as HTML in the system's web view. Passwords remembered on request.
- `urdpc-probe`: a headless client for tests and benchmarks (frame rate,
  bitrate, latency, H.264 and sound dumps, scripted mouse and resizes).

Not supported yet:

- NLA (CredSSP). Windows hosts need "Require Network Level Authentication"
  turned off.
- Drawing anything other than H.264 surfaces: solid fill, surface to
  surface and cache to surface (parsed, not drawn), and the progressive,
  planar and ClearCodec codecs. A Windows host sends these, so its
  desktop does not show correctly yet. Servers that send H.264 only
  (unreal-rdp, FreeRDP's server in AVC mode) are fine.
- RemoteApp, smart cards, and drive and printer redirection.

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build
```

The libraries are vendored in `3rdparty/` and linked statically. FFmpeg's
decoder is the exception: it becomes `urdpc-lavc`, a shared library loaded
at run time. On Linux, the SDL3 build needs the usual X11/Wayland
development packages, and the login form uses WebKitGTK 4.1 if installed.

| Option | Default | |
|---|---|---|
| `URDPC_BUILD_APP` | ON | `urdpc`, the application (SDL3 from `3rdparty/SDL`) |
| `URDPC_BUILD_TOOLS` | ON | `urdpc-probe` and the decode benchmark |
| `URDPC_BUILD_TESTS` | ON | Unit tests |
| `URDPC_FDK_AAC` | OFF | AAC sound through Fraunhofer FDK AAC. Its licence is not compatible with the GPL, so binaries built with it may not be distributed. Without it, AAC is not offered. |
| `URDPC_SANITIZE` | OFF | AddressSanitizer + UBSan |
| `URDPC_TSAN` | OFF | ThreadSanitizer |
| `URDPC_FUZZ` | OFF | libFuzzer targets (clang with libFuzzer) |

## Use

```sh
urdpc HOST[:PORT]                  # connect; the login form asks for the password
urdpc -f -u USER HOST              # full screen
urdpc                              # the connection manager
```

On macOS the binary is `build/urdpc.app/Contents/MacOS/urdpc`, or open
`build/urdpc.app`. Ctrl+Alt+Enter toggles full screen.

User documentation is in [docs/user](docs/user/README.md): every option,
the configuration files, the connection manager, sound, clipboard,
certificates and the environment variables.

## Testing

```sh
# sanitizers
cmake -S . -B build-asan -DURDPC_SANITIZE=ON && cmake --build build-asan && ctest --test-dir build-asan
# fuzzing (macOS: Homebrew LLVM, -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++)
cmake -S . -B build-fuzz -DURDPC_FUZZ=ON -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build-fuzz
build-fuzz/urdpc-make-seeds seeds/
build-fuzz/fuzz_rdp_client -max_total_time=600 corpus/rdp_client seeds/rdp_client
# mutation testing of the protocol core
tools/mutate.py --jobs 8 --out mutants.txt
# against a live unreal-rdp server
tests/integration/probe_server.sh build/urdpc-probe path/to/unreal-rdp
```

Fuzz targets cover every parser (X.224, MCS, RDP, fast-path, DVC, ZGFX,
GFX, display control, rdpsnd, cliprdr, H.264), the clipboard against a
hostile server, the connection manager's JSON, and the whole client state
machine fed server bytes.

## Credits

- **Vendored libraries** in `3rdparty/`, each under its own licence: mbedTLS
  (Apache-2.0), SDL 3 (zlib), OpenH264 (BSD-2-Clause), FFmpeg's H.264
  decoder (LGPL-2.1-or-later, built as a separate shared library), Opus
  (BSD-3-Clause), minimp3 (CC0), stb (MIT / public domain), nv-codec-headers
  (MIT), libva headers (MIT), and FDK AAC (its own licence, built only with
  `URDPC_FDK_AAC=ON`).
- **Interoperability partners**: FreeRDP (messages captured from its
  server are test vectors) and the unreal-rdp server. No code from either.
- **Inspired by** Moonlight's frame pacer (presenting on the display's
  refresh, dropping late frames), and by the
  [unreal-ng](https://github.com/alfishe/unreal-ng) emulator, where the
  precise waker for frame deadlines comes from.
- The specifications: Microsoft's open specifications [MS-RDPBCGR],
  [MS-RDPEGFX], [MS-RDPEA], [MS-RDPECLIP], [MS-RDPEDISP], and ITU-T H.264.

## License

GPL-3.0-or-later (see [LICENSE](LICENSE)). Vendored libraries keep their
own licences.
