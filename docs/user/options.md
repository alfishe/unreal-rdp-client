# urdpc options, environment and files

`urdpc [options] HOST[:PORT]`. Without a host, urdpc opens the connection
manager. `urdpc --help` prints the short list. Keys: Ctrl+Alt+Enter
toggles full screen.

## Login

| Option | |
|---|---|
| `-u USER`, `-d DOMAIN` | User name and domain. |
| `-p PASSWORD` | Password (also `URDPC_PASSWORD`). Without one: a remembered password, else the login form, else the terminal. |

## Window and presentation

| Option | Default | |
|---|---|---|
| `-s WxH` | | Initial window size in points. |
| `-f` | | Start in full screen. |
| `--stretch` | | Fill the window when scaling, ignoring the aspect ratio. |
| `--integer-scale` | | Scale the desktop to a whole number of pixels only, with black around it, so every pixel is as wide as the others. |
| `--scale-filter F` | nearest | How a surface that the server itself shows larger than it is gets enlarged. `nearest`: the nearest pixel, hard edges. `sharp`: the same, with edges smoothed where the scale is not a whole number (all pixels look equally wide). `linear`: smooth. |
| `--window-filter F` | linear | The same choice for the desktop when it is scaled up to the window. |
| `--no-resize` | | Never ask the server to change the desktop size; always scale. |
| `--no-vsync` | | Present at once, not in step with the display refresh (tearing). |
| `--no-present-pace` | | With vsync, present every picture as it comes, even faster than the display refresh (blocks input meanwhile). |
| `--presenter MODE` | native | `native`: the platform's best way. `layers`: hand pictures to the system compositor as they are (macOS: Core Animation; Windows: DirectComposition; Linux: Wayland subsurfaces, only when asked). `render`: draw them with the GPU (macOS: Metal; Windows: D3D11; Linux: Vulkan). `sdl`: SDL's renderer. |
| `--refresh HZ` | auto | The refresh rate asked for the server's monitor, 1 to 999, or `auto` for this display's rate (unreal-rdp servers). |
| `--video-range R` | auto | How to read the video's values: `auto` (the stream's tag; full without one), `full`, `limited`. |

## Video

| Option | Default | |
|---|---|---|
| `--quality Q` | ultimate | What is offered to the server. `ultimate`: AVC444 where it can be shown here, and PCM sound. `high`: AVC420 and compressed sound. |
| `--decoder D` | auto | `auto`: the hardware decoder where there is one. `hw`. `sw`: on the CPU, FFmpeg's decoder where `urdpc-lavc` is, else OpenH264. `sw-c`: OpenH264 without its SIMD routines. |
| `--decode-threads N` | auto | Threads that decode surfaces side by side. `auto`: up to 4, from the CPU count. `0`: on the network thread. |
| `--no-sw-zero-copy` | | The software decoder copies each picture out of its own buffers (for comparison). |
| `--ack-on-present` | | Acknowledge frames once shown, not once decoded. The server then slows down while pictures wait for their sound. |
| `--no-qoe` | | Do not report frame timings to the server (QoE acknowledgements). |

## Sound

