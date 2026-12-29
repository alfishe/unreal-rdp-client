# unreal-rdp-client

**An RDP client built around the frame: every picture on its own refresh
of your display, full 4:4:4 colour, sound in step with the picture, and
nothing between the decoder and the screen. 4K at 113-118 fps on a 120 Hz
Mac, about 20 ms from the server's compositor to your screen on a LAN.**

A remote desktop feels local only when motion is even, colours are sharp
and the sound matches the picture. A picture shown whenever it arrives
judders on a 60 or 120 Hz display; 4:2:0 colour smears coloured text.
`urdpc` tracks every frame: when it was drawn on the server, when it
arrived, when the display can take it, and when its sound plays. It works
with any RDP server that accepts TLS and sends H.264, and gets the most
out of the companion server [unreal-rdp](https://github.com/alfishe/unreal-rdp).

Status: v0.2.0 (Windows hosts: NLA, their desktops drawn) and since then:
Windows on par with macOS (GPU decoding straight to the screen), the login
form and connection manager drawn natively on all three platforms (no web
view needed), and sound from Windows hosts.

| Platform | State |
|---|---|
| macOS | Complete: its own AppKit window and UI loop (an SDL3 build as well), VideoToolbox decoding, presentation on the display's refresh through Metal / Core Animation straight from the decoder's surfaces, AVC444 combined on the GPU, login form and connection manager drawn natively as the web pages look (Core Graphics, light and dark themes; no web view), clipboard, sound. |
| Linux | SDL3 (X11 and Wayland), presentation through a Vulkan swap chain (the loader opened at run time; SDL's renderer where there is no Vulkan). NVDEC or VA-API decoding (loaded at run time), else software. Login form and connection manager drawn natively as the web pages look (GTK 3 and cairo, loaded at run time; Adwaita light and dark, overlay scrollbars), the WebKitGTK pages where GTK 3 is missing; clipboard, sound. |
| Windows | SDL3 window; D3D11VA decoding (any GPU), else software; presentation on the display's refresh through D3D11 or DirectComposition layers straight from the decoder's textures, AVC444 combined on the GPU; login form and connection manager drawn natively as the web pages look (Direct2D, light and dark themes, any scale; no web view); clipboard, sound. Windows 10 and Server 2016 on (static C runtime, no redistributable). |

Servers: unreal-rdp, FreeRDP's server in AVC mode, and Windows hosts
(network level authentication with CredSSP and NTLMv2; the desktop drawn
from H.264 and the CPU codecs Windows sends besides it).

## What you get

| | Why it matters | How |
|---|---|---|
| **Smooth motion, no judder** | Scrolling, dragging and video move in even steps, even when the network delivers frames unevenly. | On macOS, each refresh gets the newest picture, handed to the system compositor just in time. A jitter buffer absorbs uneven arrival. |
| **~18 ms faster from pointer to picture than an SDL renderer on vsync** | A drag follows the pointer closely. Input never waits behind a UI thread blocked in present. | The macOS presenter times presents to the display. Its UI thread spends 0.3 ms per frame presenting, not 14-15 ms. |
| **4K at high frame rates** | 113-118 fps at 4K, 1440p and 1080p on a 120 Hz Mac with unreal-rdp. | Banded streams decoded in parallel; VideoToolbox's surfaces presented as they are, with no copies. |
| **Full colour (4:4:4)** | Coloured text, syntax highlighting and thin lines stay sharp. | AVC444 and AVC444v2, combined on the GPU with the specification's reverse filter on macOS, on the CPU elsewhere. |
| **The lowest latency the link allows** | Pictures go to the screen as soon as they are decoded. | No waiting for sound unless asked (`--av-sync`). Frames are acknowledged when decoded, so the server's flow control sees the network, not your display. |
| **Sound in step, never late for good** | No lip-sync drift. A network hiccup does not leave the sound behind for the rest of the session. | Sound and pictures carry the server's clock. A 40 ms cushion, back to it after a burst, clock drift followed through the playback speed. |
| **Your display's refresh rate on the server** | With unreal-rdp, a 120 Hz or 144 Hz display gets a 120 Hz or 144 Hz desktop, each frame sent to arrive just before a refresh. | Two small extensions. Other servers ignore them. |
| **Fast software decoding** | No hardware decoder? 4K still decodes 2.5-5.5× faster than with OpenH264. | FFmpeg's H.264 decoder with slice threads, loaded at run time. |
| **Safe with servers you do not fully trust** | A hostile server cannot write outside the clipboard cache or fill the disk, and a changed certificate is caught. | Every clipboard name, size and chunk is checked. Certificates pinned on first use (`known_hosts`). Every parser fuzzed and mutation tested. |
| **Colours that look right** | No washed-out or over-contrasty pictures. | BT.709 full range, as RDP specifies, read from the stream and passed on to hardware decoders. |

## Benchmarks

| Measurement | Result |
|---|---|
| Frame rate from unreal-rdp, Apple M-series Mac at 120 Hz, LAN | 1080p and 1440p: 118 fps; 4K: 113 fps; decoding 4-6 ms a frame |
| End to end, 4K, LAN, GTX 980 Ti server, Apple M-series client | ~20 ms from the server's compositor to the screen; the client's part: decoding 4.6 ms, decoded to on screen < 1 ms |
| Pointer move to picture presented, 60 Hz Mac, p50 / p95 | native presenter 31.9 / 33.7 ms; SDL renderer on vsync 49.5 / 50.5 ms |
| Software decoding at 4K, FFmpeg vs OpenH264, 8 threads | macOS 2.8 vs 13.1 ms; Linux 12.2 vs 31.0 ms; Windows 3.7 vs 20.4 ms |
| CPU of the whole client, AppKit vs SDL3 frontend, 1280x720 at 60 fps, 100 s, mean of 2 runs | AVC420 20.7 vs 27.0 s (-23 %); AVC444v2 28.4 vs 36.1 s (-21 %) |
| TLS on Apple Silicon | ~0.4 % of a core (ARMv8 AES instructions), against ~3 % in Windows App 11.4.5 |

Pointer to picture includes the server's part (unreal-rdp at 144 Hz). On
a 60 Hz display the macOS compositor composes a full refresh ahead: that
refresh is a floor for every client. The SDL renderer adds to it by
blocking its thread in present for 14-15 ms of every 16.7 ms refresh, so
input leaves in bursts once per refresh. `--stats` shows decoding and
decoded-to-screen times on your own machine.

## Compared with other clients

- **FreeRDP** is the reference open-source stack, with a far wider feature
  set (NLA, smart cards, RemoteApp, many codecs). urdpc goes deeper on
  the streaming path: presentation on the display's refresh, A/V sync
  from the server's timestamps, QoE reports, and a per-frame log to find a
  late frame. In our tests, FreeRDP 3.10's SIMD AVC444 combine showed
  dotted lines that urdpc does not.
- **Microsoft's clients** are closed and differ across platforms. On
  macOS, Windows App 11.4.5 copies every decoded picture into a texture on
  the CPU, and its TLS runs without the CPU's AES instructions. urdpc
  presents the decoder's surfaces as they are.
- **Moonlight** is excellent for games, and its frame pacer inspired
  urdpc's. It needs a Sunshine server and its own protocol. urdpc brings
  that pacing to RDP and to a full desktop: login, clipboard with files,
  resizing.

## Works best together

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | Real-time GNOME compositor: GNOME Shell's JavaScript and GC can no longer cost applications a frame (Linux) |
| [panthor](https://github.com/alfishe/panthor) | The Mali GPU driver of RK3588's vendor kernel without its page faults when a compositor ends (Orange Pi 5 Plus and similar boards) |

With unreal-rdp, the server's monitor runs at your display's refresh
rate, each picture is sent to arrive just before a refresh, sound and
pictures share the server's clock, and the client's frame timings show in
the server's log (QoE). With mutter-rt on the server, GNOME Shell cannot
delay your applications' frames.

Installing the server side on Ubuntu 24.04 LTS, with or without mutter-rt:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

## Features

- Protocol: X.224 / TPKT, TLS 1.2/1.3 (mbedTLS), MCS / GCC, licensing,
  capability exchange, fast-path input and output, static and dynamic
  virtual channels (drdynvc v2), Set Error Info (the reason for a
  disconnect is shown). A session lost to the network is connected to
  again, in the same window.
- Graphics pipeline ([MS-RDPEGFX]) 8.0 to 10.7: ZGFX, surfaces, AVC420,
  AVC444, AVC444v2, frame and QoE acknowledgements. Surfaces a server
  draws with more than video (Windows) are kept as canvases in memory:
  ClearCodec (with NSCodec), planar, RemoteFX Progressive and
  uncompressed bitmaps, solid fill, surface to surface, the bitmap cache,
  and H.264 regions on them.
- Display control ([MS-RDPEDISP]): the desktop follows the window size.
- Sound ([MS-RDPEA]): PCM, G.711 A-law/mu-law, IMA and Microsoft ADPCM
  (own decoders), Opus, MP3, and AAC in builds with FDK AAC. With sound
  the client also opens device redirection ([MS-RDPEFS], its core only,
  no devices): Windows servers send sound only to a client that has it.
- Clipboard ([MS-RDPECLIP]) both ways: text, HTML, RTF, images, files with
  directories.
- H.264 decoding: VideoToolbox (macOS), NVDEC and VA-API (Linux, loaded at
  run time), FFmpeg's decoder with slice threads (a shared library of its
  own, `urdpc-lavc`, loaded at run time), OpenH264. A hardware decoder
  whose driver stops answering (a picture not finished in 3 s) hands over
  to the next one at that picture.
- Connection manager (saved connections as icons or a list) and login
  form: drawn natively everywhere as the HTML pages look (on Linux the
  pages in WebKitGTK remain the fallback, or with
  `URDPC_NO_NATIVE_DIALOGS=1`); one design everywhere. Passwords
  remembered on request.
- `urdpc-probe`: a headless client for tests and benchmarks (frame rate,
  bitrate, latency, H.264 and sound dumps, scripted mouse and resizes).

Not supported yet:

- Kerberos and RDSTLS (NLA with NTLMv2 only).
- RemoteFX (the classic codec in the graphics pipeline), the Alpha codec,
  cache import, and the bitmap updates outside the graphics pipeline.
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
development packages; the drawn login form and manager load GTK 3 at run
time (nothing to build against), and WebKitGTK 4.1 is used, if installed,
where GTK 3 is not there.

| Option | Default | |
|---|---|---|
| `URDPC_BUILD_APP` | ON | `urdpc`, the application (SDL3 from `3rdparty/SDL`) |
| `URDPC_FRONTEND` | both (macOS) | The window and its UI loop: `native` (AppKit), `sdl` (SDL3) or `both` (AppKit, SDL3 with `URDPC_FRONTEND=sdl` in the environment). Other platforms: SDL3. |
| `URDPC_BUILD_TOOLS` | ON | `urdpc-probe` and the decode benchmark |
| `URDPC_BUILD_TESTS` | ON | Unit tests |
| `URDPC_FDK_AAC` | OFF | AAC sound through Fraunhofer FDK AAC. Its licence is not compatible with the GPL, so binaries built with it may not be distributed. Without it, AAC is not offered. |
| `URDPC_SANITIZE` | OFF | AddressSanitizer + UBSan |
| `URDPC_TSAN` | OFF | ThreadSanitizer |
| `URDPC_FUZZ` | OFF | libFuzzer targets (clang with libFuzzer) |

### Packages

```sh
cpack --config build/CPackConfig.cmake -B packages
```

| System | Packages |
|---|---|
| macOS | `urdpc-VERSION-Darwin.dmg`: `urdpc.app`, signed ad hoc |
| Windows | `urdpc-VERSION-win64.exe` (NSIS installer, `makensis` on `PATH`) and `.zip` |
| Linux | `urdpc_VERSION_amd64.deb` and `.tar.gz`: `/usr/lib/urdpc`, `urdpc` in `/usr/bin`, a desktop entry and hicolor icons |

`.github/workflows/build.yml` builds, tests and packages on all three for
every push and pull request; a `v*` tag attaches the packages to a release.

### Icon

The icon is drawn by `tools/icon-generator/generate.py` (Python 3, with
`cairosvg` or `rsvg-convert` for the PNGs). It writes `assets/icons`: the
SVGs, the PNGs from 16 to 1024 px, `urdpc.icns` (the macOS bundle),
`urdpc.ico` (the Windows exe and installer) and `urdpc-48.rgba.h` (the
window icon on Linux). Run it after changing the drawing and commit what it
writes; `generate.py --check` (the `icon_generator` test) fails when the
committed SVGs no longer match the script.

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
# the GPU made to hang under the Vulkan presenter (Linux): urdpc must end, not freeze
tests/integration/gpu_hang.sh build/urdpc path/to/unreal-rdp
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
  server are test vectors) and the unreal-rdp server.
- **Inspired by** Moonlight's frame pacer (presenting on the display's
  refresh, dropping late frames), and by the
  [unreal-ng](https://github.com/alfishe/unreal-ng) emulator, where the
  precise waker for frame deadlines comes from.
- The specifications: Microsoft's open specifications [MS-RDPBCGR],
  [MS-RDPEGFX], [MS-RDPEA], [MS-RDPECLIP], [MS-RDPEDISP], and ITU-T H.264.

## License

GPL-3.0-or-later (see [LICENSE](LICENSE)). Vendored libraries keep their
own licences.
