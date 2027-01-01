// SPDX-License-Identifier: GPL-3.0-or-later
// Windows' hardware decoder: Direct3D 11 video decoding (D3D11VA), DXVA's
// H.264 interface, on the system's default adapter.
//
// Each decoder makes its own D3D11 device, so decoders on different threads
// share nothing (as VA-API's render nodes, vaapi_decoder.cpp); but while the
// D3D11 presenter wants pictures on the GPU (d3d11::gpu_pictures()) they
// decode on the device they share with it.
//
// Slices go in DXVA's short format (DXVA_Slice_H264_Short: where each one is
// in the bitstream buffer): the GPU parses the slice headers and builds the
// reference lists itself from the picture parameters' reference frames.
// The parameter sets, the reference frames and the output order are kept
// here (codec/h264_syntax.h, codec/h264_dpb.h). A decoded picture is copied
// out of its texture as I420 for SdlPresenter and the CPU AVC444 combiner,
// as VA-API's and NVDEC's; for the D3D11 presenter it is copied on the GPU
// into a texture of its own (Kind::D3D11), which leaves the decoder's
// surface free at once (the decoded picture buffer never waits for the
// screen) and the CPU out of it.
#include "app/d3d11va_decoder.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first
#include <d3d11.h>
#include <dxgi.h>
#include <dxva.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/d3d11_device.h"
#include "app/frame_pool.h"
#include "app/nv12.h"
#include "codec/h264.h"
#include "codec/h264_dpb.h"
#include "codec/h264_syntax.h"

namespace urdpc {

namespace {

using Microsoft::WRL::ComPtr;

std::string narrow(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

std::string hr_text(HRESULT hr)
{
    char b[16];
    std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr));
    return b;
}

// A D3D11 device that decodes H.264 into NV12.
struct Device
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> video_ctx;
    std::string adapter;
    bool gpu = false;  // the shared device: pictures stay on it
    const d3d11::Device* shared = nullptr;
};

std::optional<Device> open_device(std::string* err, bool gpu)
{
    Device d;
    if (gpu) {
        const d3d11::Device* shared = d3d11::shared_device(err);
        if (!shared)
            return std::nullopt;
        d.dev = shared->dev;
        d.ctx = shared->ctx;
        d.gpu = true;
        d.shared = shared;
    } else {
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                       nullptr, 0, D3D11_SDK_VERSION, &d.dev, nullptr, &d.ctx);
        if (FAILED(hr)) {
            *err = "D3D11VA: no D3D11 device with video support (" + hr_text(hr) + ")";
            return std::nullopt;
        }
    }
    if (FAILED(d.dev.As(&d.video)) || FAILED(d.ctx.As(&d.video_ctx))) {
        *err = "D3D11VA: the device has no video interfaces";
        return std::nullopt;
    }
    // the device's context is used by one thread at a time; guarded all the
    // same (D3D11 does it cheaply), the decoder may move between threads
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(d.ctx.As(&mt)))
        mt->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(d.dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
        d.adapter = narrow(desc.Description);
    bool h264 = false;
    const UINT profiles = d.video->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < profiles && !h264; i++) {
        GUID g{};
        h264 = SUCCEEDED(d.video->GetVideoDecoderProfile(i, &g)) && g == D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
    }
    BOOL nv12 = FALSE;
    if (!h264 || FAILED(d.video->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_H264_VLD_NOFGT, DXGI_FORMAT_NV12, &nv12)) ||
        !nv12) {
        *err = "D3D11VA: " + (d.adapter.empty() ? std::string("the GPU") : d.adapter) + " does not decode H.264";
        return std::nullopt;
    }
    return d;
}

std::atomic<uint64_t> next_d3d_id{1};
std::atomic<uint64_t> next_d3d_serial{1};

// surfaces beyond what the stream needs (H264Dpb::surfaces): the GPU may
// still read a picture just given out while the next ones are decoded
constexpr uint32_t kSpareSurfaces = 2;

class D3d11vaDecoder final : public VideoDecoder
{
public:
    D3d11vaDecoder(Device dev, VideoRange range) : dev_(std::move(dev)), range_(range) {}

    std::string name() const override { return "D3D11VA (" + dev_.adapter + ")"; }

    // the device was lost (reset by Windows): make_video_decoder's wrapper
    // takes a new decoder, on a new device
    bool hung() const override { return lost_ || device_lost(); }

