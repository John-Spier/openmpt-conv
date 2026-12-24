cmake_minimum_required(VERSION 3.20)
project(openmpt-conv LANGUAGES C CXX)

set(root "${CMAKE_CURRENT_SOURCE_DIR}/..")
file(GLOB engine CONFIGURE_DEPENDS
  ${root}/common/*.cpp ${root}/soundlib/*.cpp ${root}/sounddsp/*.cpp
  ${root}/soundlib/plugins/*.cpp ${root}/soundlib/plugins/dmo/*.cpp
  ${root}/src/openmpt/soundfile_write/*.cpp ${root}/unarchiver/*.cpp)
add_executable(openmpt-conv main.cpp opl.cpp ${root}/mptrack/ModConvert.cpp ${root}/tracklib/SampleEdit.cpp ${engine}
  ${root}/include/r8brain/r8bbase.cpp
  ${root}/include/miniz/miniz.c ${root}/include/minimp3/minimp3.c
  ${root}/include/stb_vorbis/stb_vorbis.c)
target_compile_features(openmpt-conv PRIVATE cxx_std_20)
target_include_directories(openmpt-conv PRIVATE ${root} ${root}/src ${root}/common ${root}/include)
target_compile_definitions(openmpt-conv PRIVATE LIBOPENMPT_BUILD MPT_BUILD_CONVERTER
  MPT_BUILD_HACK_ARCHIVE_SUPPORT MPT_ENABLE_FILEIO MPT_WITH_MINIZ MPT_WITH_MINIMP3
  MPT_WITH_STBVORBIS STB_VORBIS_NO_PULLDATA_API STB_VORBIS_NO_STDIO)
target_precompile_headers(openmpt-conv PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${root}/common/stdafx.h>")
if(MSVC)
  set_property(TARGET openmpt-conv PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(openmpt-conv PRIVATE /utf-8 /bigobj)
  target_compile_definitions(openmpt-conv PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(openmpt-conv PRIVATE winmm rpcrt4)
endif()
include(psx.cmake)
