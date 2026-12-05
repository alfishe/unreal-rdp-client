// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 decoding: the platform's hardware decoder, or in software FFmpeg's
// (app/lavc_decoder.h, where its library is) or OpenH264.
//
// A decoded picture stays in the decoder's memory and is handed to the
// renderer as is. A hardware decoder's (on macOS an IOSurface backed
// CVPixelBuffer) is not copied on the CPU between the decoder and the screen;
// the software decoder's is uploaded by the renderer.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "present/picture.h"
#include "proto/buffer.h"

namespace urdpc {

// How the luma and chroma values of a stream are read. RDP's AVC is BT.709
// full range ([MS-RDPEGFX], as FreeRDP and Windows clients decode it), so a
// stream that says nothing is full range; one that says is taken at its word.
// Full and Limited override the stream (A/B tests, --video-range).
enum class VideoRange { Auto, Full, Limited };

class VideoDecoder
{
public:
    virtual ~VideoDecoder() = default;
    // One access unit in Annex B. On success *out is the picture, or empty if
    // the decoder holds it back. False on an error; the next IDR frame
    // recovers.
    virtual bool decode(ByteView annexb, DecodedPicture* out) = 0;
    virtual std::string name() const = 0;
    // A call into the device's driver did not return, or the device was lost
    // (Windows reset it): the decoder fails from now on (make_video_decoder's
    // decoder then goes on with the next one; after a hang decoders made later
    // skip the device, after a loss they take the new one).
    virtual bool hung() const { return false; }
};

// Which decoder (--decoder): Auto takes the hardware one where there is one,
// else the software one: FFmpeg's where its library is, else OpenH264.
// A hardware decoder that hangs (VideoDecoder::hung) is replaced by the next
// of the choice, which gets the access unit again.
// SoftwareC: OpenH264 without its SIMD routines (A/B tests).
enum class DecoderChoice { Auto, Hardware, Software, SoftwareC };

// The hardware decoder of the platform, or null if there is none.
std::unique_ptr<VideoDecoder> make_platform_decoder(std::string* err, VideoRange range = VideoRange::Auto);
// OpenH264 on the CPU, every platform; `simd`: with the SIMD routines the
// build has and the CPU can run (else the C++ ones only).
std::unique_ptr<VideoDecoder> make_software_decoder(std::string* err, VideoRange range = VideoRange::Auto,
                                                    bool simd = true);
// Whether software decoders made from now on hand out OpenH264's own
// picture buffers (held while shown) instead of a copy; on by default,
// --no-sw-zero-copy for A/B tests.
void set_software_zero_copy(bool on);
bool software_zero_copy();
// The software decoder's pictures in system surfaces (sw_surfaces.h: on
// macOS IOSurface backed CVPixelBuffers, as the hardware decoder's), or I420
// in its own memory (off, and where there are none). For decoders made after
// the call (the tests check both).
void set_software_surfaces(bool on);
bool software_surfaces();
// The decoder `choice` names, or null with *err set.
std::unique_ptr<VideoDecoder> make_video_decoder(DecoderChoice choice, VideoRange range, std::string* err);

}  // namespace urdpc
