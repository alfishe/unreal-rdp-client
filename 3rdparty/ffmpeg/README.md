# FFmpeg 8.0.1, the H.264 decoder only

The software decoder of choice (`src/app/lavc_decoder.cpp`): libavcodec's
H.264 decoder with what of libavutil it needs, built by CMake
(`3rdparty/ffmpeg.cmake`) into the shared library `urdpc-lavc`
(`liburdpc-lavc.so`, `liburdpc-lavc.dylib`, `urdpc-lavc.dll`) together with
our shim (`src/lavc/lavc_shim.c`), whose seven functions are all it exports.
The client loads it at run time from next to the executable; without it,
OpenH264 decodes.

LGPL 2.1 or later (COPYING.LGPLv2.1, LICENSE.md): it stays a library of its
own, which anyone may rebuild from these sources, or from FFmpeg's, with the
shim, and put in its place. Built without any GPL or nonfree part.

## Source

`ffmpeg-8.0.1.tar.xz` from https://ffmpeg.org/releases/, SHA-256
`05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41`, its
signature checked against FFmpeg's release key (FCF986EA15E6E293A5644F10B4322F04D67658D8,
https://ffmpeg.org/ffmpeg-devel.asc).

`src/` has the files the build of that configuration compiles and includes,
unchanged, and nothing else, except libavcodec's copies of libavutil's
tables (`libavcodec/{float_scalarproduct,log2_tab,reverse,timecode_internal,file_open}.c`,
which only include libavutil's: one library here, they would be there twice).

## Configuration

FFmpeg's configure ran once per platform with

    --disable-everything --disable-programs --disable-doc --disable-avdevice
    --disable-avformat --disable-avfilter --disable-swscale --disable-swresample
    --disable-network --disable-autodetect --enable-decoder=h264
    --enable-shared --disable-static

| config/ | where | added |
|---|---|---|
| `darwin-arm64` | macOS, Apple clang | |
| `darwin-x86_64` | macOS, Apple clang | `--arch=x86_64 --enable-cross-compile --target-os=darwin --cc="clang -arch x86_64"` |
| `linux-x86_64` | Ubuntu 26.04, gcc 15 | |
| `windows-x86_64` | Visual Studio 2026 (MSVC 19.51), in MSYS2's shell with its environment | `--toolchain=msvc` |

Each has its `config.h` (and on x86-64 `config.asm`); the installation paths
in it were set to configure's default. `config/common/` has what is the same
everywhere: `config_components.h`, `libavutil/avconfig.h`,
`libavutil/ffversion.h`, `libavcodec/{codec,parser,bsf}_list.c`.

x86-64 needs nasm (the configurations have FFmpeg's assembly); without it,
or on a platform with no configuration here (Linux on ARM, Android: to
come), there is no `urdpc-lavc` and the client decodes with OpenH264.

## Updating

Configure and build FFmpeg as above on each platform, then take
`config.h`, `config.asm` and the generated files from the build directory,
the list of objects it built (`find . -name '*.o'`, mapped to their `.c`,
`.S` or `.asm`) for `sources.cmake`, and the headers its dependency files
(`*.d`) name for `src/`.
