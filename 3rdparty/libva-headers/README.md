# libva headers, subset

The VA-API declarations for the hardware decoder on Linux
(`src/app/vaapi_decoder.cpp`), which loads `libva.so.2` and `libva-drm.so.2`
when it starts: nothing is linked, and urdpc builds without libva's
development package.

libva 2.20.0 (https://github.com/intel/libva), `va/va.h`, `va/va_drm.h` and
the headers `va.h` includes, unchanged. MIT licensed, see LICENSE and each
file's header.
