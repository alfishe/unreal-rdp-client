// SPDX-License-Identifier: GPL-3.0-or-later
// Makes tests/data/h264dpb/ltr_openh264.h264: OpenH264's encoder with long-term
// references on (camera mode): an IDR picture marked long-term, memory
// management operations 1, 4 and 6, and P slices that pick a long-term
// picture (modification_of_pic_nums_idc 2). Not built with the project: it
// needs OpenH264's API headers (wels/*.h) and its library, e.g.
//   g++ -O2 -I<openh264 include dir> tools/make_ltr_stream.cpp -o make_ltr_stream -lopenh264
//   ffmpeg -f lavfi -i testsrc2=s=320x240:r=30,noise=alls=6:allf=t -frames:v 30 \
//          -pix_fmt yuv420p -f rawvideo - | ./make_ltr_stream 320 240 30 0 2 5 > ltr_openh264.h264
// Arguments: width height frames mode(0 camera, 1 screen) ltr-count ltr-mark-period;
// I420 frames on stdin, Annex B on stdout.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "wels/codec_api.h"
int main(int argc, char** argv)
{
    if (argc < 7) return 2;
    const int w = atoi(argv[1]), h = atoi(argv[2]), n = atoi(argv[3]);
    ISVCEncoder* e = nullptr;
    if (WelsCreateSVCEncoder(&e) || !e) return 3;
    SEncParamExt p;
    e->GetDefaultParams(&p);
    p.iUsageType = atoi(argv[4]) ? SCREEN_CONTENT_REAL_TIME : CAMERA_VIDEO_REAL_TIME;
    p.iPicWidth = w; p.iPicHeight = h; p.fMaxFrameRate = 30; p.iTargetBitrate = 400000;
    p.iRCMode = RC_QUALITY_MODE; p.iSpatialLayerNum = 1; p.iTemporalLayerNum = 1;
    p.sSpatialLayers[0].iVideoWidth = w; p.sSpatialLayers[0].iVideoHeight = h;
    p.sSpatialLayers[0].fFrameRate = 30; p.sSpatialLayers[0].iSpatialBitrate = 400000;
    p.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
    p.bEnableLongTermReference = true; p.iLTRRefNum = atoi(argv[5]); p.iLtrMarkPeriod = (unsigned)atoi(argv[6]);
    p.iNumRefFrame = AUTO_REF_PIC_COUNT; p.uiIntraPeriod = 0; p.iMultipleThreadIdc = 1;
    p.bEnableFrameSkip = false;
    if (e->InitializeExt(&p)) return 4;
    std::vector<unsigned char> f(w * h * 3 / 2);
    for (int i = 0; i < n; i++) {
        if (fread(f.data(), 1, f.size(), stdin) != f.size()) break;
        SSourcePicture s{}; s.iColorFormat = videoFormatI420; s.iPicWidth = w; s.iPicHeight = h;
        s.iStride[0] = w; s.iStride[1] = s.iStride[2] = w / 2;
        s.pData[0] = f.data(); s.pData[1] = f.data() + w * h; s.pData[2] = s.pData[1] + w * h / 4;
        s.uiTimeStamp = i * 33;
        SFrameBSInfo info{};
        if (e->EncodeFrame(&s, &info)) return 5;
        for (int l = 0; l < info.iLayerNum; l++) {
            const SLayerBSInfo& L = info.sLayerInfo[l];
            int sz = 0; for (int k = 0; k < L.iNalCount; k++) sz += L.pNalLengthInByte[k];
            fwrite(L.pBsBuf, 1, sz, stdout);
        }
    }
    e->Uninitialize(); WelsDestroySVCEncoder(e);
    return 0;
}
