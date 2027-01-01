// SPDX-License-Identifier: GPL-3.0-or-later
#include "codec/h264_dpb.h"

#include <algorithm>

namespace urdpc {
namespace {

// [H.264] table A-1: MaxDpbMbs by level_idc (9: level 1b)
uint32_t max_dpb_mbs(uint8_t level)
{
    if (level <= 10 || level == 9)
        return 396;
    if (level <= 11)
        return 900;
    if (level <= 20)
        return 2376;
    if (level <= 21)
        return 4752;
    if (level <= 30)
        return 8100;
    if (level <= 31)
        return 18000;
    if (level <= 32)
        return 20480;
    if (level <= 41)
        return 32768;
    if (level <= 42)
        return 34816;
    if (level <= 50)
        return 110400;
    if (level <= 52)
        return 184320;
    return 696320;
}

uint32_t max_refs(const H264Sps& sps) { return std::max(sps.max_num_ref_frames, 1u); }

// the decoded picture buffer's size in frames, the current one not counted
uint32_t dpb_frames(const H264Sps& sps)
{
    const uint32_t mbs = sps.width_mbs() * sps.height_mbs();
    uint32_t n = std::min(max_dpb_mbs(sps.level_idc) / std::max(mbs, 1u), 16u);
    if (sps.max_dec_frame_buffering)
        n = std::min(std::max(*sps.max_dec_frame_buffering, 1u), 16u);
    return std::max(n, max_refs(sps));
}

}  // namespace

bool H264Dpb::begin(const H264Sps& sps, const H264SliceHeader& first, int surface)
{
    if (!sps.frame_mbs_only || first.field_pic)
        return false;
    if (!first.idr() && !started_)
        return false;
    max_frame_num_ = sps.max_frame_num();
    max_refs_ = max_refs(sps);
    dpb_frames_ = dpb_frames(sps);
    if (first.is_b())
        b_seen_ = true;
    said_reorder_ = sps.max_num_reorder_frames;
    reorder_ = said_reorder_ ? std::min(*said_reorder_, dpb_frames_) : (b_seen_ ? dpb_frames_ : 0);

    if (first.idr()) {
        started_ = true;
        prev_poc_msb_ = prev_poc_lsb_ = 0;
        prev_frame_num_ = prev_ref_frame_num_ = 0;
        prev_frame_num_offset_ = 0;
    } else if (first.frame_num != prev_ref_frame_num_ && first.frame_num != (prev_ref_frame_num_ + 1) % max_frame_num_) {
        // frames left out (8.2.5.2): "non-existing" ones take their places
        if (!sps.gaps_in_frame_num_allowed)
            return false;
        for (uint32_t n = (prev_ref_frame_num_ + 1) % max_frame_num_; n != first.frame_num;
             n = (n + 1) % max_frame_num_) {
            for (Frame& f : frames_)
                if (f.short_term)
                    f.frame_num_wrap = static_cast<int32_t>(f.frame_num) -
                                       (f.frame_num > n ? static_cast<int32_t>(max_frame_num_) : 0);
            sliding_window(max_refs_);
            Frame g;
            g.frame_num = n;
            g.frame_num_wrap = static_cast<int32_t>(n);
            g.short_term = true;
            frames_.push_back(g);
            drop_unused();
            if (prev_frame_num_ > n)
                prev_frame_num_offset_ += static_cast<int32_t>(max_frame_num_);
            prev_frame_num_ = prev_ref_frame_num_ = n;
        }
    }
    for (Frame& f : frames_)
        if (f.short_term)
            f.frame_num_wrap = static_cast<int32_t>(f.frame_num) -
                               (f.frame_num > first.frame_num ? static_cast<int32_t>(max_frame_num_) : 0);

    // picture order count (8.2.1)
    int64_t top = 0, bottom = 0;
    if (sps.poc_type == 0) {
        const auto lsb = static_cast<int32_t>(first.poc_lsb);
        const auto max = static_cast<int32_t>(sps.max_poc_lsb());
        int32_t msb = prev_poc_msb_;
        if (lsb < prev_poc_lsb_ && prev_poc_lsb_ - lsb >= max / 2)
            msb = prev_poc_msb_ + max;
        else if (lsb > prev_poc_lsb_ && lsb - prev_poc_lsb_ > max / 2)
            msb = prev_poc_msb_ - max;
        cur_poc_msb_ = msb;
        top = int64_t{msb} + lsb;
        bottom = top + first.delta_poc_bottom;
    } else {
        if (first.idr())
            frame_num_offset_ = 0;
        else if (prev_frame_num_ > first.frame_num)
            frame_num_offset_ = prev_frame_num_offset_ + static_cast<int32_t>(max_frame_num_);
        else
            frame_num_offset_ = prev_frame_num_offset_;
        if (sps.poc_type == 1) {
            const auto n = static_cast<int64_t>(sps.offset_for_ref_frame.size());
            int64_t abs = n ? int64_t{frame_num_offset_} + first.frame_num : 0;
            if (first.nal_ref_idc == 0 && abs > 0)
                abs--;
            int64_t expected = 0;
            if (abs > 0) {
                int64_t per_cycle = 0;
                for (int32_t o : sps.offset_for_ref_frame)
                    per_cycle += o;
                const int64_t cycle = (abs - 1) / n, in_cycle = (abs - 1) % n;
                expected = cycle * per_cycle;
                for (int64_t i = 0; i <= in_cycle; i++)
                    expected += sps.offset_for_ref_frame[static_cast<size_t>(i)];
            }
            if (first.nal_ref_idc == 0)
                expected += sps.offset_for_non_ref_pic;
            top = expected + first.delta_poc[0];
            bottom = top + sps.offset_for_top_to_bottom_field + first.delta_poc[1];
        } else {
            const int64_t t = int64_t{frame_num_offset_} + first.frame_num;
            top = bottom = first.idr() ? 0 : first.nal_ref_idc == 0 ? 2 * t - 1 : 2 * t;
        }
    }
    cur_ = Frame{};
    cur_.surface = surface;
    cur_.frame_num = first.frame_num;
    cur_.frame_num_wrap = static_cast<int32_t>(first.frame_num);
    cur_.top_poc = static_cast<int32_t>(top);
    cur_.bottom_poc = static_cast<int32_t>(bottom);
    first_ = first;
    cur_mmco5_ = std::any_of(first.mmcos.begin(), first.mmcos.end(), [](const Mmco& m) { return m.op == 5; });
    cur_long_ = false;
    return true;
}

bool H264Dpb::lists(const H264SliceHeader& slice, std::vector<const Frame*>* l0,
                    std::vector<const Frame*>* l1) const
{
    l0->clear();
    l1->clear();
    if (slice.is_intra())
        return true;
    std::vector<const Frame*> shorts, longs;
    for (const Frame& f : frames_) {
        if (f.short_term)
            shorts.push_back(&f);
        else if (f.long_term)
            longs.push_back(&f);
    }
    std::sort(longs.begin(), longs.end(),
              [](const Frame* a, const Frame* b) { return a->long_term_frame_idx < b->long_term_frame_idx; });
    std::vector<const Frame*> init[2];
    if (!slice.is_b()) {
        std::sort(shorts.begin(), shorts.end(),
                  [](const Frame* a, const Frame* b) { return a->frame_num_wrap > b->frame_num_wrap; });
        init[0] = shorts;
        init[0].insert(init[0].end(), longs.begin(), longs.end());
    } else {
        const int32_t poc = cur_.poc();
        std::vector<const Frame*> before, after;
        for (const Frame* f : shorts)
            (f->poc() < poc ? before : after).push_back(f);
        std::sort(before.begin(), before.end(), [](const Frame* a, const Frame* b) { return a->poc() > b->poc(); });
        std::sort(after.begin(), after.end(), [](const Frame* a, const Frame* b) { return a->poc() < b->poc(); });
        init[0] = before;
        init[0].insert(init[0].end(), after.begin(), after.end());
        init[0].insert(init[0].end(), longs.begin(), longs.end());
        init[1] = after;
        init[1].insert(init[1].end(), before.begin(), before.end());
        init[1].insert(init[1].end(), longs.begin(), longs.end());
        if (init[1].size() > 1 && init[0] == init[1])
            std::swap(init[1][0], init[1][1]);
    }
    const auto cur_pic_num = static_cast<int32_t>(first_.frame_num);
    const auto max_pic_num = static_cast<int32_t>(max_frame_num_);
    for (int x = 0; x < (slice.is_b() ? 2 : 1); x++) {
        std::vector<const Frame*>& list = x == 0 ? *l0 : *l1;
        const size_t n = slice.num_ref_idx_active_minus1[x] + 1;
        list = init[x];
        list.resize(n, nullptr);
        if (slice.mods[x].empty())
            continue;
        // 8.2.4.3: each names a picture that goes to the next index, its
        // other place in the list given up
        list.resize(n + 1, nullptr);
        int32_t pred = cur_pic_num;
        size_t idx = 0;
        for (const RefListModification& m : slice.mods[x]) {
            if (idx >= n)
                return false;
            const Frame* pic = nullptr;
            int32_t pic_num = 0;
            if (m.idc < 2) {
                const int64_t abs = int64_t{m.value} + 1;
                if (abs > max_pic_num)
                    return false;
                int64_t no_wrap = m.idc == 0 ? pred - abs : pred + abs;
                if (no_wrap < 0)
                    no_wrap += max_pic_num;
                else if (no_wrap >= max_pic_num)
                    no_wrap -= max_pic_num;
                pred = static_cast<int32_t>(no_wrap);
                pic_num = pred > cur_pic_num ? pred - max_pic_num : pred;
                for (const Frame* f : shorts)
                    if (f->frame_num_wrap == pic_num)
                        pic = f;
            } else {
                for (const Frame* f : longs)
                    if (f->long_term_frame_idx == m.value)
                        pic = f;
            }
            if (!pic)
                return false;
            for (size_t c = n; c > idx; c--)
                list[c] = list[c - 1];
            list[idx++] = pic;
            size_t k = idx;
            for (size_t c = idx; c <= n; c++)
                if (list[c] != pic)
                    list[k++] = list[c];
            for (; k <= n; k++)
                list[k] = nullptr;
        }
        list.resize(n);
    }
    return true;
}

std::vector<const H264Dpb::Frame*> H264Dpb::references() const
{
    std::vector<const Frame*> r;
    for (const Frame& f : frames_)
        if (f.reference() && f.surface >= 0)
            r.push_back(&f);
    return r;
}

H264Dpb::Frame* H264Dpb::short_term_by_pic_num(int32_t pic_num)
{
    for (Frame& f : frames_)
        if (f.short_term && f.frame_num_wrap == pic_num)
            return &f;
    return nullptr;
}

H264Dpb::Frame* H264Dpb::long_term_by_pic_num(uint32_t pic_num)
{
    for (Frame& f : frames_)
        if (f.long_term && f.long_term_frame_idx == pic_num)
            return &f;
    return nullptr;
}

void H264Dpb::sliding_window(uint32_t max_refs)
{
    for (;;) {
        uint32_t refs = 0;
        Frame* oldest = nullptr;
        for (Frame& f : frames_) {
            refs += f.reference() ? 1 : 0;
            if (f.short_term && (!oldest || f.frame_num_wrap < oldest->frame_num_wrap))
                oldest = &f;
        }
        if (refs < max_refs || !oldest)
            return;
        oldest->short_term = false;
    }
}

void H264Dpb::mmco(const Mmco& m)
{
    const auto cur_pic_num = static_cast<int32_t>(first_.frame_num);
    switch (m.op) {
    case 1:
        if (Frame* f = short_term_by_pic_num(cur_pic_num - static_cast<int32_t>(m.difference_of_pic_nums_minus1) - 1))
            f->short_term = false;
        break;
    case 2:
        if (Frame* f = long_term_by_pic_num(m.long_term_pic_num))
            f->long_term = false;
        break;
    case 3: {
        Frame* f = short_term_by_pic_num(cur_pic_num - static_cast<int32_t>(m.difference_of_pic_nums_minus1) - 1);
        if (!f)
            break;
        for (Frame& g : frames_)
            if (g.long_term && g.long_term_frame_idx == m.long_term_frame_idx && &g != f)
                g.long_term = false;
        f->short_term = false;
        f->long_term = true;
        f->long_term_frame_idx = m.long_term_frame_idx;
        break;
    }
    case 4:
        max_long_term_idx_ = static_cast<int32_t>(m.max_long_term_frame_idx_plus1) - 1;
        for (Frame& g : frames_)
            if (g.long_term && static_cast<int32_t>(g.long_term_frame_idx) > max_long_term_idx_)
                g.long_term = false;
        break;
    case 5:
        for (Frame& g : frames_)
            g.short_term = g.long_term = false;
        max_long_term_idx_ = -1;
        output_all();
        break;
    case 6:
        for (Frame& g : frames_)
            if (g.long_term && g.long_term_frame_idx == m.long_term_frame_idx)
                g.long_term = false;
        cur_long_ = true;
        cur_.long_term = true;
        cur_.long_term_frame_idx = m.long_term_frame_idx;
        break;
    default: break;
    }
}

void H264Dpb::end()
{
    const bool idr = first_.idr();
    if (idr) {
        for (Frame& f : frames_)
            f.short_term = f.long_term = false;
        output_all();  // what waits is shown before the new sequence
    }
    if (first_.nal_ref_idc != 0) {
        if (idr) {
            if (first_.long_term_reference) {
                cur_.long_term = true;
                cur_.long_term_frame_idx = 0;
                max_long_term_idx_ = 0;
            } else {
                cur_.short_term = true;
                max_long_term_idx_ = -1;
            }
        } else {
            if (first_.adaptive_marking) {
                for (const Mmco& m : first_.mmcos)
                    mmco(m);
            } else {
                sliding_window(max_refs_);
            }
            if (!cur_long_)
                cur_.short_term = true;
            // a stream marking more than it may (with the current one): the oldest go
            sliding_window(max_refs_);
        }
    }
    if (cur_mmco5_) {
        const int32_t t = cur_.poc();
        cur_.top_poc -= t;
        cur_.bottom_poc -= t;
        cur_.frame_num = 0;
        cur_.frame_num_wrap = 0;
    }
    prev_frame_num_offset_ = cur_mmco5_ ? 0 : frame_num_offset_;
    prev_frame_num_ = cur_mmco5_ ? 0 : first_.frame_num;
    if (first_.nal_ref_idc != 0) {
        prev_ref_frame_num_ = cur_mmco5_ ? 0 : first_.frame_num;
        prev_poc_msb_ = cur_mmco5_ ? 0 : cur_poc_msb_;
        prev_poc_lsb_ = cur_mmco5_ ? cur_.top_poc : static_cast<int32_t>(first_.poc_lsb);
    }
    cur_.waiting = true;
    frames_.push_back(cur_);
    cur_ = Frame{};
    drop_unused();
    bump();
}

void H264Dpb::output_all()
{
    std::vector<Frame*> w;
    for (Frame& f : frames_)
        if (f.waiting)
            w.push_back(&f);
    std::stable_sort(w.begin(), w.end(), [](const Frame* a, const Frame* b) { return a->poc() < b->poc(); });
    for (Frame* f : w) {
        f->waiting = false;
        if (f->surface >= 0)
            out_.push_back(f->surface);
    }
}

void H264Dpb::bump()
{
    for (;;) {
        Frame* first = nullptr;
        uint32_t waiting = 0;
        for (Frame& f : frames_) {
            if (!f.waiting)
                continue;
            waiting++;
            if (!first || f.poc() < first->poc())
                first = &f;
        }
        // held back as the stream may reorder, and never beyond what the
        // buffer takes
        if (!first || (waiting <= reorder_ && frames_.size() <= dpb_frames_))
            break;
        first->waiting = false;
        if (first->surface >= 0)
            out_.push_back(first->surface);
        drop_unused();
    }
}

void H264Dpb::drop_unused()
{
    frames_.erase(std::remove_if(frames_.begin(), frames_.end(),
                                 [](const Frame& f) { return !f.reference() && !f.waiting; }),
                  frames_.end());
}

std::vector<int> H264Dpb::take_output()
{
    std::vector<int> o;
    o.swap(out_);
    return o;
}

std::vector<int> H264Dpb::flush()
{
    output_all();
    drop_unused();
    return take_output();
}

uint32_t H264Dpb::surfaces(const H264Sps& sps)
{
    // bump() keeps no more than dpb_frames, and no more waiting than the
    // stream says; one that says nothing may turn to B slices any time
    const uint32_t frames = dpb_frames(sps);
    const uint32_t reorder = sps.max_num_reorder_frames ? std::min(*sps.max_num_reorder_frames, frames) : frames;
    return std::min(frames, max_refs(sps) + reorder) + 1;
}

bool H264Dpb::holds(int surface) const
{
    if (cur_.surface == surface && surface >= 0)
        return true;
    for (const Frame& f : frames_)
        if (f.surface == surface)
            return true;
    return false;
}

void H264Dpb::reset()
{
    frames_.clear();
    out_.clear();
    cur_ = Frame{};
    started_ = false;
    max_long_term_idx_ = -1;
    prev_poc_msb_ = prev_poc_lsb_ = 0;
    prev_frame_num_ = prev_ref_frame_num_ = 0;
    prev_frame_num_offset_ = frame_num_offset_ = 0;
}

}  // namespace urdpc
