# urdpc user guide

| Page | Covers |
|---|---|
| this page | Connecting, login, the connection manager, the window, presentation, sound, clipboard, certificates |
| [options.md](options.md) | Every command line option, environment variable, file and directory |

The server side (unreal-rdp, optionally mutter-rt) on Ubuntu 24.04 LTS:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

## Connecting

```sh
urdpc HOST                     # port 3389
urdpc HOST:3390
urdpc -u USER -d DOMAIN HOST
urdpc -f HOST                  # full screen
urdpc -s 1600x900 HOST         # window size in points
urdpc                          # the connection manager
```

On macOS the binary is `urdpc.app/Contents/MacOS/urdpc`. Opening
`urdpc.app` from Finder shows the connection manager.

Security: TLS, or network level authentication (NLA, CredSSP with
NTLMv2) when a password is given or remembered; servers that require NLA
(Windows by default) need one. Kerberos, RDSTLS and the old RDP standard
security are not supported. `URDPC_AB_NO_NLA=1` offers TLS only.

Graphics go over the graphics pipeline: H.264 (AVC420, AVC444,
AVC444v2), and what Windows hosts draw with besides it: ClearCodec,
planar, RemoteFX Progressive, uncompressed bitmaps, solid fills, copies
and the bitmap cache (decoded on the CPU). unreal-rdp, FreeRDP's server
in AVC mode and Windows hosts work. Not drawn: classic RemoteFX and the
Alpha codec.

## Login

