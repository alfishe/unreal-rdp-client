# Vendored OpenH264 2.7.0 (Cisco, BSD-2-Clause, 3rdparty/openh264/LICENSE):
# the H.264 decoder only (codec/api, codec/common, codec/decoder).
#
#   urdp3p_openh264   static, the WelsCreateDecoder API (wels/codec_api.h)
#
# SIMD (URDPC_OPENH264_ASM, on by default): OpenH264's own assembly, NEON on
# arm64 (.S, the C compiler assembles it), MMX/SSE2/SSSE3/SSE4.1/AVX2 on
# x86-64 (nasm). The decoder picks the routines at run time from the CPU's
# features and keeps the C++ ones for what the CPU lacks. Without the option,
# or without nasm on x86-64, the C++ routines only.
#
# Local change (codec/decoder/core/src/decoder.cpp, marked "urdpc"):
# WelsDec::UrdpcSetCpuFlagMask() masks the CPU features new decoders use, so
# the C++ routines can be chosen at run time. codec/decoder/plus/src/
# welsDecoderExt.cpp (ReorderPicturesInDisplay): Main and High pictures go out
# as soon as they are decoded while no B slice came (or the SPS rules out
# reordering), not one access unit later.
# common/src/common_tables.cpp, common/inc/wels_common_defs.h,
# decoder/core/src/au_parser.cpp: levels 6, 6.1 and 6.2 (4K streams from
# NVENC say 6.0; OpenH264 refused their SPS).
# decoder/core/src/rec_mb.cpp: explicit weighted prediction with SSE2/NEON
# and nothing done for the default weights.
# decoder/core/src/urdpc_simd.cpp (new), decoder.cpp, decode_mb_aux.h:
# SSE2/NEON versions of routines OpenH264 has in C only (8x8 inverse
# transform), tested against the C ones (tests/test_openh264_simd.cpp).
# decoder/core/src/deblocking.cpp (DeblockingBsMarginalMBAvcbase): the
# deblocking strengths across macroblock edges with the pointers loaded
# once and the whole edge compared at once in the common case (a still
# desktop), tested against the original (tests/test_openh264_simd.cpp).
# decoder/core/src/decode_slice.cpp: a skipped macroblock's vectors in
# 64-bit stores.
# common/src/mc.cpp (McChroma_neon, McChroma_AArch64_neon): chroma blocks at
# whole-pixel positions are copied, as the C and x86 versions do; the ARM ones
# tested the position plus vector for zero, which held for the top left block
# only, and ran every other block through the bilinear filter (weights 64, 0,
# 0, 0). The chroma motion compensation was a tenth of the decoding time of
# a desktop video; tested against the C one (tests/test_openh264_simd.cpp).
# decoder/core/inc/dec_golomb.h (GetPrefixBits, GetLeadingZeroBits): the bit
# readers' leading zero counts with one clz instead of branches and tables
# (GCC and Clang; tested against the originals in test_openh264_simd.cpp).
# decoder/core/src/decoder_core.cpp (CheckRefPicturesComplete): when every
# picture the slice's reference indices can name is complete, no walk over
# the slice's macroblocks.
# Zero copy: decoder/core/inc/picture.h, decoder.h, src/pic_queue.cpp,
# decoder.cpp, plus/src/welsDecoderExt.cpp (UrdpcHoldOutput,
# UrdpcReleaseOutput): the application holds a returned picture while it
# shows it; a held picture is not decoded into, nor freed with its queue
# (freed when let go), and the queue has a few buffers more for them
# (src/app/openh264_decoder.cpp, tests/test_openh264_decoder.cpp).
# Picture buffers from the application: decoder/core/inc/picture.h,
# decoder_context.h, src/pic_queue.cpp, plus/inc/welsDecoderExt.h,
# plus/src/welsDecoderExt.cpp (UrdpcSetPictureAllocator, UrdpcPictureCookie):
# on macOS each picture is decoded into an IOSurface the screen shows.
include_guard(GLOBAL)
set(_oh264 ${CMAKE_CURRENT_LIST_DIR}/openh264/codec)
option(URDPC_OPENH264_ASM "OpenH264 with its SIMD assembly (NEON, SSE2/AVX2)" ON)

