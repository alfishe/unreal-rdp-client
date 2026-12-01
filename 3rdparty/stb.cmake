# stb_image / stb_image_write (public domain, see stb/LICENSE): image files
# on the clipboard. Target: urdp3p_stb. The same file is in
# unreal-rdp.
set(_urdp3p_stb ${CMAKE_CURRENT_LIST_DIR}/stb)
add_library(urdp3p_stb STATIC ${_urdp3p_stb}/stb_impl.c)
target_include_directories(urdp3p_stb SYSTEM PUBLIC ${_urdp3p_stb})
if(NOT MSVC)
  target_compile_options(urdp3p_stb PRIVATE -w)
  target_link_libraries(urdp3p_stb PRIVATE m)
endif()
