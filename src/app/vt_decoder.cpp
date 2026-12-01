// SPDX-License-Identifier: GPL-3.0-or-later
// VideoToolbox H.264 decoder (macOS, iOS). Pictures come out as NV12
// CVPixelBuffers on IOSurfaces that Metal can sample directly.
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstdlib>
#include <string_view>

#include "app/video_decoder.h"
#include "codec/h264.h"

namespace urdpc {
namespace {

template <typename T>
struct CfRef
{
    T ref = nullptr;
    CfRef() = default;
    CfRef(const CfRef&) = delete;
    CfRef& operator=(const CfRef&) = delete;
    ~CfRef() { reset(); }
    void reset(T r = nullptr)
    {
        if (ref)
            CFRelease(ref);
        ref = r;
    }
    T* out()
    {
        reset();
        return &ref;
    }
};

class VtDecoder final : public VideoDecoder
{
public:
    explicit VtDecoder(VideoRange range) : range_(range) {}
    ~VtDecoder() override { close(); }

    std::string name() const override { return "VideoToolbox"; }

    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        *out = {};
        AvccAccessUnit au;
        if (!annexb_to_avcc(annexb, &au))
            return false;
        if (!au.sps.empty() && !au.pps.empty() && (!session_ || !same(sps_, au.sps) || !same(pps_, au.pps))) {
            sps_.assign(au.sps.begin(), au.sps.end());
            pps_.assign(au.pps.begin(), au.pps.end());
            if (!open())
                return false;
        }
        if (!session_ || au.data.empty())
            return session_ != nullptr;  // parameter sets only: nothing to show yet
        OSStatus st = submit(au.data);
        if (st == kVTInvalidSessionErr) {  // lost, for example after sleep
            if (!open())
                return false;
            st = submit(au.data);
        }
        if (st != noErr || !picture_)
            return false;
        *out = std::move(picture_);
        picture_ = {};
        return true;
    }

private:
    static bool same(const Bytes& a, ByteView b) { return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin()); }