file(GLOB _oh264_sources
     ${_oh264}/common/src/*.cpp
     ${_oh264}/decoder/core/src/*.cpp
     ${_oh264}/decoder/plus/src/*.cpp)

set(_oh264_simd "C++ only")
set(_oh264_defs)
set(_oh264_asm_inc)
set(_oh264_iface)  # for tests: which SIMD routines exist
if(URDPC_OPENH264_ASM)
  string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _cpu)
  if(CMAKE_OSX_ARCHITECTURES)
    string(TOLOWER "${CMAKE_OSX_ARCHITECTURES}" _cpu)
  endif()
  if(_cpu MATCHES "^(arm64|aarch64)$" AND NOT MSVC)
    list(APPEND _oh264_sources
         ${_oh264}/common/arm64/copy_mb_aarch64_neon.S
         ${_oh264}/common/arm64/deblocking_aarch64_neon.S
         ${_oh264}/common/arm64/expand_picture_aarch64_neon.S
         ${_oh264}/common/arm64/intra_pred_common_aarch64_neon.S
         ${_oh264}/common/arm64/mc_aarch64_neon.S
         ${_oh264}/decoder/core/arm64/block_add_aarch64_neon.S
         ${_oh264}/decoder/core/arm64/intra_pred_aarch64_neon.S)
    enable_language(ASM)
    set(_oh264_defs HAVE_NEON_AARCH64)
    set(_oh264_asm_inc ${_oh264}/common/arm64)
    set(_oh264_simd "NEON")
    set(_oh264_iface URDPC_OPENH264_NEON)
  elseif(_cpu MATCHES "^(x86_64|amd64)$")
    include(CheckLanguage)
    check_language(ASM_NASM)
    if(CMAKE_ASM_NASM_COMPILER)
      enable_language(ASM_NASM)
      set(_oh264_nasm
          ${_oh264}/common/x86/cpuid.asm
          ${_oh264}/common/x86/dct.asm
          ${_oh264}/common/x86/deblock.asm
          ${_oh264}/common/x86/expand_picture.asm
          ${_oh264}/common/x86/intra_pred_com.asm
          ${_oh264}/common/x86/mb_copy.asm
          ${_oh264}/common/x86/mc_chroma.asm
          ${_oh264}/common/x86/mc_luma.asm
          ${_oh264}/common/x86/satd_sad.asm
          ${_oh264}/common/x86/vaa.asm
          ${_oh264}/decoder/core/x86/dct.asm
          ${_oh264}/decoder/core/x86/intra_pred.asm)
      if(WIN32)
        set(_nasm_defs -DWIN64)
      elseif(APPLE)
        set(_nasm_defs -DUNIX64 -DPREFIX)
      else()
        set(_nasm_defs -DUNIX64)
      endif()
      # the object format comes from CMake (elf64, macho64, win64)
      set_source_files_properties(${_oh264_nasm} PROPERTIES
          COMPILE_OPTIONS "${_nasm_defs};-DHAVE_AVX2;-I${_oh264}/common/x86/")
      list(APPEND _oh264_sources ${_oh264_nasm})
      set(_oh264_defs X86_ASM HAVE_AVX2)
      set(_oh264_simd "SSE2/AVX2")
      set(_oh264_iface URDPC_OPENH264_SSE2)
    else()
      message(STATUS "OpenH264: no nasm, the C++ routines only")
    endif()
  endif()
endif()
message(STATUS "OpenH264 decoder SIMD: ${_oh264_simd}")

add_library(urdp3p_openh264 STATIC ${_oh264_sources})
target_include_directories(urdp3p_openh264 SYSTEM PUBLIC ${_oh264}/api)
target_include_directories(urdp3p_openh264 PRIVATE ${_oh264}/api/wels ${_oh264}/common/inc
                                                   ${_oh264}/decoder/core/inc ${_oh264}/decoder/plus/inc
                                                   ${_oh264_asm_inc})
target_compile_definitions(urdp3p_openh264 PRIVATE ${_oh264_defs})
# what the build chose, for the decoder's name in the log
target_compile_definitions(urdp3p_openh264 INTERFACE URDPC_OPENH264_SIMD="${_oh264_simd}" ${_oh264_iface})
if(MSVC)
  target_compile_options(urdp3p_openh264 PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/w>)
else()
  target_compile_options(urdp3p_openh264 PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-w>)
  find_package(Threads REQUIRED)
  target_link_libraries(urdp3p_openh264 PRIVATE Threads::Threads)
endif()
