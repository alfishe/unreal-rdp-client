cmake_minimum_required(VERSION 3.20)
# macOS: the oldest system the app runs on (Info.plist's LSMinimumSystemVersion
# says the same); without it the binary needs the building Mac's
set(CMAKE_OSX_DEPLOYMENT_TARGET 14.0 CACHE STRING "Oldest macOS to run on (CADisplayLink)")
project(unreal-rdp-client VERSION 0.2.0 LANGUAGES C CXX)
if(APPLE)
    enable_language(OBJCXX)  # the web view host of the dialogs
endif()

# Windows: the C and C++ runtime linked in (every target, the vendored ones
# too), so the client runs where no Visual C++ redistributable is installed
# (a fresh Windows Server 2016 has none)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# C++ through MSVC's conforming preprocessor: the traditional one (VS 2022's
# default) splits raw strings with quotes in macro arguments, as
# R"({"host":")" in a CHECK
add_compile_options("$<$<AND:$<CXX_COMPILER_ID:MSVC>,$<COMPILE_LANGUAGE:CXX>>:/Zc:preprocessor>")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Without a build type CMake compiles without optimisation; a client that
# decodes 4K at 120 fps must not be built that way by accident.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(URDPC_BUILD_TOOLS "Build urdpc-probe" ON)
option(URDPC_BUILD_TESTS "Build unit tests" ON)
option(URDPC_FUZZ "Build libFuzzer targets (clang)" OFF)
option(URDPC_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
# AAC through Fraunhofer FDK AAC (3rdparty/fdk-aac). Its license is not compatible with the GPL:
# a binary built with it may not be distributed. Off: no AAC, the other sound formats stay.
option(URDPC_FDK_AAC "AAC sound (Fraunhofer FDK AAC, not GPL compatible)" OFF)
option(URDPC_TSAN "Build with ThreadSanitizer (not with URDPC_SANITIZE)" OFF)
# the application decodes with the platform's decoder or OpenH264 (every platform)
if(NOT URDPC_FUZZ)
    set(URDPC_APP_DEFAULT ON)
else()
    set(URDPC_APP_DEFAULT OFF)
endif()
option(URDPC_BUILD_APP "Build the urdpc application (SDL3, vendored)" ${URDPC_APP_DEFAULT})
# The window, its events and the UI loop (src/app/frontend.h): the platform's
# own (macOS: AppKit), SDL's, or both (the native one runs unless
# URDPC_FRONTEND=sdl is set in the environment). Elsewhere SDL's only.
if(APPLE)
    set(URDPC_FRONTEND "both" CACHE STRING "urdpc frontends: native, sdl or both")
    set_property(CACHE URDPC_FRONTEND PROPERTY STRINGS native sdl both)
else()
    set(URDPC_FRONTEND "sdl")
endif()
if(NOT URDPC_FRONTEND MATCHES "^(native|sdl|both)$")
    message(FATAL_ERROR "URDPC_FRONTEND must be native, sdl or both, not '${URDPC_FRONTEND}'")
endif()

# (C and C++ only: NASM takes no such options, OpenH264's x86 routines)
if(URDPC_SANITIZE OR URDPC_FUZZ)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fsanitize=address,undefined;-fno-omit-frame-pointer;-fno-sanitize-recover=undefined>")
    add_link_options(-fsanitize=address,undefined)
endif()
if(URDPC_TSAN)
    if(URDPC_SANITIZE OR URDPC_FUZZ)
        message(FATAL_ERROR "URDPC_TSAN does not go with URDPC_SANITIZE or URDPC_FUZZ")
    endif()
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fsanitize=thread;-fno-omit-frame-pointer>")
    add_link_options(-fsanitize=thread)
endif()
if(URDPC_FUZZ)
    # instrument everything so the fuzzer sees coverage in the libraries too
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fsanitize=fuzzer-no-link>")
endif()

# ---- vendored mbedTLS (static, default configuration) ----
file(GLOB MBEDTLS_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/mbedtls/library/*.c)
add_library(urdpc_mbedtls STATIC ${MBEDTLS_SOURCES})
target_include_directories(urdpc_mbedtls SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/mbedtls/include)
target_include_directories(urdpc_mbedtls PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/mbedtls/library)
if(MSVC)
    target_compile_options(urdpc_mbedtls PRIVATE /W0)
    target_link_libraries(urdpc_mbedtls PUBLIC bcrypt)
else()
    target_compile_options(urdpc_mbedtls PRIVATE -w)
endif()

set(URDPC_WARNINGS)
if(MSVC)
    set(URDPC_WARNINGS /W4)
    # getenv, fopen, sscanf: the portable calls, not the _s ones
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    set(URDPC_WARNINGS -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion)
endif()

# ---- protocol core: no I/O, no platform code ----
add_library(urdpc_proto STATIC
    src/proto/buffer.cpp
    src/proto/x224.cpp
    src/proto/mcs.cpp
    src/proto/rdp.cpp
    src/proto/fastpath.cpp
    src/proto/dvc.cpp
    src/proto/zgfx.cpp
    src/proto/gfx.cpp
    src/proto/disp.cpp
    src/proto/rdpdr.cpp
    src/proto/rdpsnd.cpp
    src/proto/audio_codec.cpp
    src/proto/audio_codec_ext.cpp
    src/proto/clip_formats.cpp
    src/proto/cliprdr.cpp
    src/proto/ntlm_crypto.cpp
    src/proto/ntlm.cpp
    src/proto/credssp.cpp
    src/client/rdp_client.cpp)
target_include_directories(urdpc_proto PUBLIC src)
# sound codecs, vendored (3rdparty/README.md)
include(3rdparty/audio_codecs.cmake)
# clipboard images (stb, vendored)
include(3rdparty/stb.cmake)
target_link_libraries(urdpc_proto PUBLIC urdp3p_opus urdp3p_minimp3 urdp3p_stb urdpc_mbedtls)
if(URDPC_FDK_AAC)
    target_link_libraries(urdpc_proto PUBLIC urdp3p_fdkaac)
    target_compile_definitions(urdpc_proto PUBLIC URDPC_AAC=1)
endif()
target_compile_options(urdpc_proto PRIVATE ${URDPC_WARNINGS})

# ---- codec helpers: platform-free parts of the decoders ----
add_library(urdpc_codec STATIC
    src/codec/avc444.cpp
    src/codec/clear.cpp
    src/codec/h264.cpp
    src/codec/h264_dpb.cpp
    src/codec/h264_syntax.cpp
    src/codec/nscodec.cpp
    src/codec/planar.cpp
    src/codec/progressive.cpp)
target_link_libraries(urdpc_codec PUBLIC urdpc_proto)
target_compile_options(urdpc_codec PRIVATE ${URDPC_WARNINGS})

# ---- pages of the web dialogs, embedded ----
# as raw string pieces of at most 8000 bytes, joined at run time: MSVC
# before VS 18 refuses a literal over 16 KB (C2026)
function(urdpc_html_pieces file out)
    file(READ ${file} text)
    string(LENGTH "${text}" n)
    set(pieces "")
    set(at 0)
    while(at LESS n)
        string(SUBSTRING "${text}" ${at} 8000 piece)
        string(APPEND pieces "    R\"urdpc_html(${piece})urdpc_html\",\n")
        math(EXPR at "${at} + 8000")
    endwhile()
    set(${out} "${pieces}" PARENT_SCOPE)
endfunction()
urdpc_html_pieces(src/app/ui/login.html URDPC_LOGIN_HTML)
urdpc_html_pieces(src/app/ui/manager.html URDPC_MANAGER_HTML)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/app/ui/login.html src/app/ui/manager.html)
configure_file(src/app/web_pages.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/web_pages.cpp @ONLY)

# ---- platform-free parts of the application ----
# strings from the system in UTF-8 (Windows before 1903: no UTF-8 code page)
add_library(urdpc_utf8 STATIC src/app/utf8_env.cpp)
target_include_directories(urdpc_utf8 PUBLIC src)
target_compile_options(urdpc_utf8 PRIVATE ${URDPC_WARNINGS})
if(WIN32)
    target_link_libraries(urdpc_utf8 PUBLIC shell32)
endif()

add_library(urdpc_appcore STATIC
    src/app/keymap.cpp
    src/app/mac_input.cpp
    src/app/resize_policy.cpp
    src/app/texture_cache.cpp
    src/app/bitrate.cpp
    src/app/options.cpp
    src/app/config.cpp
    src/app/known_hosts.cpp
    src/app/credentials.cpp
    src/app/gpu_fallback.cpp
    src/app/flat_json.cpp
    src/app/json.cpp
    src/app/private_file.cpp
    src/app/profiles.cpp
    src/app/manager.cpp
    src/app/session_phase.cpp
    src/app/session_registry.cpp
    src/app/login.cpp
    src/app/av_sync.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/generated/web_pages.cpp
    src/app/sdl_hints.cpp
    src/app/quit_signals.cpp
    src/app/clip_sync.cpp
    src/app/window_place.cpp)
if(WIN32)
    target_sources(urdpc_appcore PRIVATE src/app/precise_waker_win.cpp src/app/launcher_win.cpp)
    target_link_libraries(urdpc_appcore PUBLIC winmm)
else()
    target_sources(urdpc_appcore PRIVATE src/app/launcher_posix.cpp)
endif()
target_link_libraries(urdpc_appcore PUBLIC urdpc_proto urdpc_utf8)
# the present core: portable, no graphics API, no transport
add_library(urdpc_present STATIC src/present/low_latency_pacer.cpp)
target_include_directories(urdpc_present PUBLIC src)
target_compile_options(urdpc_present PRIVATE ${URDPC_WARNINGS})
# SDL headers only (hint names), no SDL library
target_include_directories(urdpc_appcore SYSTEM PRIVATE 3rdparty/SDL/include)
target_compile_options(urdpc_appcore PRIVATE ${URDPC_WARNINGS})

# ---- native transport: TCP + TLS ----
add_library(urdpc_net STATIC
    src/net/socket.cpp
    src/net/tls.cpp
    src/client/native_connection.cpp)
find_package(Threads REQUIRED)
target_link_libraries(urdpc_net PUBLIC urdpc_proto urdpc_mbedtls Threads::Threads)
target_compile_options(urdpc_net PRIVATE ${URDPC_WARNINGS})
if(WIN32)
    target_link_libraries(urdpc_net PUBLIC ws2_32)
endif()

find_package(Threads REQUIRED)

if(URDPC_BUILD_TOOLS)
    add_executable(urdpc-probe tools/probe.cpp)
    add_executable(urdpc-avc444-split tools/avc444_split.cpp)
    target_link_libraries(urdpc-avc444-split PRIVATE urdpc_codec)
    target_compile_options(urdpc-avc444-split PRIVATE ${URDPC_WARNINGS})
    target_include_directories(urdpc-avc444-split PRIVATE tests)
    target_link_libraries(urdpc-probe PRIVATE urdpc_net urdpc_appcore Threads::Threads)
    target_compile_options(urdpc-probe PRIVATE ${URDPC_WARNINGS})
    if(APPLE)
        # --decode: the platform decoder, as in urdpc
        target_sources(urdpc-probe PRIVATE src/app/vt_decoder.cpp)
        target_link_libraries(urdpc-probe PRIVATE urdpc_codec "-framework VideoToolbox" "-framework IOSurface"
                                                  "-framework CoreMedia" "-framework CoreVideo" "-framework CoreFoundation")
        target_compile_definitions(urdpc-probe PRIVATE URDPC_PROBE_DECODE)
    endif()
endif()

if(URDPC_BUILD_APP)
    # vendored SDL3, static, only what a remote desktop client needs
    set(SDL_SHARED OFF)
    set(SDL_STATIC ON)
    set(SDL_TEST_LIBRARY OFF)
    set(SDL_TESTS OFF)
    set(SDL_EXAMPLES OFF)
    set(SDL_INSTALL OFF)
    set(SDL_UNINSTALL OFF)
    set(SDL_CAMERA OFF)
    set(SDL_DIALOG OFF)
    set(SDL_GPU OFF)
    add_subdirectory(3rdparty/SDL EXCLUDE_FROM_ALL SYSTEM)

    include(3rdparty/openh264.cmake)
    include(3rdparty/ffmpeg.cmake)
    # the decoders: OpenH264 everywhere, FFmpeg's (loaded at run time) where it builds,
    # the platform's hardware one where there is one
    add_library(urdpc_decode STATIC src/app/openh264_decoder.cpp src/app/lavc_decoder.cpp
                                    src/app/avc444_combiner_cpu.cpp src/app/picture_pixels.cpp)
    target_link_libraries(urdpc_decode PUBLIC urdpc_codec urdpc_present urdpc_utf8 Threads::Threads PRIVATE urdp3p_openh264
                                              ${CMAKE_DL_LIBS})
    target_compile_options(urdpc_decode PRIVATE ${URDPC_WARNINGS})
    if(URDPC_LAVC_TARGET)
        # built with whatever decodes, found next to it at run time
        add_dependencies(urdpc_decode ${URDPC_LAVC_TARGET})
    endif()
    if(APPLE)
        target_sources(urdpc_decode PRIVATE src/app/vt_decoder.cpp src/app/sw_surfaces_apple.mm
                                            src/app/avc444_combiner_apple.mm)
        set_source_files_properties(src/app/sw_surfaces_apple.mm src/app/avc444_combiner_apple.mm
                                    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(urdpc_decode PUBLIC "-framework VideoToolbox" "-framework IOSurface" "-framework Metal"
                                                  "-framework CoreMedia" "-framework CoreVideo" "-framework CoreFoundation"
                                                  "-framework Foundation")
    else()
        target_sources(urdpc_decode PRIVATE src/app/sw_surfaces_none.cpp)
        if(WIN32)
            target_sources(urdpc_decode PRIVATE src/app/avc444_combiner_d3d11.cpp)
        elseif(UNIX)
            target_sources(urdpc_decode PRIVATE src/app/avc444_combiner_vulkan.cpp)
        else()
            target_sources(urdpc_decode PRIVATE src/app/avc444_combiner_none.cpp)
        endif()
        if(UNIX)
            # NVDEC and VA-API: the NVIDIA driver's libraries and libva are loaded at run time, nothing linked
            # Vulkan (the presenter's device, loaded at run time): the decoders copy their pictures into
            # its images on the GPU while the Vulkan presenter lives
            target_sources(urdpc_decode PRIVATE src/app/platform_decoder_linux.cpp src/app/nvdec_decoder.cpp
                                                src/app/vaapi_decoder.cpp src/app/vulkan_api.cpp
                                                src/app/vulkan_pictures.cpp)
            target_include_directories(urdpc_decode SYSTEM PRIVATE 3rdparty/nv-codec-headers/include
                                                                   3rdparty/libva-headers/include)
            target_include_directories(urdpc_decode SYSTEM PUBLIC 3rdparty/SDL/src/video/khronos)
            # Vulkan's structures are filled as {VK_STRUCTURE_TYPE_...}, the rest zero
            set_source_files_properties(src/app/vulkan_draw.cpp src/app/vulkan_api.cpp src/app/vulkan_presenter.cpp
                                        src/app/vulkan_pictures.cpp src/app/nvdec_decoder.cpp
                                        src/app/vaapi_decoder.cpp src/app/avc444_combiner_vulkan.cpp
                                        PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
            target_link_libraries(urdpc_decode PRIVATE ${CMAKE_DL_LIBS})
        elseif(WIN32)
            # D3D11VA: the system's own D3D11, every GPU vendor
            target_sources(urdpc_decode PRIVATE src/app/platform_decoder_win.cpp src/app/d3d11va_decoder.cpp
                                                src/app/d3d11_device.cpp)
            target_link_libraries(urdpc_decode PRIVATE d3d11 dxgi dxguid)
        else()
            target_sources(urdpc_decode PRIVATE src/app/platform_decoder_none.cpp)
        endif()
    endif()

    # the sound output; macOS: an output AudioUnit (SDL's static library brings the frameworks)
    set(URDPC_AUDIO_SOURCES src/app/audio_player.cpp)
    if(APPLE)
        list(APPEND URDPC_AUDIO_SOURCES src/app/audio_output_apple.cpp)
    endif()
    set(URDPC_APP_SOURCES
        src/app/main.cpp
        ${URDPC_AUDIO_SOURCES}
        src/app/session.cpp
        src/app/decode_pool.cpp
        src/app/picture_texture.cpp
        src/app/sdl_presenter.cpp)
    if(URDPC_FRONTEND STREQUAL "native")
        list(APPEND URDPC_APP_SOURCES src/app/frontend_sdl_none.cpp)
    else()
        list(APPEND URDPC_APP_SOURCES src/app/frontend_sdl.cpp)
    endif()
    if(URDPC_FRONTEND STREQUAL "sdl")
        list(APPEND URDPC_APP_SOURCES src/app/frontend_native_none.cpp)
    else()
        list(APPEND URDPC_APP_SOURCES src/app/frontend_apple.mm)
    endif()
    if(APPLE)
        list(APPEND URDPC_APP_SOURCES src/app/picture_texture_apple.cpp src/app/native_ui_apple.mm src/app/drawn_ui.cpp
                                      src/app/system_clipboard_apple.mm
                                      src/app/metal_presenter.mm src/app/layer_tree_apple.mm
                                      src/app/metal_draw_apple.mm)
    else()
        list(APPEND URDPC_APP_SOURCES src/app/system_clipboard_sdl.cpp)
        if(WIN32)
            # the D3D11 presenter on the device the hardware decoder shares
            list(APPEND URDPC_APP_SOURCES src/app/system_clipboard_win.cpp src/app/picture_texture_win.cpp
                                          src/app/d3d11_presenter.cpp src/app/d3d11_draw.cpp src/app/dcomp_layers.cpp)
        else()
            # the Vulkan presenter (the loader opened at run time: SDL's renderer where there is none)
            list(APPEND URDPC_APP_SOURCES src/app/picture_texture_linux.cpp src/app/vulkan_presenter.cpp
                                          src/app/vulkan_draw.cpp)
            # its layers mode: Wayland subsurfaces, built where SDL's Wayland driver builds (the
            # headers and wayland-scanner); libwayland-client's functions are those SDL loaded
            find_program(URDPC_WAYLAND_SCANNER NAMES wayland-scanner)
            find_path(URDPC_WAYLAND_INCLUDE wayland-client-core.h)
            if(URDPC_WAYLAND_SCANNER AND URDPC_WAYLAND_INCLUDE)
                set(URDPC_WL_GEN ${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols)
                file(MAKE_DIRECTORY ${URDPC_WL_GEN})
                set(URDPC_LAYERS_SOURCES src/app/wayland_layers.cpp)
                # viewporter's and xdg-activation's code is SDL's (their interfaces linked from
                # there): the headers alone
                foreach(xml 3rdparty/wayland-protocols/linux-dmabuf-v1.xml 3rdparty/wayland-protocols/presentation-time.xml
                            3rdparty/SDL/wayland-protocols/viewporter.xml
                            3rdparty/SDL/wayland-protocols/xdg-activation-v1.xml)
                    get_filename_component(name ${xml} NAME_WE)
                    add_custom_command(OUTPUT ${URDPC_WL_GEN}/${name}-client-protocol.h
                                       COMMAND ${URDPC_WAYLAND_SCANNER} client-header ${CMAKE_CURRENT_SOURCE_DIR}/${xml}
                                               ${URDPC_WL_GEN}/${name}-client-protocol.h
                                       DEPENDS ${xml})
                    list(APPEND URDPC_LAYERS_SOURCES ${URDPC_WL_GEN}/${name}-client-protocol.h)
                    if(NOT name STREQUAL "viewporter" AND NOT name STREQUAL "xdg-activation-v1")
                        add_custom_command(OUTPUT ${URDPC_WL_GEN}/${name}-protocol.c
                                           COMMAND ${URDPC_WAYLAND_SCANNER} private-code
                                                   ${CMAKE_CURRENT_SOURCE_DIR}/${xml} ${URDPC_WL_GEN}/${name}-protocol.c
                                           DEPENDS ${xml})
                        list(APPEND URDPC_LAYERS_SOURCES ${URDPC_WL_GEN}/${name}-protocol.c)
                    endif()
                endforeach()
                set_source_files_properties(src/app/wayland_layers.cpp PROPERTIES COMPILE_OPTIONS
                                            -Wno-missing-field-initializers)
            else()
                set(URDPC_LAYERS_SOURCES src/app/wayland_layers_none.cpp)
            endif()
            list(APPEND URDPC_APP_SOURCES ${URDPC_LAYERS_SOURCES})
        endif()
        if(UNIX)
            # the drawn windows on GTK 3, and WebKitGTK's pages where they cannot be
            # (URDPC_NO_NATIVE_DIALOGS): both loaded at run time if installed (no build dependency)
            list(APPEND URDPC_APP_SOURCES src/app/web_dialog_gtk.cpp src/app/native_ui_gtk.cpp src/app/drawn_ui.cpp)
        elseif(WIN32)
            # WebView2: the installed runtime, found at run time (the SDK's header only)
            list(APPEND URDPC_APP_SOURCES src/app/web_dialog_win.cpp src/app/native_dialog_win.cpp
                src/app/native_manager_win.cpp src/app/drawn_ui.cpp)
        else()
            list(APPEND URDPC_APP_SOURCES src/app/web_dialog_none.cpp)
        endif()
    endif()
    if(URDPC_BUILD_TOOLS)
        add_executable(urdpc-decode-bench tools/decode_bench.cpp)
        target_link_libraries(urdpc-decode-bench PRIVATE urdpc_decode)
        target_compile_options(urdpc-decode-bench PRIVATE ${URDPC_WARNINGS})
    endif()
    if(WIN32)
        list(APPEND URDPC_APP_SOURCES src/app/urdpc.manifest)
    endif()
    # the icon (assets/icons, made by tools/icon-generator/generate.py)
    if(APPLE)
        set(URDPC_ICNS ${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/urdpc.icns)
        set_source_files_properties(${URDPC_ICNS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        list(APPEND URDPC_APP_SOURCES ${URDPC_ICNS})
    elseif(WIN32)
        list(APPEND URDPC_APP_SOURCES src/app/urdpc.rc)
    endif()
    add_executable(urdpc MACOSX_BUNDLE ${URDPC_APP_SOURCES})
    if(URDPC_WL_GEN)
        target_include_directories(urdpc SYSTEM PRIVATE ${URDPC_WL_GEN})
    endif()
    target_include_directories(urdpc PRIVATE assets/icons)  # urdpc-48.rgba.h: the Linux window icon
    target_link_libraries(urdpc PRIVATE urdpc_net urdpc_codec urdpc_appcore urdpc_present urdpc_decode
                                        SDL3::SDL3-static Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_options(urdpc PRIVATE ${URDPC_WARNINGS})
    if(WIN32)
        target_include_directories(urdpc SYSTEM PRIVATE 3rdparty/webview2/include)
        target_link_libraries(urdpc PRIVATE ole32 shell32 advapi32 user32 comctl32 d3d11 dxgi dcomp dwmapi gdi32 d2d1
            dwrite windowscodecs)
    endif()
    if(APPLE)
        target_link_libraries(urdpc PRIVATE "-framework AppKit" "-framework Metal" "-framework QuartzCore"
                                            "-framework Carbon" "-framework CoreVideo")
        set_source_files_properties(src/app/native_ui_apple.mm src/app/system_clipboard_apple.mm src/app/metal_presenter.mm
                                    src/app/layer_tree_apple.mm src/app/metal_draw_apple.mm src/app/frontend_apple.mm
                                    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set_target_properties(urdpc PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/src/app/Info.plist.in
            MACOSX_BUNDLE_BUNDLE_NAME urdpc
            MACOSX_BUNDLE_GUI_IDENTIFIER org.unreal-rdp.urdpc
            MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
            MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})
        if(URDPC_LAVC_TARGET)
            add_custom_command(TARGET urdpc POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_BUNDLE_CONTENT_DIR:urdpc>/Frameworks
                COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:${URDPC_LAVC_TARGET}>
                        $<TARGET_BUNDLE_CONTENT_DIR:urdpc>/Frameworks/)
        endif()
        # the whole bundle signed (ad hoc): the linker signs the executable
        # alone, and a bundle with resources beside such a signature is
        # "damaged" to Gatekeeper once downloaded
        # then readable by everyone: the files (the signature's too) are made
        # with the builder's umask, and 077 leaves Resources unreadable to
        # anyone else; modes are not part of the signature
        add_custom_command(TARGET urdpc POST_BUILD
            COMMAND codesign --force --deep --sign - $<TARGET_BUNDLE_DIR:urdpc>
            COMMAND chmod -R u+rwX,go+rX,go-w $<TARGET_BUNDLE_DIR:urdpc>
            COMMENT "Signing urdpc.app (ad hoc)")
    endif()
    include(cmake/packaging.cmake)
endif()

if(URDPC_BUILD_TESTS)
    enable_testing()
    foreach(t buffer reconnect x224 mcs rdp fastpath dvc zgfx gfx disp rdpsnd audio_codec clip_formats cliprdr h264 avc444 rdp_client codecs)
        add_executable(test_${t} tests/test_${t}.cpp)
        target_link_libraries(test_${t} PRIVATE urdpc_codec)
        target_include_directories(test_${t} PRIVATE tests)
        add_test(NAME ${t} COMMAND test_${t})
    endforeach()
    target_compile_definitions(test_audio_codec PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_executable(test_ntlm tests/test_ntlm.cpp)
    target_link_libraries(test_ntlm PRIVATE urdpc_proto)
    target_include_directories(test_ntlm PRIVATE tests src)
    add_test(NAME ntlm COMMAND test_ntlm)
    add_executable(test_tls tests/test_tls.cpp)
    target_link_libraries(test_tls PRIVATE urdpc_net)
    target_include_directories(test_tls PRIVATE tests src)
    add_test(NAME tls COMMAND test_tls)
    add_executable(test_socket tests/test_socket.cpp)
    target_link_libraries(test_socket PRIVATE urdpc_net)
    target_include_directories(test_socket PRIVATE tests src)
    add_test(NAME socket COMMAND test_socket)
    set_tests_properties(socket PROPERTIES TIMEOUT 60)
    if(NOT WIN32)
        # for tests/integration/reconnect.sh, scaled_output.sh and unattended.sh
        add_executable(fake_rdp_server tests/fake_rdp_server.cpp)
        target_link_libraries(fake_rdp_server PRIVATE urdpc_net urdpc_codec)
        target_include_directories(fake_rdp_server PRIVATE tests src)
        find_program(URDPC_OPENSSL openssl)
        if(URDPC_BUILD_APP AND URDPC_OPENSSL)
            # urdpc without a window (SDL_VIDEODRIVER=dummy): it asks nothing, a refusal ends it
            add_test(NAME unattended COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/unattended.sh
                                             $<TARGET_FILE:urdpc> $<TARGET_FILE:fake_rdp_server>)
            set_tests_properties(unattended PROPERTIES TIMEOUT 180)
        endif()
    endif()
    # TLS's AES-GCM on the CPU's AES instructions
    add_executable(test_crypto_accel tests/test_crypto_accel.cpp)
    target_link_libraries(test_crypto_accel PRIVATE urdpc_mbedtls)
    target_include_directories(test_crypto_accel PRIVATE tests src ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/mbedtls/library)
    add_test(NAME crypto_accel COMMAND test_crypto_accel)
    # its speed: real time, wrong on a shared virtual machine (ctest -LE timing there)
    add_test(NAME crypto_rate COMMAND test_crypto_accel rate)
    set_tests_properties(crypto_rate PROPERTIES LABELS timing)
    # what the bulk path is given, counted: gcm.c once more, calling the test's counter
    add_library(test_gcm_counted OBJECT 3rdparty/mbedtls/library/gcm.c)
    target_compile_definitions(test_gcm_counted PRIVATE urdpc_gcm_x86_bulk=counted_gcm_x86_bulk)
    target_link_libraries(test_gcm_counted PRIVATE urdpc_mbedtls)
    target_compile_options(test_gcm_counted PRIVATE $<IF:$<BOOL:${MSVC}>,/W0,-w>)
    add_executable(test_crypto_bulk tests/test_crypto_bulk.cpp $<TARGET_OBJECTS:test_gcm_counted>)
    target_link_libraries(test_crypto_bulk PRIVATE urdpc_mbedtls)
    target_include_directories(test_crypto_bulk PRIVATE tests src ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/mbedtls/library)
    add_test(NAME crypto_bulk COMMAND test_crypto_bulk)
    # an optimised build unless asked for Debug
    add_executable(test_build_type tests/test_build_type.cpp)
    target_compile_definitions(test_build_type PRIVATE URDPC_BUILD_TYPE="${CMAKE_BUILD_TYPE}")
    if(MSVC)
        # MSVC tells no optimisation in a macro: the flags of the build type
        string(TOUPPER "${CMAKE_BUILD_TYPE}" _urdpc_bt)
        if("${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_urdpc_bt}}" MATCHES "[/-]O[12x]")
            target_compile_definitions(test_build_type PRIVATE URDPC_MSVC_OPTIMISED)
        endif()
    endif()
    add_test(NAME build_type COMMAND test_build_type)
    # needs only the SDL scancode header, not the library
    add_executable(test_app_core tests/test_app_core.cpp)
    target_link_libraries(test_app_core PRIVATE urdpc_appcore)
    target_include_directories(test_app_core PRIVATE tests)
    target_compile_definitions(test_app_core PRIVATE URDPC_UI_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/app/ui")
    target_include_directories(test_app_core SYSTEM PRIVATE 3rdparty/SDL/include)
    add_test(NAME app_core COMMAND test_app_core)
    add_executable(test_rdpdr tests/test_rdpdr.cpp)
    target_link_libraries(test_rdpdr PRIVATE urdpc_proto)
    target_include_directories(test_rdpdr PRIVATE tests)
    add_test(NAME rdpdr COMMAND test_rdpdr)
    # the icon's files and where the build put it (tools/icon-generator)
    add_executable(test_app_icons tests/test_app_icons.cpp)
    target_include_directories(test_app_icons PRIVATE tests src assets/icons)
    target_compile_definitions(test_app_icons PRIVATE URDPC_ICONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/icons"
        URDPC_DESKTOP_FILE="${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux/urdpc.desktop")
    if(TARGET urdpc AND APPLE)
        target_compile_definitions(test_app_icons PRIVATE URDPC_BUNDLE="$<TARGET_BUNDLE_DIR:urdpc>")
        add_dependencies(test_app_icons urdpc)
    elseif(TARGET urdpc AND WIN32)
        target_compile_definitions(test_app_icons PRIVATE URDPC_EXE="$<TARGET_FILE:urdpc>")
        add_dependencies(test_app_icons urdpc)
    endif()
    add_test(NAME app_icons COMMAND test_app_icons)
    # the committed SVGs are the generator's drawing, every packed file there
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME icon_generator COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/icon-generator/generate.py --check)
    endif()
    add_executable(test_window_place tests/test_window_place.cpp)
    target_link_libraries(test_window_place PRIVATE urdpc_appcore)
    target_include_directories(test_window_place PRIVATE tests)
    add_test(NAME window_place COMMAND test_window_place)
    if(WIN32 AND TARGET urdpc)
        # urdpc.exe's manifest: UTF-8 as the process code page
        add_executable(test_windows_manifest tests/test_windows_manifest.cpp src/app/urdpc.manifest)
        target_include_directories(test_windows_manifest PRIVATE tests src)
        target_compile_definitions(test_windows_manifest PRIVATE URDPC_EXE="$<TARGET_FILE:urdpc>")
        add_dependencies(test_windows_manifest urdpc)
        add_test(NAME windows_manifest COMMAND test_windows_manifest)
        # strings from the system in UTF-8 without the manifest's code page (Windows before 10 1903)
        add_executable(test_utf8_env tests/test_utf8_env.cpp)
        target_link_libraries(test_utf8_env PRIVATE urdpc_appcore)
        target_include_directories(test_utf8_env PRIVATE tests)
        target_compile_options(test_utf8_env PRIVATE ${URDPC_WARNINGS})
        add_test(NAME utf8_env COMMAND test_utf8_env)
    endif()
    add_executable(test_present_core tests/test_present_core.cpp)
    target_link_libraries(test_present_core PRIVATE urdpc_present urdpc_proto)
    target_include_directories(test_present_core PRIVATE tests)
    add_test(NAME present_core COMMAND test_present_core)
    add_executable(test_arrival_jitter tests/test_arrival_jitter.cpp)
    target_include_directories(test_arrival_jitter PRIVATE tests src)
    add_test(NAME arrival_jitter COMMAND test_arrival_jitter)
    add_executable(test_frame_sync tests/test_frame_sync.cpp)
    target_include_directories(test_frame_sync PRIVATE tests src)
    add_test(NAME frame_sync COMMAND test_frame_sync)
    add_executable(test_precise_waker tests/test_precise_waker.cpp)
    target_include_directories(test_precise_waker PRIVATE tests src)
    find_package(Threads REQUIRED)
    target_link_libraries(test_precise_waker PRIVATE Threads::Threads)
    if(WIN32)
        target_sources(test_precise_waker PRIVATE src/app/precise_waker_win.cpp)
        target_link_libraries(test_precise_waker PRIVATE winmm)
    endif()
    add_test(NAME precise_waker COMMAND test_precise_waker)
    add_executable(test_present_handoff tests/test_present_handoff.cpp)
    target_include_directories(test_present_handoff PRIVATE tests src)
    target_link_libraries(test_present_handoff PRIVATE Threads::Threads)
    add_test(NAME present_handoff COMMAND test_present_handoff)
    add_executable(test_manager tests/test_manager.cpp)
    if(WIN32)
        # UTF-8 arguments, as urdpc.exe takes them (the launcher test runs this one as the child)
        target_sources(test_manager PRIVATE src/app/urdpc.manifest)
    endif()
    target_link_libraries(test_manager PRIVATE urdpc_appcore)
    target_include_directories(test_manager PRIVATE tests)
    add_test(NAME manager COMMAND test_manager)
    # the logic of the manager's page, where node is installed
    find_program(URDPC_NODE node)
    if(URDPC_NODE)
        add_test(NAME manager_page COMMAND ${URDPC_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manager_page.js
                                           ${CMAKE_CURRENT_SOURCE_DIR}/src/app/ui/manager.html)
    endif()
    add_executable(test_clip_sync tests/test_clip_sync.cpp)
    target_link_libraries(test_clip_sync PRIVATE urdpc_appcore Threads::Threads)
    target_include_directories(test_clip_sync PRIVATE tests)
    add_test(NAME clip_sync COMMAND test_clip_sync)
    if(URDPC_BUILD_APP)
        # the test's own output and time in place of SDL's
        add_executable(test_audio_player tests/test_audio_player.cpp ${URDPC_AUDIO_SOURCES})
        target_link_libraries(test_audio_player PRIVATE urdpc_appcore SDL3::SDL3-static)
        target_include_directories(test_audio_player PRIVATE tests)
        target_compile_definitions(test_audio_player PRIVATE
            SDL_OpenAudioDeviceStream=stepped_open SDL_GetAudioDeviceFormat=stepped_format
            SDL_PauseAudioStreamDevice=stepped_pause SDL_ResumeAudioStreamDevice=stepped_resume
            SDL_GetTicks=stepped_ticks)
        add_test(NAME audio_player COMMAND test_audio_player)
        # SDL's dummy output, no device needed
        add_executable(test_audio_player_sdl tests/test_audio_player_sdl.cpp ${URDPC_AUDIO_SOURCES})
        target_link_libraries(test_audio_player_sdl PRIVATE urdpc_appcore SDL3::SDL3-static)
        target_include_directories(test_audio_player_sdl PRIVATE tests)
        add_test(NAME audio_player_sdl COMMAND test_audio_player_sdl)
        set_tests_properties(audio_player_sdl PROPERTIES TIMEOUT 120)
        if(APPLE)
            add_executable(test_audio_output_apple tests/test_audio_output_apple.cpp ${URDPC_AUDIO_SOURCES})
            target_link_libraries(test_audio_output_apple PRIVATE urdpc_appcore SDL3::SDL3-static)
            target_include_directories(test_audio_output_apple PRIVATE tests src)
            add_test(NAME audio_output_apple COMMAND test_audio_output_apple)
            # measures real time: wrong on a shared virtual machine (ctest -LE timing there)
            set_tests_properties(audio_output_apple PROPERTIES LABELS timing)
        endif()
        if(NOT WIN32)
            # the clipboard through SDL's (Linux's system clipboard); on SDL's
            # dummy video everywhere, against xclip on X11 where there are both
            add_executable(test_system_clipboard_sdl tests/test_system_clipboard_sdl.cpp src/app/system_clipboard_sdl.cpp)
            target_link_libraries(test_system_clipboard_sdl PRIVATE urdpc_appcore SDL3::SDL3-static Threads::Threads)
            target_include_directories(test_system_clipboard_sdl PRIVATE tests)
            target_compile_options(test_system_clipboard_sdl PRIVATE ${URDPC_WARNINGS})
            add_test(NAME system_clipboard_sdl COMMAND test_system_clipboard_sdl)
            find_program(URDPC_XVFB_RUN xvfb-run)
            find_program(URDPC_XCLIP xclip)
            if(URDPC_XVFB_RUN AND URDPC_XCLIP AND NOT APPLE)
                add_test(NAME system_clipboard_x11
                         COMMAND ${URDPC_XVFB_RUN} -a $<TARGET_FILE:test_system_clipboard_sdl> --x11)
            endif()
            if(NOT APPLE)
                # the login dialog in WebKitGTK; skipped where it is not installed
                add_executable(test_web_dialog_gtk tests/test_web_dialog.cpp src/app/web_dialog_gtk.cpp)
                target_link_libraries(test_web_dialog_gtk PRIVATE urdpc_appcore ${CMAKE_DL_LIBS})
                target_include_directories(test_web_dialog_gtk PRIVATE tests)
                target_compile_options(test_web_dialog_gtk PRIVATE ${URDPC_WARNINGS})
                if(URDPC_XVFB_RUN)
                    add_test(NAME web_dialog_gtk COMMAND ${URDPC_XVFB_RUN} -a $<TARGET_FILE:test_web_dialog_gtk>)
                    # no accessibility bridge: under Xvfb the AT-SPI bus may not answer, and
                    # WebKitGTK 2.52 then crashes registering the page with it
                    set_tests_properties(web_dialog_gtk PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT NO_AT_BRIDGE=1)
                    # the drawn windows on GTK 3 (no web view), on a private X server
                    add_executable(test_native_dialog tests/test_native_dialog.cpp src/app/native_ui_gtk.cpp
                                                      src/app/drawn_ui.cpp)
                    target_link_libraries(test_native_dialog PRIVATE urdpc_appcore ${CMAKE_DL_LIBS})
                    target_include_directories(test_native_dialog PRIVATE tests)
                    target_compile_options(test_native_dialog PRIVATE ${URDPC_WARNINGS})
                    add_test(NAME native_dialog COMMAND ${URDPC_XVFB_RUN} -a $<TARGET_FILE:test_native_dialog>)
                    set_tests_properties(native_dialog PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
                                         ENVIRONMENT "NO_AT_BRIDGE=1;GDK_BACKEND=x11")
                endif()
            endif()
        endif()
        if(WIN32)
            # the dialogs in WebView2; skipped where its runtime is not installed
            add_executable(test_web_dialog_win tests/test_web_dialog.cpp src/app/web_dialog_win.cpp)
            target_link_libraries(test_web_dialog_win PRIVATE urdpc_appcore ole32 shell32 advapi32 user32)
            target_include_directories(test_web_dialog_win PRIVATE tests)
            target_include_directories(test_web_dialog_win SYSTEM PRIVATE 3rdparty/webview2/include)
            target_compile_options(test_web_dialog_win PRIVATE ${URDPC_WARNINGS})
            add_test(NAME web_dialog_win COMMAND test_web_dialog_win)
            set_tests_properties(web_dialog_win PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
            # the drawn windows: the login dialog, the manager; skipped without a desktop
            add_executable(test_native_dialog tests/test_native_dialog.cpp src/app/native_dialog_win.cpp
                           src/app/native_manager_win.cpp src/app/drawn_ui.cpp src/app/urdpc.manifest)
            target_link_libraries(test_native_dialog PRIVATE urdpc_appcore comctl32 user32 gdi32 d2d1 dwrite dwmapi
                                  advapi32 ole32 windowscodecs)
            target_include_directories(test_native_dialog PRIVATE tests)
            target_compile_options(test_native_dialog PRIVATE ${URDPC_WARNINGS})
            target_compile_definitions(test_native_dialog PRIVATE URDPC_EXE="$<TARGET_FILE:urdpc>")
            add_dependencies(test_native_dialog urdpc)
            add_test(NAME native_dialog COMMAND test_native_dialog)
            set_tests_properties(native_dialog PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
            # the Win32 clipboard; skipped where it is the user's (an interactive session)
            add_executable(test_system_clipboard_win tests/test_system_clipboard_win.cpp
                           src/app/system_clipboard_win.cpp src/app/system_clipboard_sdl.cpp)
            target_link_libraries(test_system_clipboard_win PRIVATE urdpc_appcore SDL3::SDL3-static shell32 user32)
            target_include_directories(test_system_clipboard_win PRIVATE tests)
            target_compile_options(test_system_clipboard_win PRIVATE ${URDPC_WARNINGS})
            add_test(NAME system_clipboard_win COMMAND test_system_clipboard_win)
            set_tests_properties(system_clipboard_win PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        endif()
        add_executable(test_openh264_decoder tests/test_openh264_decoder.cpp)
        target_link_libraries(test_openh264_decoder PRIVATE urdpc_decode)
        target_include_directories(test_openh264_decoder PRIVATE tests)
        target_compile_definitions(test_openh264_decoder PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME openh264_decoder COMMAND test_openh264_decoder)
        if(UNIX AND NOT APPLE)
            # urdpc started again without the GPU: the login and window across the exec
            add_executable(test_gpu_fallback tests/test_gpu_fallback.cpp)
            target_link_libraries(test_gpu_fallback PRIVATE urdpc_appcore)
            target_include_directories(test_gpu_fallback PRIVATE tests)
            target_compile_options(test_gpu_fallback PRIVATE ${URDPC_WARNINGS})
            add_test(NAME gpu_fallback COMMAND test_gpu_fallback)
            # NVDEC and VA-API against OpenH264 on the same streams; skipped without their GPUs
            add_executable(test_linux_hw_decoders tests/test_linux_hw_decoders.cpp)
            target_link_libraries(test_linux_hw_decoders PRIVATE urdpc_decode)
            set_source_files_properties(tests/test_linux_hw_decoders.cpp tests/test_vulkan_draw.cpp PROPERTIES COMPILE_OPTIONS
                                        -Wno-missing-field-initializers)
            target_include_directories(test_linux_hw_decoders PRIVATE tests)
            target_compile_definitions(test_linux_hw_decoders PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
            add_test(NAME linux_hw_decoders COMMAND test_linux_hw_decoders)
            # a driver may hang in vaSyncSurface (seen with nvidia-vaapi-driver while
            # another process used the GPU): fail instead of blocking ctest
            set_tests_properties(linux_hw_decoders PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
            # AVC444 combined on the Vulkan device (any: llvmpipe too); skipped without Vulkan 1.3
            add_executable(test_avc444_combine_vulkan tests/test_avc444_combine_vulkan.cpp)
            target_link_libraries(test_avc444_combine_vulkan PRIVATE urdpc_decode ${CMAKE_DL_LIBS})
            target_include_directories(test_avc444_combine_vulkan PRIVATE tests)
            target_compile_options(test_avc444_combine_vulkan PRIVATE ${URDPC_WARNINGS})
            target_compile_definitions(test_avc444_combine_vulkan PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
            set_source_files_properties(tests/test_avc444_combine_vulkan.cpp PROPERTIES COMPILE_OPTIONS
                                        -Wno-missing-field-initializers)
            add_test(NAME avc444_combine_vulkan COMMAND test_avc444_combine_vulkan)
            set_tests_properties(avc444_combine_vulkan PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
            # what the Vulkan presenter draws, offscreen (llvmpipe does); skipped without Vulkan 1.3
            add_executable(test_vulkan_draw tests/test_vulkan_draw.cpp src/app/vulkan_draw.cpp)
            target_link_libraries(test_vulkan_draw PRIVATE urdpc_decode ${CMAKE_DL_LIBS})
            target_include_directories(test_vulkan_draw PRIVATE tests)
            target_compile_options(test_vulkan_draw PRIVATE ${URDPC_WARNINGS})
            add_test(NAME vulkan_draw COMMAND test_vulkan_draw)
            set_tests_properties(vulkan_draw PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            # the presenter on a window: refresh clock, screen times, snapshots; skipped without a display
            add_executable(test_vulkan_presenter tests/test_vulkan_presenter.cpp ${URDPC_LAYERS_SOURCES}
                                                 src/app/vulkan_presenter.cpp
                                                 src/app/vulkan_draw.cpp src/app/sdl_presenter.cpp
                                                 src/app/texture_cache.cpp src/app/picture_texture.cpp
                                                 src/app/picture_texture_linux.cpp)
            target_link_libraries(test_vulkan_presenter PRIVATE urdpc_decode SDL3::SDL3-static ${CMAKE_DL_LIBS})
            target_include_directories(test_vulkan_presenter PRIVATE tests)
            if(URDPC_WL_GEN)
                target_include_directories(test_vulkan_presenter SYSTEM PRIVATE ${URDPC_WL_GEN})
            endif()
            target_compile_options(test_vulkan_presenter PRIVATE ${URDPC_WARNINGS})
            add_test(NAME vulkan_presenter COMMAND test_vulkan_presenter ${CMAKE_CURRENT_BINARY_DIR})
            set_tests_properties(vulkan_presenter PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        elseif(WIN32)
            # D3D11VA against OpenH264 on the same streams; skipped without a GPU that decodes
            add_executable(test_windows_hw_decoder tests/test_windows_hw_decoder.cpp)
            target_link_libraries(test_windows_hw_decoder PRIVATE urdpc_decode)
            target_include_directories(test_windows_hw_decoder PRIVATE tests)
            target_compile_definitions(test_windows_hw_decoder PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
            add_test(NAME windows_hw_decoder COMMAND test_windows_hw_decoder)
            set_tests_properties(windows_hw_decoder PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
            # what the D3D11 presenter draws, offscreen
            add_executable(test_d3d11_draw tests/test_d3d11_draw.cpp src/app/d3d11_draw.cpp)
            target_link_libraries(test_d3d11_draw PRIVATE urdpc_decode d3d11 dxgi)
            target_include_directories(test_d3d11_draw PRIVATE tests)
            target_compile_options(test_d3d11_draw PRIVATE ${URDPC_WARNINGS})
            add_test(NAME d3d11_draw COMMAND test_d3d11_draw)
            set_tests_properties(d3d11_draw PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            # the presenter's layers mode (DirectComposition); skipped without a desktop
            add_executable(test_dcomp_layers tests/test_dcomp_layers.cpp src/app/dcomp_layers.cpp src/app/d3d11_draw.cpp)
            target_link_libraries(test_dcomp_layers PRIVATE urdpc_decode d3d11 dxgi dcomp user32 gdi32)
            target_include_directories(test_dcomp_layers PRIVATE tests)
            target_compile_options(test_dcomp_layers PRIVATE ${URDPC_WARNINGS})
            add_test(NAME dcomp_layers COMMAND test_dcomp_layers)
            set_tests_properties(dcomp_layers PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            # the presenter on a window: its refresh clock (also the timer without a vertical blank), screen times
            add_executable(test_d3d11_presenter tests/test_d3d11_presenter.cpp src/app/d3d11_presenter.cpp
                                                src/app/d3d11_draw.cpp src/app/dcomp_layers.cpp)
            target_link_libraries(test_d3d11_presenter PRIVATE urdpc_decode SDL3::SDL3-static d3d11 dxgi dcomp dwmapi gdi32)
            target_include_directories(test_d3d11_presenter PRIVATE tests)
            target_compile_options(test_d3d11_presenter PRIVATE ${URDPC_WARNINGS})
            add_test(NAME d3d11_presenter COMMAND test_d3d11_presenter)
            # measures the display's real period: label timing, as audio_output_apple
            set_tests_properties(d3d11_presenter PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 LABELS timing)
            # AVC444 combined on the GPU
            add_executable(test_avc444_combine_d3d11 tests/test_avc444_combine_d3d11.cpp)
            target_link_libraries(test_avc444_combine_d3d11 PRIVATE urdpc_decode d3d11 dxgi)
            target_include_directories(test_avc444_combine_d3d11 PRIVATE tests)
            target_compile_options(test_avc444_combine_d3d11 PRIVATE ${URDPC_WARNINGS})
            target_compile_definitions(test_avc444_combine_d3d11 PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
            add_test(NAME avc444_combine_d3d11 COMMAND test_avc444_combine_d3d11)
            set_tests_properties(avc444_combine_d3d11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        endif()
        # the canvas publisher, the platform's own buffers
        add_executable(test_picture_pixels tests/test_picture_pixels.cpp)
        target_link_libraries(test_picture_pixels PRIVATE urdpc_decode)
        target_include_directories(test_picture_pixels PRIVATE tests)
        add_test(NAME picture_pixels COMMAND test_picture_pixels)
        add_executable(test_openh264_simd tests/test_openh264_simd.cpp)
        target_link_libraries(test_openh264_simd PRIVATE urdp3p_openh264 urdpc_proto)
        target_include_directories(test_openh264_simd PRIVATE tests
            3rdparty/openh264/codec/api/wels 3rdparty/openh264/codec/common/inc
            3rdparty/openh264/codec/decoder/core/inc 3rdparty/openh264/codec/decoder/plus/inc)
        add_test(NAME openh264_simd COMMAND test_openh264_simd)
        # the pool with the real decoders, every mode and pool size
        add_executable(test_decode_pool_streams tests/test_decode_pool_streams.cpp src/app/decode_pool.cpp)
        target_link_libraries(test_decode_pool_streams PRIVATE urdpc_decode Threads::Threads)
        target_include_directories(test_decode_pool_streams PRIVATE tests)
        target_compile_definitions(test_decode_pool_streams PRIVATE
            URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME decode_pool_streams COMMAND test_decode_pool_streams)
        # the session with a fake decoder: every platform
        add_executable(test_session tests/test_session.cpp src/app/session.cpp src/app/decode_pool.cpp
                       ${URDPC_AUDIO_SOURCES})
        target_link_libraries(test_session PRIVATE urdpc_appcore urdpc_codec SDL3::SDL3-static Threads::Threads)
        target_include_directories(test_session PRIVATE tests)
        add_test(NAME session COMMAND test_session)
        add_executable(test_decode_pool tests/test_decode_pool.cpp src/app/decode_pool.cpp)
        target_link_libraries(test_decode_pool PRIVATE urdpc_appcore Threads::Threads)
        target_include_directories(test_decode_pool PRIVATE tests)
        add_test(NAME decode_pool COMMAND test_decode_pool)
        # AVC444's two views combined on the CPU, against the CPU reference
        add_executable(test_avc444_combine_cpu tests/test_avc444_combine_cpu.cpp)
        target_link_libraries(test_avc444_combine_cpu PRIVATE urdpc_decode)
        target_include_directories(test_avc444_combine_cpu PRIVATE tests)
        target_compile_definitions(test_avc444_combine_cpu PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME avc444_combine_cpu COMMAND test_avc444_combine_cpu)
        # FFmpeg's decoder against OpenH264: every platform its library builds on
        add_executable(test_lavc_decoder tests/test_lavc_decoder.cpp)
        target_link_libraries(test_lavc_decoder PRIVATE urdpc_decode)
        target_include_directories(test_lavc_decoder PRIVATE tests)
        target_compile_definitions(test_lavc_decoder PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
                                   $<$<BOOL:${URDPC_LAVC_TARGET}>:URDPC_LAVC_BUILT>)
        add_test(NAME lavc_decoder COMMAND test_lavc_decoder)
        set_tests_properties(lavc_decoder PROPERTIES SKIP_RETURN_CODE 77)
        # H.264 syntax and the decoded picture buffer VA-API is driven with: every platform
        add_executable(test_h264_dpb tests/test_h264_dpb.cpp)
        target_link_libraries(test_h264_dpb PRIVATE urdpc_codec)
        target_include_directories(test_h264_dpb PRIVATE tests)
        target_compile_definitions(test_h264_dpb PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME h264_dpb COMMAND test_h264_dpb)
    endif()
    if(APPLE)
        # on a private pasteboard, never the user's
        add_executable(test_system_clipboard_apple tests/test_system_clipboard_apple.mm src/app/system_clipboard_apple.mm)
        target_link_libraries(test_system_clipboard_apple PRIVATE urdpc_appcore "-framework AppKit")
        target_include_directories(test_system_clipboard_apple PRIVATE tests)
        target_compile_options(test_system_clipboard_apple PRIVATE -fobjc-arc)
        add_test(NAME system_clipboard_apple COMMAND test_system_clipboard_apple)
        # the drawn windows: the login dialog, the manager; skipped without a window server session
        add_executable(test_native_dialog tests/test_native_dialog.cpp src/app/native_ui_apple.mm src/app/drawn_ui.cpp)
        target_link_libraries(test_native_dialog PRIVATE urdpc_appcore "-framework AppKit")
        target_include_directories(test_native_dialog PRIVATE tests)
        set_source_files_properties(src/app/native_ui_apple.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        add_test(NAME native_dialog COMMAND test_native_dialog)
        set_tests_properties(native_dialog PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    if(URDPC_BUILD_APP AND APPLE)
        add_executable(test_vt_decoder tests/test_vt_decoder.cpp src/app/vt_decoder.cpp)
        target_link_libraries(test_vt_decoder PRIVATE urdpc_codec "-framework VideoToolbox" "-framework IOSurface" "-framework CoreMedia"
                                                      "-framework CoreVideo" "-framework CoreFoundation")
        target_include_directories(test_vt_decoder PRIVATE tests)
        add_test(NAME vt_decoder COMMAND test_vt_decoder)
        # what the presenter's two ways draw of the pictures, offscreen
        add_executable(test_present_pictures tests/test_present_pictures.mm src/app/layer_tree_apple.mm
                                             src/app/metal_draw_apple.mm)
        target_link_libraries(test_present_pictures PRIVATE urdpc_decode "-framework Metal" "-framework QuartzCore"
                                                            "-framework CoreGraphics" "-framework Foundation")
        target_include_directories(test_present_pictures PRIVATE tests)
        target_compile_options(test_present_pictures PRIVATE -fobjc-arc ${URDPC_WARNINGS})
        target_compile_definitions(test_present_pictures PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME present_pictures COMMAND test_present_pictures)
        set_tests_properties(present_pictures PROPERTIES LABELS timing)  # real time, as audio_output_apple
        # AVC444's two views combined on the GPU, against the CPU reference
        add_executable(test_avc444_combine tests/test_avc444_combine.mm)
        target_link_libraries(test_avc444_combine PRIVATE urdpc_decode "-framework Foundation")
        target_include_directories(test_avc444_combine PRIVATE tests)
        target_compile_options(test_avc444_combine PRIVATE -fobjc-arc ${URDPC_WARNINGS})
        target_compile_definitions(test_avc444_combine PRIVATE URDPC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME avc444_combine COMMAND test_avc444_combine)
    endif()
    # seed corpora for the fuzz targets, from the scripted server
    add_executable(urdpc-make-seeds fuzz/make_seeds.cpp)
    target_link_libraries(urdpc-make-seeds PRIVATE urdpc_codec)
    target_include_directories(urdpc-make-seeds PRIVATE tests)
    # every test ends: a driver call that never returns fails its test at
    # TIMEOUT (ctest's default is 1500 s) instead of holding the run; tests
    # on GPUs and windows set their own, shorter ones above
    get_property(urdpc_tests DIRECTORY PROPERTY TESTS)
    foreach(t IN LISTS urdpc_tests)
        get_test_property(${t} TIMEOUT urdpc_timeout)
        if(NOT urdpc_timeout)
            set_tests_properties(${t} PROPERTIES TIMEOUT 300)
        endif()
    endforeach()
endif()

if(URDPC_FUZZ)
    foreach(f x224 mcs rdp fastpath dvc zgfx gfx disp rdpsnd h264 rdp_client cliprdr credssp bitmaps)
        add_executable(fuzz_${f} fuzz/fuzz_${f}.cpp)
        target_link_libraries(fuzz_${f} PRIVATE urdpc_codec)
        target_link_options(fuzz_${f} PRIVATE -fsanitize=fuzzer)
    endforeach()
    add_executable(fuzz_mac_input fuzz/fuzz_mac_input.cpp)
    target_link_libraries(fuzz_mac_input PRIVATE urdpc_appcore)
    target_link_options(fuzz_mac_input PRIVATE -fsanitize=fuzzer)
    add_executable(fuzz_json fuzz/fuzz_json.cpp)
    target_link_libraries(fuzz_json PRIVATE urdpc_appcore)
    target_link_options(fuzz_json PRIVATE -fsanitize=fuzzer)
    if(NOT WIN32)
        add_executable(fuzz_manager fuzz/fuzz_manager.cpp)
        target_link_libraries(fuzz_manager PRIVATE urdpc_appcore)
        target_link_options(fuzz_manager PRIVATE -fsanitize=fuzzer)
        add_executable(fuzz_clip_sync fuzz/fuzz_clip_sync.cpp)
        target_link_libraries(fuzz_clip_sync PRIVATE urdpc_appcore Threads::Threads)
        target_link_options(fuzz_clip_sync PRIVATE -fsanitize=fuzzer)
    endif()
endif()

# ThreadSanitizer: the third party suppressions for every test (tools/tsan.supp says why each),
# and no NVDEC: libnvcuvid's threads call the old pthread_cond_timedwait@GLIBC_2.2.5, on which
# TSan's interceptor crashes (VA-API and the software decoders are still tested)
if(URDPC_TSAN AND URDPC_BUILD_TESTS)
    get_property(urdpc_tests DIRECTORY PROPERTY TESTS)
    foreach(t IN LISTS urdpc_tests)
        set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT
                     "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tools/tsan.supp" "URDPC_NO_NVDEC=1")
    endforeach()
endif()

# AddressSanitizer: LeakSanitizer's third party suppressions for every test (tools/lsan.supp says
# why each); leaks in this project's code still fail
if(URDPC_SANITIZE AND URDPC_BUILD_TESTS)
    get_property(urdpc_tests DIRECTORY PROPERTY TESTS)
    foreach(t IN LISTS urdpc_tests)
        set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT
                     "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tools/lsan.supp")
    endforeach()
endif()