| Option | Default | |
|---|---|---|
| `--no-audio` | | No sound. The server is asked not to send any. |
| `--av-sync` / `--no-av-sync` | off | Show each picture with its sound (adds the sound's delay, ~50 ms). |
| `--audio-codecs LIST` | the preset's | Formats to offer, comma separated: `pcm`, `alaw`, `mulaw`, `ima-adpcm`, `ms-adpcm`, `mp3`, `opus`, `aac` (`aac` only in builds with `URDPC_FDK_AAC`). The server picks. |
| `--audio-prebuffer MS` | 40 | Sound collected before playing starts, 10 to 500. |
| `--audio-max MS` | 60 | More queued than this (after a burst) is dropped back to the prebuffer, 20 to 1000, at least the prebuffer + 10. With uneven sound the limit grows with its spread, up to 150. |
| `--audio-latency MS` | 0 | Output delay the system does not report (Bluetooth), -500 to 500. |
| `--audio-device-frames N` | 256 | The output's buffer in frames, 16 to 8192. `0`: the system's default (1024 on macOS). |

## Clipboard and certificates

| Option | Default | |
|---|---|---|
| `--no-clipboard` | | Do not share the clipboard. |
| `--clip-cache DIR` | see Files | Where files copied on the server are stored for pasting here. |
| `--trust-any-cert` | | Accept any server certificate (also `trust-any-certificate = true` in `urdpc.conf`). |
| `--verify-cert` | | Check the certificate even when `urdpc.conf` says not to. |
| `--known-hosts FILE` | `CONFIG_DIR/known_hosts` | Certificates seen before. |
| `--config FILE` | `CONFIG_DIR/urdpc.conf` | Settings file. |

## Diagnostics

| Option | |
|---|---|
| `--stats` | Print frame rate, bitrate, decode time, presentation and sound statistics every second. |
| `--trace` | Log every protocol frame. |
| `--dump-h264 FILE` | Write the received H.264 stream to FILE (for `urdpc-decode-bench`). |
| `--script S` | Scripted actions for tests, `SECONDS:ACTION[,...]`: `size=WxH`, `fullscreen`, `window`, `snapshot=FILE.bmp`, `quit`. Example: `--script "5:size=1600x900,8:fullscreen,10:snapshot=a.bmp,11:quit"`. |

## Files and directories

The configuration directory (`CONFIG_DIR`) is `$URDPC_CONFIG_DIR`, else:

| Platform | Configuration | Clipboard cache |
|---|---|---|
| macOS | `~/Library/Application Support/urdpc` | `~/Library/Caches/urdpc/clipboard` |
| Windows | `%APPDATA%\urdpc` | |
| Linux and others | `$XDG_CONFIG_HOME/urdpc` or `~/.config/urdpc` | `~/.cache/urdpc/clipboard` |

| File in CONFIG_DIR | |
|---|---|
| `urdpc.conf` | Settings for every connection, lines `key = value`, `#` starts a comment. Only key so far: `trust-any-certificate = true`. The command line overrides the file. |
| `known_hosts` | The certificate seen first for each host and port. Remove a line to accept a changed certificate. |
| `logins` | Remembered user names and passwords per host and port (mode 0600, plain text). |
| `profiles.json` | The connection manager's saved connections (no passwords). |
| `logs/ID.log` | Output of each connection started from the manager. |

## Environment variables

| Variable | |
|---|---|
| `URDPC_PASSWORD` | The password, instead of `-p`. |
| `URDPC_CONFIG_DIR` | The configuration directory. |
| `URDPC_NO_NVDEC=1` | Linux: do not use NVDEC. |
| `URDPC_NO_VAAPI=1` | Linux: do not use VA-API. |
| `URDPC_VA_DEVICE=PATH` | Linux: the VA-API render node (default: the first one that decodes H.264; nvidia-vaapi-driver's is taken only this way: 0.0.8 hangs on driver 580, the client then goes on in software). |
| `URDPC_VA_NO_DERIVE=1` | Linux: copy VA-API pictures on the GPU instead of mapping them. |
| `URDPC_NO_VULKAN_PRESENTER=1` | Linux: present through SDL's renderer instead of Vulkan. |
| `URDPC_NO_VULKAN_COMBINER=1` | Linux: combine AVC444's two views on the CPU instead of with Vulkan. |
| `URDPC_VK_DEVICE=NAME` | Linux: the Vulkan GPU whose name contains NAME (default: a discrete one first). |
| `URDPC_NO_LAVC=1` | Software decoding with OpenH264 instead of FFmpeg's decoder. |
| `URDPC_LAVC_LIB=PATH` | Where `urdpc-lavc` is (default: next to the executable, or in the bundle's `Contents/Frameworks`). |
| `URDPC_LAVC_THREADS=N` | Threads of FFmpeg's decoder (default: one per core, at most 8). |
| `URDPC_FRONTEND=sdl` | macOS builds with both frontends: SDL3's window and UI loop instead of AppKit's. `--presenter sdl` and the software decoder without system surfaces use SDL3 anyway. |
| `URDPC_NO_WEB_DIALOGS=1` | Linux: no web view forms (login in the terminal). |
| `URDPC_NO_NATIVE_DIALOGS=1` | No native windows. Windows, macOS: login in the terminal, no manager; Linux: the WebKitGTK pages if installed, else the terminal. |
| `SDL_VIDEODRIVER=dummy` | SDL's variable: a session without a window, for tests (macOS: with `--presenter sdl` or `URDPC_FRONTEND=sdl`). No login form or question in a window; a refused password ends urdpc with status 1, no other login is tried. |
| `URDPC_NO_JITTER_BUFFER=1` | Show pictures as they come, without the jitter buffer. |
| `URDPC_FRAME_LOG=FILE` | Write per-frame timings (receive, decode, present) to FILE. Join them with the server's `URDP_FRAME_LOG` using `tools/frame_corr.py`. |

Variables starting with `URDPC_AB_`, and `URDPC_AUDIO_OUTPUT`,
`URDPC_AVC444_TEXTURE_CACHE`, `URDPC_TLS_DEFAULT_ORDER`,
`URDPC_TLS_RX_BUFFER` and `URDPC_VT_SIGNAL`, switch internal mechanisms off
for A/B comparisons. They are not needed for normal use.
