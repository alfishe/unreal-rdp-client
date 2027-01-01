// SPDX-License-Identifier: GPL-3.0-or-later
// The H.264 decoding process around the pictures themselves ([H.264] 8.2):
// picture order counts, reference picture lists (initialised and
// modified), reference marking (sliding window, memory management control
// operations) and the order pictures are shown in. What a hardware decoder
// without a parser of its own (VA-API) leaves to its caller; the pictures
// are the caller's (surface numbers).
//
// Frames only: the decoders built on it refuse interlaced streams.
//
// Output: a picture is shown as soon as no later one can come before it.
// Streams that say how many may (the VUI's max_num_reorder_frames; RDP's
// encoders say 0) are held back that many; streams that do not are shown in
// decoding order until a B slice comes, then held back as many as the
// decoded picture buffer takes.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "codec/h264_syntax.h"

namespace urdpc {

class H264Dpb
{
public:
    struct Frame
    {
        int surface = -1;  // the caller's; -1 for frames a frame_num gap left out
        uint32_t frame_num = 0;
        int32_t frame_num_wrap = 0;
        bool short_term = false;
        bool long_term = false;
        uint32_t long_term_frame_idx = 0;
        int32_t top_poc = 0;
        int32_t bottom_poc = 0;
        bool waiting = false;  // to be shown
        int32_t poc() const { return top_poc < bottom_poc ? top_poc : bottom_poc; }
        bool reference() const { return short_term || long_term; }
    };

    // The first slice of a new picture, to be decoded into `surface`. False
    // if the stream cannot go on (a frame_num gap it does not allow, fields):
    // reset() and wait for an IDR picture.
    bool begin(const H264Sps& sps, const H264SliceHeader& first, int surface);
    const Frame& current() const { return cur_; }
    // A slice's reference lists (num_ref_idx_active of each, list 1 for B
    // only), modified as it says; null where there is no picture. False if
    // it names a picture there is none of.
    bool lists(const H264SliceHeader& slice, std::vector<const Frame*>* l0, std::vector<const Frame*>* l1) const;
    // The reference frames now (VA-API's ReferenceFrames), gaps' frames left out.
    std::vector<const Frame*> references() const;
    // The current picture decoded: marked, stored, and what may be shown now.
    void end();
    // The surfaces to show, in order, since the last call.
    std::vector<int> take_output();
    // Every picture still waiting, in order (the end of the stream).
    std::vector<int> flush();
    // Whether the surface is still needed (a reference, or to be shown).
    bool holds(int surface) const;
    // Everything dropped (after an error): nothing is shown, the next
    // picture must be an IDR one.
    void reset();
    // The most surfaces a stream with this SPS needs at once: those held
    // (references, pictures waiting to be shown) and the current one.
    static uint32_t surfaces(const H264Sps& sps);
    // How many pictures may wait to be shown (0: none, shown when decoded).
    uint32_t reorder_depth() const { return reorder_; }

private:
    void sliding_window(uint32_t max_refs);
    void mmco(const Mmco& m);
    void output_all();
    void bump();
    void drop_unused();
    Frame* short_term_by_pic_num(int32_t pic_num);
    Frame* long_term_by_pic_num(uint32_t pic_num);

    std::vector<Frame> frames_;  // the decoded picture buffer, current excluded
    std::vector<int> out_;
    Frame cur_;
    H264SliceHeader first_;  // the current picture's first slice
    uint32_t max_frame_num_ = 16;
    uint32_t max_refs_ = 1;
    uint32_t reorder_ = 0;
    std::optional<uint32_t> said_reorder_;
    uint32_t dpb_frames_ = 16;
    bool b_seen_ = false;
    bool started_ = false;  // an IDR picture came since the last reset
    int32_t max_long_term_idx_ = -1;  // -1: no long-term frame indices
    bool cur_mmco5_ = false;
    bool cur_long_ = false;
    // the previous pictures', for order counts and gaps
    int32_t prev_poc_msb_ = 0;
    int32_t prev_poc_lsb_ = 0;
    uint32_t prev_frame_num_ = 0;
    int32_t prev_frame_num_offset_ = 0;
    uint32_t prev_ref_frame_num_ = 0;
    int32_t frame_num_offset_ = 0;
    int32_t cur_poc_msb_ = 0;
};

}  // namespace urdpc