Without `-p` (or `URDPC_PASSWORD`), urdpc uses a remembered password for
that server, if there is one. Otherwise the login form asks for the user
name and password. The login form and the connection manager are native
windows drawn to the design of the web pages (light and dark, following
the system's theme; any display scale), with no web view, so Windows 10
and Server 2016 need nothing installed. On Linux they need GTK 3; without
it they are the HTML pages in WebKitGTK, if installed. Where no window can
be shown, the terminal asks.

With "Remember password" ticked, the password is kept once the server has
accepted it, in `logins` in the configuration directory (mode 0600, plain
text: the system's disk encryption protects it). A remembered password that
the server refuses is forgotten, and the form comes back with the reason.
unreal-rdp checks the user's Linux password. With no `-u`, it takes the user
it runs as.

## Connection manager

`urdpc` without arguments shows the saved connections, as icons or a list.

- A click connects. The context menu connects, disconnects, opens the
  settings, or deletes the connection.
- The settings form has the computer, port, name, user, domain, password,
  window size, full screen, resizing, sound, clipboard and certificate
  checks. An advanced section has the same switches as the command line.
- Each connection runs as its own `urdpc` process with the profile's
  command line. A connection that fails takes nothing else with it, and
  several connections can run at once. Its output goes to `logs/ID.log` in
  the configuration directory. When it ends with an error, the last line of
  the log shows under its icon. Disconnect sends it SIGTERM.
- Connections outlive the manager's window. A manager that is opened again
  shows them, also ones started from the command line: at their saved
  connection, or as temporary entries.
- Connections are stored in `profiles.json` in the configuration
  directory. Passwords are not stored there: a password given in the
  settings becomes a remembered login for that host and port. Deleting a
  connection forgets its password unless another connection uses the same
  server.

## When the connection breaks

When the network goes away (no answer for 20 seconds, no route), the window
stays with the last picture, its title says "connection lost, connecting
again...", and urdpc logs in again by itself as soon as the server answers,
for up to 10 minutes. The programs in the session go on meanwhile, if the
server keeps the session (unreal-rdp does). Text copied on the server must
be copied again. Closing the window ends it at any time.

A session that the server ended is not connected to again: another client
took it over, the user logged off, or the server closed the connection.

## The window and the desktop size

The desktop starts at the window's size in pixels, so it maps 1:1 on any
display density. When the window changes size (dragging an edge, or going
in or out of full screen with Ctrl+Alt+Enter or the window button), urdpc
asks the server for a new desktop size over display control. It waits
until the size has settled (200 ms; full screen changes go out at once),
and asks at most every 500 ms.

Until the server follows, and with servers that cannot resize, the GPU
scales the picture to the window, keeping the aspect ratio. `--stretch`
fills the window instead. `--no-resize` never asks the server to resize.

A server can also show a surface larger than it is (an emulator's or a
game's small picture). urdpc enlarges it with the nearest pixel, so it stays
crisp. `--scale-filter sharp` evens out the pixels where the scale is not a
whole number, `linear` is smooth. The desktop scaled to the window is smooth
by default (`--window-filter`); for pixel art use `--window-filter nearest`
with `--integer-scale`.

## Presentation

Pictures are presented in step with the display refresh, so a full screen
window never shows parts of two frames (`--no-vsync` presents at once and
tears).

- **macOS**: the native presenter hands each refresh the newest picture,
  just early enough for the system compositor. `--presenter layers` gives
  decoded surfaces to Core Animation as they are. `--presenter render`
  draws them with Metal. `--presenter sdl` uses SDL's renderer, for
  comparison.
- **Other platforms**: SDL's renderer.

While the content moves steadily, a jitter buffer shows each picture a
fixed delay after the server drew it. That delay is what pictures took
lately (their 99.5th percentile over 10 s), within a cap. Late pictures
still make their refresh, and the content moves in even steps.

With unreal-rdp, urdpc asks for a server monitor at the display's refresh
rate (`--refresh`), and tells the server how to time its sending so that
pictures arrive just before the display takes one. Standard servers ignore
both.

Frames are acknowledged to the server once decoded, not once shown.
Otherwise pictures that wait for the display or their sound would look
like network delay to the server's flow control (`--ack-on-present`, for
comparison).

## Quality

`--quality` chooses what is offered to the server. The server serves what
is offered and balances the bitrate itself.

| Preset | Video | Sound |
|---|---|---|
| `ultimate` (default) | AVC444 (full colour) where this client can show it | PCM only |
| `high` | AVC420 (4:2:0) | the compressed formats only |

`--audio-codecs` overrides the preset's sound formats.

## Sound

Sound plays on the default output device. Pictures are shown as soon as
they are decoded, so the delay on screen is that of the video alone.

Every sound block carries the server's time of the moment it was played,
and every picture the moment it was drawn. With `--av-sync`, each picture
is shown when the sound of that moment is heard. This adds the sound's
delay (~50 ms) to the pictures.

- A cushion of 40 ms is collected before playing starts
  (`--audio-prebuffer`).
- When more than 60 ms is queued (`--audio-max`), for example after a
  burst from the network, new sound is dropped until the queue is back at
  the cushion. A burst therefore does not leave the sound late for good.
  When sound arrives unevenly, the limit grows with how unevenly, up to
  150 ms.
- Smaller differences, and the drift between the client's and server's
  clocks, are absorbed by the playback speed, which follows the queue
  length by up to 0.5 %.
- The output buffer is 256 frames (`--audio-device-frames`; 0 is the
  system's default, 1024 on macOS).
- `--audio-latency MS` adds an output delay the system does not report
  (Bluetooth headphones), for A/V sync.

## Clipboard

What is copied on either side can be pasted on the other: text, HTML, RTF,
images (PNG here, DIB or PNG on the wire), and files with their
directories.

- Nothing is sent before something pastes. The other side only learns
  which kinds there are, and the data goes when asked for.
- Files copied on the server are downloaded when something here pastes
  them. They go into the clipboard cache (`--clip-cache`), one private
  directory per copy. The two newest copies are kept, and those of clients
  no longer running are removed at the next start.
- Everything from the server is checked first: safe relative names, sizes
  (at most 4 GB in all), no chunk longer than asked for. Nothing is
  followed through a link or overwritten.
- Files copied here are served from where they are. Links inside a copied
  directory are left out.
- When both sides copy at once, this side's copy wins.

`--no-clipboard` switches it off (the channel is not opened).

## Server certificates

RDP servers mostly have self-signed certificates, so there is no CA to
check them against. The first certificate of a server (host and port) is
remembered in `known_hosts`. A different certificate later is refused, and
both fingerprints are shown, until that line is removed.

On a trusted home network the check can be switched off for good with
`trust-any-certificate = true` in `urdpc.conf`, or per run with
`--trust-any-cert`. `--verify-cert` checks anyway.

## Colours

RDP's AVC is BT.709 full range, and Windows and FreeRDP clients decode it
so. urdpc reads the range from the stream's SPS and takes full range when
the stream says nothing. Hardware decoders are given an SPS that states
the range. `--video-range full|limited` overrides the stream, for
comparison.

## Latency and statistics

`--stats` prints once a second:

```
stats fps 19 rate 965 kbit/s decode_ms 4.62 errors 0 desktop 3840x2020 window 3840x2020 textures 47/5
stats frames shown 19 start_to_end_ms 4.8 end_to_screen_avg_ms 0.8 end_to_screen_max_ms 1 qoe on
stats audio blocks 5130 queued_ms 41 device_ms 10 dropped 9 underruns 1 ratio 1.0000 av_late_avg_ms 0.0 av_late_max_ms 0 av_screen_avg_ms 0.0 av_screen_max_ms 0
```

A healthy session has `end_to_screen_avg_ms` of a few ms. Much more means
pictures wait for something: `--av-sync`, or the display. `queued_ms`
should be near the cushion (40), and `underruns` and `dropped` should not
keep growing. With `--av-sync`, `av_screen_avg_ms` is how long after its
sound a picture reached the screen (where the display reports screen times):
within half a refresh of 0 when in step.

The same frame timings go to the server in QoE acknowledgements (graphics
pipeline 10 and 10.2 to 10.7). unreal-rdp logs them with its own part of
the latency. `--no-qoe` sends none.
