/* SPDX-License-Identifier: GPL-3.0-or-later
 * lavc_shim.h on libavcodec's H.264 decoder. Built into the urdpc-lavc
 * shared library with the FFmpeg sources (3rdparty/ffmpeg). */
#include "lavc_shim.h"

#include <stdio.h>
#include <string.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/version.h"
#include "libavutil/frame.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"

struct UrdpcLavc
{
    AVCodecContext* ctx;
    AVPacket* pkt;
    uint8_t* buf; /* the access unit with libavcodec's padding after it */
    size_t buf_size;
};

int urdpc_lavc_abi(void)
{
    return URDPC_LAVC_ABI;
}

const char* urdpc_lavc_version(void)
{
    return LIBAVCODEC_IDENT;
}

static void fail(char* err, size_t size, const char* what)
{
    if (err && size)
        snprintf(err, size, "%s", what);
}

UrdpcLavc* urdpc_lavc_open(int threads, char* err, size_t err_size)
{
    av_log_set_level(AV_LOG_QUIET);
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        fail(err, err_size, "libavcodec: no H.264 decoder");
        return NULL;
    }
    UrdpcLavc* d = av_mallocz(sizeof *d);
    if (!d) {
        fail(err, err_size, "libavcodec: out of memory");
        return NULL;
    }
    d->ctx = avcodec_alloc_context3(codec);
    d->pkt = av_packet_alloc();
    if (!d->ctx || !d->pkt) {
        fail(err, err_size, "libavcodec: out of memory");
        urdpc_lavc_close(d);
        return NULL;
    }
    d->ctx->thread_count = threads;
    d->ctx->thread_type = FF_THREAD_SLICE;
    d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(d->ctx, codec, NULL) < 0) {
        fail(err, err_size, "libavcodec: cannot open the H.264 decoder");
        urdpc_lavc_close(d);
        return NULL;
    }
    return d;
}

static int take(AVFrame* f, UrdpcLavcPicture* out)
{
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
        av_frame_free(&f);
        return -2;
    }
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 3; i++) {
        out->plane[i] = f->data[i];
        out->stride[i] = f->linesize[i];
    }
    out->width = f->width;
    out->height = f->height;
    out->range = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P ? 2
                 : f->color_range == AVCOL_RANGE_MPEG                                    ? 1
                                                                                         : 0;
    out->matrix = (int)f->colorspace;  /* AVColorSpace has H.264's values */
    out->priv = f;
    return 1;
}

/* every picture due: the last one in *out */
static int receive(UrdpcLavc* d, UrdpcLavcPicture* out)
{
    AVFrame* last = NULL;
    for (;;) {
        AVFrame* f = av_frame_alloc();
        if (!f)
            break;
        const int r = avcodec_receive_frame(d->ctx, f);
        if (r < 0) {
            av_frame_free(&f);
            if (r != AVERROR(EAGAIN) && r != AVERROR_EOF) {
                av_frame_free(&last);
                return -1;
            }
            break;
        }
        av_frame_free(&last);
        last = f;
    }
    return last ? take(last, out) : 0;
}

int urdpc_lavc_decode(UrdpcLavc* d, const uint8_t* data, size_t size, UrdpcLavcPicture* out)
{
    memset(out, 0, sizeof *out);
    if (!d || !data || !size || size > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
        return -1;
    if (d->buf_size < size + AV_INPUT_BUFFER_PADDING_SIZE) {
        av_freep(&d->buf);
        d->buf_size = 0;
        d->buf = av_malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!d->buf)
            return -1;
        d->buf_size = size + AV_INPUT_BUFFER_PADDING_SIZE;
    }
    memcpy(d->buf, data, size);
    memset(d->buf + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    d->pkt->data = d->buf;
    d->pkt->size = (int)size;
    const int s = avcodec_send_packet(d->ctx, d->pkt);
    d->pkt->data = NULL;
    d->pkt->size = 0;
    const int r = receive(d, out);
    if (s < 0 && s != AVERROR(EAGAIN))
        return r == 1 ? r : -1;
    /* libavcodec conceals damaged pictures: a damaged one is an error */
    if (r == 1 && (((AVFrame*)out->priv)->decode_error_flags || (((AVFrame*)out->priv)->flags & AV_FRAME_FLAG_CORRUPT))) {
        urdpc_lavc_release(out);
        return -1;
    }
    return r;
}

int urdpc_lavc_flush(UrdpcLavc* d, UrdpcLavcPicture* out)
{
    memset(out, 0, sizeof *out);
    if (!d)
        return -1;
    avcodec_send_packet(d->ctx, NULL);
    AVFrame* f = av_frame_alloc();
    if (!f)
        return -1;
    if (avcodec_receive_frame(d->ctx, f) < 0) {
        av_frame_free(&f);
        return 0;
    }
    return take(f, out);
}

void urdpc_lavc_release(UrdpcLavcPicture* p)
{
    if (p && p->priv) {
        AVFrame* f = p->priv;
        av_frame_free(&f);
        p->priv = NULL;
    }
}

void urdpc_lavc_close(UrdpcLavc* d)
{
    if (!d)
        return;
    avcodec_free_context(&d->ctx);
    av_packet_free(&d->pkt);
    av_freep(&d->buf);
    av_free(d);
}
