# Vendored sound codec libraries (3rdparty/README.md): static, portable C/C++
# (no SIMD paths: 48 kHz stereo needs a fraction of a core either way).
#
#   urdp3p_opus     Opus 1.5.2, float, without the DNN extensions
#   urdp3p_fdkaac   Fraunhofer FDK AAC 2.0.3 (decoder; encoder if present)
#   urdp3p_shine    shine 3.1.1, MP3 encoder (if present)
#   urdp3p_minimp3  minimp3, header-only MP3 decoder
#
# The same file is used by unreal-rdp and unreal-rdp-client.
include_guard(GLOBAL)
set(_urdp3p ${CMAKE_CURRENT_LIST_DIR})

# VAR = \ a.c \ b.c ... from one of Opus's .mk lists
function(_urdp3p_mk_list file var out)
  file(READ ${_urdp3p}/opus/${file} text)
  string(REGEX MATCH "${var} = \\\\\n([^\n]+\\\\\n)*[^\n]+" block "${text}")
  string(REGEX REPLACE "^${var} = " "" block "${block}")
  string(REGEX REPLACE "[\\\\\n ]+" ";" block "${block}")
  list(FILTER block EXCLUDE REGEX "^$")
  list(TRANSFORM block PREPEND ${_urdp3p}/opus/)
  set(${out} ${block} PARENT_SCOPE)
endfunction()

_urdp3p_mk_list(celt_sources.mk CELT_SOURCES celt)
_urdp3p_mk_list(silk_sources.mk SILK_SOURCES silk)
_urdp3p_mk_list(silk_sources.mk SILK_SOURCES_FLOAT silk_float)
_urdp3p_mk_list(opus_sources.mk OPUS_SOURCES opus)
_urdp3p_mk_list(opus_sources.mk OPUS_SOURCES_FLOAT opus_float)
add_library(urdp3p_opus STATIC ${celt} ${silk} ${silk_float} ${opus} ${opus_float})
target_include_directories(urdp3p_opus SYSTEM PUBLIC ${_urdp3p}/opus/include)
target_include_directories(urdp3p_opus PRIVATE ${_urdp3p}/opus ${_urdp3p}/opus/celt ${_urdp3p}/opus/silk
                                               ${_urdp3p}/opus/silk/float)
# OPUS_WILL_BE_SLOW: Debug builds compile it unoptimised too
target_compile_definitions(urdp3p_opus PRIVATE OPUS_BUILD HAVE_LRINTF HAVE_LRINT OPUS_WILL_BE_SLOW
                                               $<IF:$<C_COMPILER_ID:MSVC>,USE_ALLOCA,VAR_ARRAYS>)
if(NOT MSVC)
  target_compile_options(urdp3p_opus PRIVATE -w)
  target_link_libraries(urdp3p_opus PRIVATE m)
endif()

# only when asked for (URDP_FDK_AAC, URDPC_FDK_AAC): not GPL compatible
if(URDP_FDK_AAC OR URDPC_FDK_AAC)
  file(GLOB _fdk_src ${_urdp3p}/fdk-aac/lib*/src/*.cpp)
  file(GLOB _fdk_inc LIST_DIRECTORIES true ${_urdp3p}/fdk-aac/lib*/include)
  add_library(urdp3p_fdkaac STATIC ${_fdk_src})
  target_include_directories(urdp3p_fdkaac SYSTEM PUBLIC ${_fdk_inc})
  if(NOT MSVC)
    target_compile_options(urdp3p_fdkaac PRIVATE -w -fno-exceptions -fno-rtti)
  endif()
endif()

if(EXISTS ${_urdp3p}/shine/lib)
  file(GLOB _shine_src ${_urdp3p}/shine/lib/*.c)
  add_library(urdp3p_shine STATIC ${_shine_src})
  target_include_directories(urdp3p_shine SYSTEM PUBLIC ${_urdp3p}/shine/lib)
  if(NOT MSVC)
    target_compile_options(urdp3p_shine PRIVATE -w)
    target_link_libraries(urdp3p_shine PRIVATE m)
  endif()
endif()

add_library(urdp3p_minimp3 INTERFACE)
target_include_directories(urdp3p_minimp3 SYSTEM INTERFACE ${_urdp3p}/minimp3)
