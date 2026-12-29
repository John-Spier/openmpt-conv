# VGMTrans (zlib license) finds sequences, instrument sets and samples in
# console rips, raw data and MAME ROM sets and converts them to MIDI and SF2 or
# DLS. Its core (src/main, no Qt) is built with its vendored fmt and spdlog
# (MIT), mio and nlohmann-json (MIT), unarr (LGPL-3.0, RAR only, for RSN
# files) and minizip from OpenMPT's zlib. libchdr is left out, so MAME CHD
# images are not read. The formats and loaders register themselves through
# static objects, so everything is an object library linked straight into the
# executable. vgmtrans_in.cpp, the only user, is built here too: VGMTrans's
# fmt 12 headers must not meet Furnace's fmt 10 in the converter's sources.
set(vgt "${CMAKE_CURRENT_SOURCE_DIR}/vgmtrans")
if(NOT EXISTS "${vgt}/src/main/Root.cpp" OR NOT EXISTS "${vgt}/lib/fmt/src/format.cc" OR NOT EXISTS "${vgt}/lib/spdlog/include/spdlog/spdlog.h")
  message(FATAL_ERROR "Run git submodule update --init converter/vgmtrans, then git -C converter/vgmtrans submodule update --init lib/fmt lib/spdlog")
endif()
set(vgt_main "${vgt}/src/main")
file(GLOB_RECURSE vgt_sources CONFIGURE_DEPENDS "${vgt_main}/*.cpp")
list(FILTER vgt_sources EXCLUDE REGEX "/CHDLoader\\.cpp$")
set(unarr "${vgt}/lib/unarr")
set(unarr_sources
  common/conv.c common/crc32.c common/stream.c common/unarr.c
  lzmasdk/CpuArch.c lzmasdk/Ppmd7.c lzmasdk/Ppmd7aDec.c lzmasdk/LzmaDec.c
  rar/filter-rar.c rar/uncompress-rar.c rar/huffman-rar.c rar/rar.c rar/rarvm.c rar/parse-rar.c)
list(TRANSFORM unarr_sources PREPEND "${unarr}/")
set(minizip "${root}/include/zlib/contrib/minizip")
set(minizip_sources ${minizip}/ioapi.c ${minizip}/unzip.c)
if(WIN32)
  list(APPEND minizip_sources ${minizip}/iowin32.c)
endif()

set(VCS_TAG "submodule")
execute_process(COMMAND git -C "${vgt}" rev-parse --short HEAD OUTPUT_VARIABLE VCS_HASH OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
set(VCS_BRANCH "submodule")
configure_file("${vgt_main}/version.h.in" "${CMAKE_CURRENT_BINARY_DIR}/vgmtrans/version.h")

add_library(vgmtrans-core OBJECT ${vgt_sources} ${vgt}/lib/fmt/src/format.cc ${vgt}/lib/fmt/src/os.cc
  ${unarr_sources} ${minizip_sources} vgmtrans_in.cpp)
target_compile_features(vgmtrans-core PRIVATE cxx_std_20)
target_include_directories(vgmtrans-core PRIVATE
  ${vgt_main} ${vgt_main}/formats ${vgt_main}/formats/common ${vgt_main}/util ${vgt_main}/io
  ${vgt_main}/components ${vgt_main}/components/instr ${vgt_main}/components/matcher
  ${vgt_main}/components/seq ${vgt_main}/conversion ${vgt_main}/loaders
  ${CMAKE_CURRENT_BINARY_DIR}/vgmtrans ${vgt}/lib/mio ${vgt}/lib ${unarr}
  ${vgt}/lib/fmt/include ${vgt}/lib/spdlog/include ${minizip} ${root}/include/zlib)
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("int main() { const char *file_name = __FILE_NAME__; return file_name[0]; }" HAS__FILE_NAME__)
target_compile_definitions(vgmtrans-core PRIVATE SPDLOG_FMT_EXTERNAL HAS__FILE_NAME__=$<BOOL:${HAS__FILE_NAME__}>
  "DEV_ENV_BUILD_TREE=\"${CMAKE_CURRENT_BINARY_DIR}\"")
if(MSVC)
  set_property(TARGET vgmtrans-core PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(vgmtrans-core PRIVATE /w /utf-8 /bigobj /Zc:__cplusplus)
  target_compile_definitions(vgmtrans-core PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS _USE_MATH_DEFINES)
else()
  target_compile_options(vgmtrans-core PRIVATE -w)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(vgmtrans-core PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-fmacro-prefix-map=${vgt}/=>")
  endif()
endif()
target_link_libraries(openmpt-conv PRIVATE vgmtrans-core zlibstatic)
# FilenameMatcher (only the PS2 CSL format uses it) pairs files by their whole
# path, so a .sq, .hd and .bd on disk never meet; a copy compares the paths
# without the extension (files inside one PSF2 still share theirs).
file(READ "${vgt_main}/components/matcher/FilenameMatcher.h" vgt_matcher)
string(REPLACE "id = pathToUtf8String(rawfile->path());" "id = pathToUtf8String(std::filesystem::path(rawfile->path()).replace_extension());" vgt_matcher_fixed "${vgt_matcher}")
if(vgt_matcher_fixed STREQUAL vgt_matcher)
  message(FATAL_ERROR "VGMTrans's FilenameMatcher.h changed: update the patch in vgmtrans.cmake")
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vgmtrans-patch/FilenameMatcher.h.new" "${vgt_matcher_fixed}")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/vgmtrans-patch/FilenameMatcher.h.new" "${CMAKE_CURRENT_BINARY_DIR}/vgmtrans-patch/FilenameMatcher.h" COPYONLY)
target_include_directories(vgmtrans-core BEFORE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/vgmtrans-patch")
# VGMTrans reads MAME ROM sets with this catalogue, next to the executable.
add_custom_command(TARGET openmpt-conv POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
  "${vgt}/bin/mame_roms.json" "$<TARGET_FILE_DIR:openmpt-conv>")
