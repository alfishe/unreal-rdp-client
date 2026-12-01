/* SPDX-License-Identifier: GPL-3.0-or-later
 * The H.264 decoder of FFmpeg's libavcodec behind a small C interface of
 * our own: the shared library urdpc-lavc (3rdparty/ffmpeg, LGPL, loaded at
 * run time by app/lavc_decoder.cpp) exports these and nothing else, so the
 * client depends on no FFmpeg structure and the library can be swapped for
 * another build of the same sources. */
#ifndef URDPC_LAVC_SHIM_H
#define URDPC_LAVC_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(URDPC_LAVC_BUILDING)
#define URDPC_LAVC_API __declspec(dllexport)
#elif defined(_WIN32)
#define URDPC_LAVC_API
#else
#define URDPC_LAVC_API __attribute__((visibility("default")))
#endif

#define URDPC_LAVC_ABI 1

typedef struct UrdpcLavc UrdpcLavc;

/* A decoded picture, 8-bit 4:2:0, valid until urdpc_lavc_release (it may
 * outlive the decoder). */
typedef struct UrdpcLavcPicture
{
    const uint8_t* plane[3];
    int stride[3];
    int width, height;
    int range;    /* the stream's: 0 unspecified, 1 limited, 2 full */
    int matrix;   /* matrix_coefficients as H.264 has them: 1 BT.709, 5, 6 BT.601, 2 unspecified */
    void* priv;
} UrdpcLavcPicture;

/* URDPC_LAVC_ABI, to check the library against this header. */
URDPC_LAVC_API int urdpc_lavc_abi(void);
/* libavcodec's version and configuration, for logs. */
URDPC_LAVC_API const char* urdpc_lavc_version(void);
/* A decoder with `threads` slice threads (1: none, 0: one per core); frames
 * are not decoded in parallel, which would hold pictures back. Null on
 * failure, with a reason in err (err_size bytes) if given. */
URDPC_LAVC_API UrdpcLavc* urdpc_lavc_open(int threads, char* err, size_t err_size);
/* One access unit in Annex B. Returns 1 with *out a picture (to release),
 * 0 with none (parameter sets, or held back), negative on an error (the next
 * IDR picture recovers) or -2 for a picture that is not 8-bit 4:2:0. Of
 * several pictures due at once the last is returned. */
URDPC_LAVC_API int urdpc_lavc_decode(UrdpcLavc* d, const uint8_t* data, size_t size, UrdpcLavcPicture* out);
/* Pictures still waiting (the end of the stream), one per call as above. */
URDPC_LAVC_API int urdpc_lavc_flush(UrdpcLavc* d, UrdpcLavcPicture* out);
URDPC_LAVC_API void urdpc_lavc_release(UrdpcLavcPicture* p);
URDPC_LAVC_API void urdpc_lavc_close(UrdpcLavc* d);

#ifdef __cplusplus
}
#endif

#endif