    bool decode(ByteView annexb, DecodedPicture* out) override
    {
        *out = {};
        if (!lost_ && device_lost()) {
            std::fprintf(stderr, "urdpc: D3D11VA: the device (%s) was lost\n", dev_.adapter.c_str());
            lost_ = true;
        }
        if (annexb.empty() || lost_)
            return false;
        bool ok = true;
        for (const ByteView unit : split_annexb(annexb)) {
            switch (unit[0] & 0x1F) {
            case kNalSps:
                if (auto s = parse_sps(unit)) {
                    tagged_full_ = sps_full_range(unit);
                    const auto m = sps_matrix(unit);
                    bt601_ = m && (*m == 5 || *m == 6);  // else BT.709, as RDP's AVC is
                    sps_[s->sps_id] = *s;
                } else {
                    ok = false;
                }
                break;
            case kNalPps: {
                const auto sid = pps_sps_id(unit);
                const auto it = sid ? sps_.find(*sid) : sps_.end();
                if (it == sps_.end()) {
                    ok = false;
                    break;
                }
                if (auto p = parse_pps(unit, it->second))
                    pps_[p->pps_id] = *p;
                else
                    ok = false;
                break;
            }
            case kNalSlice:
            case kNalIdr:
                if (!slice(unit))
                    ok = false;
                break;
            default: break;
            }
            if (!ok)
                break;
        }
        if (ok && open_)
            ok = finish();
        if (!ok) {
            abandon();
            return false;
        }
        // one picture per call: where several are due at once (an IDR
        // picture after reordered ones), the last
        const std::vector<int> due = dpb_.take_output();
        if (due.empty())
            return true;
        return copy_out(due.back(), out);
    }

private:
    struct Slice
    {
        ByteView unit;
        H264SliceHeader h;
    };

    // a slice: starts a picture, or adds to the one open
    bool slice(ByteView unit)
    {
        const auto pid = slice_pps_id(unit);
        const auto pit = pid ? pps_.find(*pid) : pps_.end();
        if (pit == pps_.end())
            return false;
        const auto sit = sps_.find(pit->second.sps_id);
        if (sit == sps_.end())
            return false;
        auto h = parse_slice_header(unit, sit->second, pit->second);
        if (!h)
            return false;
        if (open_ && h->first_mb_in_slice == 0 && !finish())
            return false;
        if (!open_ && !begin(sit->second, pit->second, *h))
            return false;
        slices_.push_back({unit, std::move(*h)});
        return true;
    }

    bool begin(const H264Sps& sps, const H264Pps& pps, const H264SliceHeader& h)
    {
        if (sps.chroma_format_idc != 1 || sps.bit_depth_luma_minus8 || sps.bit_depth_chroma_minus8 ||
            !sps.frame_mbs_only || pps.num_slice_groups_minus1 != 0 ||
            (sps.profile_idc != 66 && sps.profile_idc != 77 && sps.profile_idc != 100)) {
            if (!refused_)
                std::fprintf(stderr, "urdpc: D3D11VA: only 8-bit 4:2:0 frames, Baseline to High, are decoded\n");
            refused_ = true;
            return false;
        }
        if (!decoder_for(sps))
            return false;
        int surface = -1;
        const int count = static_cast<int>(views_.size());
        for (int i = 0; i < count; i++) {
            const int s = (next_surface_ + i) % count;
            if (!dpb_.holds(s)) {
                surface = s;
                break;
            }
        }
        if (surface < 0 || !dpb_.begin(sps, h, surface))
            return false;
        next_surface_ = (surface + 1) % count;
        sps_now_ = sps;
        pps_now_ = pps;
        open_ = true;
        return true;
    }

