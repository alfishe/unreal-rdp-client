# nv-codec-headers (FFmpeg's ffnvcodec), subset

The CUDA and NVDEC (cuvid) headers with their run-time loader: the hardware
decoder on Linux (`src/app/nvdec_decoder.cpp`) loads `libcuda.so.1` and
`libnvcuvid.so.1` from NVIDIA's driver when it starts, nothing is linked.

Version 12.1.14.0 (https://github.com/FFmpeg/nv-codec-headers), the files
`dynlink_cuda.h`, `dynlink_cuviddec.h`, `dynlink_nvcuvid.h` and
`dynlink_loader.h` and `nvEncodeAPI.h` (the loader includes it) unchanged. MIT licensed, see LICENSE and each file's header.