    static void on_output(void* self, void*, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime)
    {
        auto* d = static_cast<VtDecoder*>(self);
        if (status != noErr || !image)
            return;
        CVPixelBufferRetain(image);
        d->picture_.kind = DecodedPicture::Kind::CVPixelBuffer;
        d->picture_.handle = std::shared_ptr<void>(image, [](void* p) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(p)); });
        d->picture_.width = static_cast<uint32_t>(CVPixelBufferGetWidth(image));
        d->picture_.height = static_cast<uint32_t>(CVPixelBufferGetHeight(image));
        IOSurfaceRef s = CVPixelBufferGetIOSurface(image);
        d->picture_.surface = s ? IOSurfaceGetID(s) : 0;
        d->picture_.full_range = CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        d->picture_.bt601 = d->bt601_;
        // the matrix from the SPS; primaries, transfer and a colour
        // space the decoder adds (guessed) all the same
        d->picture_.tags = d->matrix_only_ ? DecodedPicture::Tags::Matrix : DecodedPicture::Tags::Unknown;
        // an SPS left as it was (malformed): a stream that does not say its
        // matrix is BT.709, as RDP's AVC has it; the decoder would guess,
        // BT.601 for pictures under 720 lines
        if (!d->matrix_only_ && d->untagged_matrix_)
            CVBufferSetAttachment(image, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                                  kCVAttachmentMode_ShouldPropagate);
    }

    void close()
    {
        if (session_) {
            VTDecompressionSessionInvalidate(session_);
            CFRelease(session_);
            session_ = nullptr;
        }
        format_.reset();
    }

    bool open()
    {
        close();
        // The range: the SPS's tag, full without one, as RDP has it. The
        // hardware decoder reads the range from the SPS alone (an untagged
        // one as limited) and converts to the output's; so it gets an SPS
        // that says the range, and an output in the same range: no
        // conversion, the renderer reads the values as they are.
        //
        // The colour: the SPS says the matrix (BT.709 when the stream does
        // not, as RDP's AVC has it) and primaries and transfer unspecified,
        // so the decoder tags its pictures with the matrix alone, as the
        // window server is to show them; no attachment to change per frame.
        const auto tag = sps_full_range(sps_);
        const bool full = range_ == VideoRange::Auto ? tag.value_or(true) : range_ == VideoRange::Full;
        const auto matrix = sps_matrix(sps_);
        untagged_matrix_ = !matrix || *matrix == 2;  // 2: unspecified
        const uint8_t m = untagged_matrix_ ? 1 : *matrix;
        bt601_ = m == 5 || m == 6;
        Bytes tagged = signal_ ? sps_with_signal(sps_, full, m) : Bytes{};
        matrix_only_ = !tagged.empty();
        if (tagged.empty() && tag != full)
            tagged = sps_with_full_range(sps_, full);
        const Bytes& sps = tagged.empty() ? sps_ : tagged;  // malformed: as it is; the picture says its range
        const uint8_t* sets[2] = {sps.data(), pps_.data()};
        const size_t sizes[2] = {sps.size(), pps_.size()};
        if (CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, format_.out()) !=
            noErr)
            return false;

        CfRef<CFMutableDictionaryRef> spec;
        spec.reset(CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
#if TARGET_OS_OSX
        CFDictionarySetValue(spec.ref, kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder, kCFBooleanTrue);
#endif
        CfRef<CFMutableDictionaryRef> attrs;
        attrs.reset(CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        const int32_t fmt =
            full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        CfRef<CFNumberRef> fmt_num;
        fmt_num.reset(CFNumberCreate(nullptr, kCFNumberSInt32Type, &fmt));
        CFDictionarySetValue(attrs.ref, kCVPixelBufferPixelFormatTypeKey, fmt_num.ref);
        CFDictionarySetValue(attrs.ref, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
        CfRef<CFDictionaryRef> iosurface;
        iosurface.reset(CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks));
        CFDictionarySetValue(attrs.ref, kCVPixelBufferIOSurfacePropertiesKey, iosurface.ref);

        VTDecompressionOutputCallbackRecord cb{on_output, this};
        if (VTDecompressionSessionCreate(nullptr, format_.ref, spec.ref, attrs.ref, &cb, &session_) != noErr) {
            session_ = nullptr;
            return false;
        }
        VTSessionSetProperty(session_, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
        return true;
    }

    // Synchronous: without temporal processing the decoder emits the picture
    // before VTDecompressionSessionDecodeFrame returns.
    OSStatus submit(const Bytes& avcc)
    {
        CfRef<CMBlockBufferRef> block;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(nullptr, const_cast<uint8_t*>(avcc.data()), avcc.size(),
                                                         kCFAllocatorNull, nullptr, 0, avcc.size(), 0, block.out());
        if (st != noErr)
            return st;
        CfRef<CMSampleBufferRef> sample;
        const size_t size = avcc.size();
        st = CMSampleBufferCreateReady(nullptr, block.ref, format_.ref, 1, 0, nullptr, 1, &size, sample.out());
        if (st != noErr)
            return st;
        VTDecodeInfoFlags info = 0;
        return VTDecompressionSessionDecodeFrame(session_, sample.ref, 0, nullptr, &info);
    }

    const VideoRange range_;
    bool untagged_matrix_ = true;
    bool bt601_ = false;
    bool matrix_only_ = false;  // the SPS's colour rewritten
    // URDPC_VT_SIGNAL=0: the SPS's colour as it was, the layer tree trims
    // the attachments (A/B)
    const bool signal_ = [] {
        const char* e = std::getenv("URDPC_VT_SIGNAL");
        return !e || std::string_view(e) != "0";
    }();
    Bytes sps_;
    Bytes pps_;
    CfRef<CMVideoFormatDescriptionRef> format_;
    VTDecompressionSessionRef session_ = nullptr;
    DecodedPicture picture_;
};

}  // namespace

std::unique_ptr<VideoDecoder> make_platform_decoder(std::string*, VideoRange range)
{
    return std::make_unique<VtDecoder>(range);
}

}  // namespace urdpc