    // the decoder, its textures and their views for the SPS's size and picture buffer
    bool decoder_for(const H264Sps& sps)
    {
        const uint32_t w = sps.width_mbs() * 16, h = sps.height_mbs() * 16;
        const uint32_t count = H264Dpb::surfaces(sps) + kSpareSurfaces;
        if (decoder_ && w == coded_w_ && h == coded_h_ && count <= views_.size())
            return true;
        close_decoder();
        D3D11_VIDEO_DECODER_DESC desc{};
        desc.Guid = D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
        desc.SampleWidth = w;
        desc.SampleHeight = h;
        desc.OutputFormat = DXGI_FORMAT_NV12;
        UINT configs = 0;
        std::optional<D3D11_VIDEO_DECODER_CONFIG> short_slices;
        if (SUCCEEDED(dev_.video->GetVideoDecoderConfigCount(&desc, &configs)))
            for (UINT i = 0; i < configs && !short_slices; i++) {
                D3D11_VIDEO_DECODER_CONFIG c{};
                if (SUCCEEDED(dev_.video->GetVideoDecoderConfig(&desc, i, &c)) && c.ConfigBitstreamRaw == 2)
                    short_slices = c;
            }
        if (!short_slices) {
            std::fprintf(stderr, "urdpc: D3D11VA: %ux%u not decoded (no configuration for short slices)\n", w, h);
            return false;
        }
        HRESULT hr = dev_.video->CreateVideoDecoder(&desc, &*short_slices, &decoder_);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = count;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DECODER;
        if (SUCCEEDED(hr))
            hr = dev_.dev->CreateTexture2D(&td, nullptr, &surfaces_);
        views_.resize(count);
        next_surface_ = 0;
        for (uint32_t i = 0; SUCCEEDED(hr) && i < count; i++) {
            D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vd{};
            vd.DecodeProfile = D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
            vd.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
            vd.Texture2D.ArraySlice = i;
            hr = dev_.video->CreateVideoDecoderOutputView(surfaces_.Get(), &vd, &views_[i]);
        }
        td.ArraySize = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(hr))
            hr = dev_.dev->CreateTexture2D(&td, nullptr, &staging_);
        if (FAILED(hr)) {
            std::fprintf(stderr, "urdpc: D3D11VA: cannot decode %ux%u (%s)\n", w, h, hr_text(hr).c_str());
            close_decoder();
            return false;
        }
        coded_w_ = w;
        coded_h_ = h;
        id_ = next_d3d_id++;
        dpb_.reset();
        return true;
    }

    void close_decoder()
    {
        views_.clear();
        surfaces_.Reset();
        staging_.Reset();
        decoder_.Reset();
        coded_w_ = coded_h_ = 0;
    }

    // a buffer of the frame begun, filled from `data`
    bool put(D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void* data, size_t size)
    {
        void* p = nullptr;
        UINT room = 0;
        if (FAILED(dev_.video_ctx->GetDecoderBuffer(decoder_.Get(), type, &room, &p)))
            return false;
        const bool fits = size <= room;
        if (fits)
            std::memcpy(p, data, size);
        dev_.video_ctx->ReleaseDecoderBuffer(decoder_.Get(), type);
        return fits;
    }

    // the slices, each after a start code, into the bitstream buffer; their
    // places into `sc`; the bytes used
    std::optional<size_t> put_bitstream(std::vector<DXVA_Slice_H264_Short>* sc)
    {
        void* p = nullptr;
        UINT room = 0;
        if (FAILED(dev_.video_ctx->GetDecoderBuffer(decoder_.Get(), D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, &room, &p)))
            return std::nullopt;
        auto* b = static_cast<uint8_t*>(p);
        size_t pos = 0;
        bool fits = true;
        static constexpr uint8_t kStart[3] = {0, 0, 1};
        for (const Slice& s : slices_) {
            const size_t n = sizeof kStart + s.unit.size();
            if (n > room - pos) {
                fits = false;
                break;
            }
            std::memcpy(b + pos, kStart, sizeof kStart);
            std::memcpy(b + pos + sizeof kStart, s.unit.data(), s.unit.size());
            DXVA_Slice_H264_Short e{};
            e.BSNALunitDataLocation = static_cast<UINT>(pos);
            e.SliceBytesInBuffer = static_cast<UINT>(n);
            sc->push_back(e);
            pos += n;
        }
        if (fits && !sc->empty()) {
            // zeros up to a multiple of 128 bytes, the last slice's
            const size_t pad = std::min<size_t>(128 - (pos & 127), room - pos);
            std::memset(b + pos, 0, pad);
            pos += pad;
            sc->back().SliceBytesInBuffer += static_cast<UINT>(pad);
        }
        dev_.video_ctx->ReleaseDecoderBuffer(decoder_.Get(), D3D11_VIDEO_DECODER_BUFFER_BITSTREAM);
        if (!fits)
            return std::nullopt;
        return pos;
    }

    void picture_parameters(DXVA_PicParams_H264* pp) const
    {
        const H264Sps& s = sps_now_;
        const H264Pps& p = pps_now_;
        const H264SliceHeader& first = slices_.front().h;
        const H264Dpb::Frame& cur = dpb_.current();
        std::memset(pp, 0, sizeof *pp);
        pp->wFrameWidthInMbsMinus1 = static_cast<USHORT>(s.width_mbs() - 1);
        pp->wFrameHeightInMbsMinus1 = static_cast<USHORT>(s.height_mbs() - 1);
        pp->CurrPic.bPicEntry = static_cast<UCHAR>(cur.surface);
        pp->num_ref_frames = static_cast<UCHAR>(s.max_num_ref_frames);
        bool intra = true;
        for (const Slice& sl : slices_)
            intra = intra && sl.h.is_intra();
        unsigned bits = 0;
        bits |= unsigned{first.field_pic} << 0;
        bits |= unsigned{s.mb_adaptive_frame_field && !first.field_pic} << 1;
        bits |= unsigned{s.separate_colour_plane} << 2;
        bits |= (s.chroma_format_idc & 3u) << 4;
        bits |= unsigned{first.nal_ref_idc != 0} << 6;
        bits |= unsigned{p.constrained_intra_pred} << 7;
        bits |= unsigned{p.weighted_pred} << 8;
        bits |= (p.weighted_bipred_idc & 3u) << 9;
        bits |= 1u << 11;  // MbsConsecutiveFlag: no slice groups
        bits |= unsigned{s.frame_mbs_only} << 12;
        bits |= unsigned{p.transform_8x8_mode} << 13;
        bits |= unsigned{s.level_idc >= 31} << 14;  // MinLumaBipredSize8x8Flag
        bits |= unsigned{intra} << 15;
        pp->wBitFields = static_cast<USHORT>(bits);
        pp->bit_depth_luma_minus8 = static_cast<UCHAR>(s.bit_depth_luma_minus8);
        pp->bit_depth_chroma_minus8 = static_cast<UCHAR>(s.bit_depth_chroma_minus8);
        pp->Reserved16Bits = 3;  // as FFmpeg sends it
        pp->StatusReportFeedbackNumber = static_cast<UINT>(report_);
        pp->CurrFieldOrderCnt[0] = cur.top_poc;
        pp->CurrFieldOrderCnt[1] = cur.bottom_poc;
        const auto refs = dpb_.references();
        for (size_t i = 0; i < 16; i++) {
            if (i >= refs.size()) {
                pp->RefFrameList[i].bPicEntry = 0xff;
                continue;
            }
            const H264Dpb::Frame& f = *refs[i];
            pp->RefFrameList[i].bPicEntry = static_cast<UCHAR>(f.surface | (f.long_term ? 0x80 : 0));
            pp->FieldOrderCntList[i][0] = f.top_poc;
            pp->FieldOrderCntList[i][1] = f.bottom_poc;
            pp->FrameNumList[i] = static_cast<USHORT>(f.long_term ? f.long_term_frame_idx : f.frame_num);
            pp->UsedForReferenceFlags |= 3u << (2 * i);  // both fields: frames only
        }
        pp->pic_init_qs_minus26 = static_cast<CHAR>(p.pic_init_qs_minus26);
        pp->chroma_qp_index_offset = static_cast<CHAR>(p.chroma_qp_index_offset);
        pp->second_chroma_qp_index_offset = static_cast<CHAR>(p.second_chroma_qp_index_offset);
        pp->ContinuationFlag = 1;
        pp->pic_init_qp_minus26 = static_cast<CHAR>(p.pic_init_qp_minus26);
        pp->num_ref_idx_l0_active_minus1 = static_cast<UCHAR>(p.num_ref_idx_l0_default_active_minus1);
        pp->num_ref_idx_l1_active_minus1 = static_cast<UCHAR>(p.num_ref_idx_l1_default_active_minus1);
        pp->frame_num = static_cast<USHORT>(first.frame_num);
        pp->log2_max_frame_num_minus4 = static_cast<UCHAR>(s.log2_max_frame_num_minus4);
        pp->pic_order_cnt_type = static_cast<UCHAR>(s.poc_type);
        if (s.poc_type == 0)
            pp->log2_max_pic_order_cnt_lsb_minus4 = static_cast<UCHAR>(s.log2_max_poc_lsb_minus4);
        else if (s.poc_type == 1)
            pp->delta_pic_order_always_zero_flag = s.delta_pic_order_always_zero;
        pp->direct_8x8_inference_flag = s.direct_8x8_inference;
        pp->entropy_coding_mode_flag = p.entropy_coding_mode;
        pp->pic_order_present_flag = p.bottom_field_pic_order_in_frame_present;
        pp->deblocking_filter_control_present_flag = p.deblocking_filter_control_present;
        pp->redundant_pic_cnt_present_flag = p.redundant_pic_cnt_present;
    }

    // the open picture's slices to the GPU
    bool finish()
    {
        open_ = false;
        report_++;
        DXVA_PicParams_H264 pp;
        picture_parameters(&pp);
        // the lists as sent (zigzag order), as DXVA takes them
        DXVA_Qmatrix_H264 qm{};
        for (size_t i = 0; i < 6; i++)
            std::memcpy(qm.bScalingLists4x4[i], pps_now_.scaling.l4[i].data(), 16);
        for (size_t i = 0; i < 2; i++)
            std::memcpy(qm.bScalingLists8x8[i], pps_now_.scaling.l8[i].data(), 64);
        ID3D11VideoDecoderOutputView* view = views_[static_cast<size_t>(dpb_.current().surface)].Get();
        HRESULT hr = E_PENDING;
        // the GPU still busy with the surface: E_PENDING, asked again
        for (int tries = 0; tries < 100 && hr == E_PENDING; tries++) {
            hr = dev_.video_ctx->DecoderBeginFrame(decoder_.Get(), view, 0, nullptr);
            if (hr == E_PENDING)
                Sleep(1);
        }
        bool ok = SUCCEEDED(hr);
        if (ok) {
            std::vector<DXVA_Slice_H264_Short> sc;
            ok = put(D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, &pp, sizeof pp) &&
                 put(D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, &qm, sizeof qm);
            const std::optional<size_t> bytes = ok ? put_bitstream(&sc) : std::nullopt;
            ok = bytes && put(D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, sc.data(), sc.size() * sizeof sc[0]);
            if (ok) {
                const UINT mbs = sps_now_.width_mbs() * sps_now_.height_mbs();
                D3D11_VIDEO_DECODER_BUFFER_DESC d[4]{};
                d[0].BufferType = D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS;
                d[0].DataSize = sizeof pp;
                d[1].BufferType = D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX;
                d[1].DataSize = sizeof qm;
                d[2].BufferType = D3D11_VIDEO_DECODER_BUFFER_BITSTREAM;
                d[2].DataSize = static_cast<UINT>(*bytes);
                d[2].NumMBsInBuffer = mbs;
                d[3].BufferType = D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL;
                d[3].DataSize = static_cast<UINT>(sc.size() * sizeof sc[0]);
                d[3].NumMBsInBuffer = mbs;
                hr = dev_.video_ctx->SubmitDecoderBuffers(decoder_.Get(), 4, d);
                ok = SUCCEEDED(hr);
            }
            const HRESULT end = dev_.video_ctx->DecoderEndFrame(decoder_.Get());
            if (ok && FAILED(end)) {
                hr = end;
                ok = false;
            }
        }
        if (!ok)
            std::fprintf(stderr, "urdpc: D3D11VA: cannot decode a picture (%s)\n", hr_text(hr).c_str());
        slices_.clear();
        if (!ok)
            return false;
        dpb_.end();
        return true;
    }

    // after an error: nothing kept, the next IDR picture starts again
    void abandon()
    {
        open_ = false;
        slices_.clear();
        dpb_.reset();
    }

    bool copy_out(int index, DecodedPicture* out)
    {
        if (dev_.gpu)
            return gpu_out(index, out);
        dev_.ctx->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, surfaces_.Get(),
                                        D3D11CalcSubresource(0, static_cast<UINT>(index), 1), nullptr);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(dev_.ctx->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return false;
        const auto* base = static_cast<const uint8_t*>(m.pData);
        copy_picture(base, base + static_cast<size_t>(m.RowPitch) * coded_h_, m.RowPitch, out);
        dev_.ctx->Unmap(staging_.Get(), 0);
        return true;
    }

    // the picture, cropped, into a texture of the pool, on the GPU
    bool gpu_out(int index, DecodedPicture* out)
    {
        const uint32_t w = sps_now_.width(), h = sps_now_.height();
        const uint32_t x0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_left : 0;
        const uint32_t y0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_top : 0;
        // NV12 textures have even sizes: the picture's, rounded up
        const uint32_t tw = (w + 1) & ~1u, th = (h + 1) & ~1u;
        if (x0 + tw > coded_w_ || y0 + th > coded_h_)
            return false;
        if (!gpu_pool_)
            gpu_pool_ = std::make_shared<d3d11::TexturePool>(dev_.dev, DXGI_FORMAT_NV12);
        std::shared_ptr<d3d11::Picture> pic = gpu_pool_->take(tw, th);
        if (!pic)
            return false;
        const D3D11_BOX box{x0, y0, 0, x0 + tw, y0 + th, 1};
        dev_.ctx->CopySubresourceRegion(pic->texture.Get(), 0, 0, 0, 0, surfaces_.Get(),
                                        D3D11CalcSubresource(0, static_cast<UINT>(index), 1), &box);
        out->kind = DecodedPicture::Kind::D3D11;
        out->width = w;
        out->height = h;
        out->surface = id_;
        out->full_range = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        out->bt601 = bt601_;
        out->handle = std::static_pointer_cast<void>(pic);
        return true;
    }

    void copy_picture(const uint8_t* luma, const uint8_t* chroma, size_t pitch, DecodedPicture* out)
    {
        const size_t w = sps_now_.width(), h = sps_now_.height();
        const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        // the cropped picture's corner: frame_crop_left/top_offset, in pixels
        const size_t x0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_left : 0;
        const size_t y0 = sps_now_.frame_cropping ? 2 * sps_now_.crop_top : 0;
        std::shared_ptr<Frame> f = pool_->take(w * h + 2 * cw * ch);
        uint8_t* y = f->data.data();
        uint8_t* u = y + w * h;
        uint8_t* v = u + cw * ch;
        const uint8_t* sy = luma + y0 * pitch + x0;
        for (size_t r = 0; r < h; r++)
            std::memcpy(y + r * w, sy + r * pitch, w);
        const uint8_t* suv = chroma + (y0 / 2) * pitch + x0;
        for (size_t r = 0; r < ch; r++)
            split_chroma(suv + r * pitch, u + r * cw, v + r * cw, cw);
        const bool full = range_ == VideoRange::Auto ? tagged_full_.value_or(true) : range_ == VideoRange::Full;
        f->plane[0] = y;
        f->plane[1] = u;
        f->plane[2] = v;
        f->stride[0] = static_cast<int>(w);
        f->stride[1] = f->stride[2] = static_cast<int>(cw);
        f->serial = next_d3d_serial++;
        out->kind = DecodedPicture::Kind::I420;
        out->width = static_cast<uint32_t>(w);
        out->height = static_cast<uint32_t>(h);
        out->surface = id_;
        out->full_range = full;
        out->bt601 = bt601_;
        out->handle = std::static_pointer_cast<void>(std::static_pointer_cast<PlanarPicture>(f));
    }

    Device dev_;
    VideoRange range_;
    std::map<uint32_t, H264Sps> sps_;
    std::map<uint32_t, H264Pps> pps_;
    H264Sps sps_now_;
    H264Pps pps_now_;
    H264Dpb dpb_;
    std::vector<Slice> slices_;
    bool open_ = false;
    bool refused_ = false;
    ComPtr<ID3D11VideoDecoder> decoder_;
    ComPtr<ID3D11Texture2D> surfaces_;  // a slice for each of views_
    std::vector<ComPtr<ID3D11VideoDecoderOutputView>> views_;
    ComPtr<ID3D11Texture2D> staging_;  // a picture copied out through it
    bool lost_ = false;
    bool device_lost() const
    {
        return (dev_.shared && d3d11::lost(*dev_.shared)) || dev_.dev->GetDeviceRemovedReason() != S_OK;
    }
    int next_surface_ = 0;
    uint32_t coded_w_ = 0, coded_h_ = 0;
    uint32_t report_ = 0;  // StatusReportFeedbackNumber
    uint64_t id_ = 0;
    std::optional<bool> tagged_full_;
    bool bt601_ = false;
    std::shared_ptr<FramePool> pool_ = std::make_shared<FramePool>();
    std::shared_ptr<d3d11::TexturePool> gpu_pool_;  // the pictures on the GPU
};

}  // namespace

std::unique_ptr<VideoDecoder> make_d3d11va_decoder(std::string* err, VideoRange range)
{
    if (std::getenv("URDPC_NO_D3D11VA")) {  // A/B
        *err = "D3D11VA: off (URDPC_NO_D3D11VA)";
        return nullptr;
    }
    auto dev = open_device(err, d3d11::gpu_pictures());
    if (!dev)
        return nullptr;
    return std::make_unique<D3d11vaDecoder>(std::move(*dev), range);
}

}  // namespace urdpc
