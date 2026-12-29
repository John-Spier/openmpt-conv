# Build Furnace's engine (song model, file loaders and savers, chip emulation
# and VGM export) as a static library without the GUI or audio backends.
set(fur "${CMAKE_CURRENT_SOURCE_DIR}/furnace")
foreach(dep extern/fmt/include/fmt/core.h extern/adpcm/oki_codec.c extern/YM2414-LLE/opz_lle.c)
  if(NOT EXISTS "${fur}/${dep}")
    message(FATAL_ERROR "Run git submodule update --init converter/furnace and then git -C converter/furnace submodule update --init extern/fmt extern/adpcm extern/YM2414-LLE")
  endif()
endforeach()

foreach(opt BUILD_GUI USE_SDL2 USE_RTMIDI USE_BACKWARD WITH_LOCALE WITH_OGG WITH_MPEG
    WITH_JACK WITH_ASIO WITH_PORTAUDIO WITH_JSON WITH_INSTRUMENTS WITH_WAVETABLES WITH_DEMOS
    WITH_RENDER_SDL WITH_RENDER_OPENGL WITH_RENDER_OPENGL1 WITH_RENDER_DX11 WITH_RENDER_DX9 WITH_RENDER_METAL USE_FREETYPE)
  set(${opt} OFF CACHE BOOL "Disabled for openmpt-conv" FORCE)
endforeach()
# The engine's file player does not compile without libsndfile.
set(USE_SNDFILE ON CACHE BOOL "Required by Furnace's engine" FORCE)

# Furnace expects to be the top-level project. Configure a copy of its
# CMakeLists from the build tree with absolute paths into the pinned checkout,
# which remains unchanged. Then add a library target while Furnace's source and
# dependency lists are still in scope.
set(fur_build "${CMAKE_CURRENT_BINARY_DIR}/furnace")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${fur}/CMakeLists.txt")
file(READ "${fur}/CMakeLists.txt" script)
string(REPLACE "\${CMAKE_SOURCE_DIR}" "${fur}" script "${script}")
string(REPLACE "\${CMAKE_CURRENT_SOURCE_DIR}" "${fur}" script "${script}")
string(REPLACE "\${CMAKE_BINARY_DIR}" "\${CMAKE_CURRENT_BINARY_DIR}" script "${script}")
string(REGEX REPLACE "([ \t\n(\"])(src|extern|res)/" "\\1${fur}/\\2/" script "${script}")
string(REGEX REPLACE "add_subdirectory\\(${fur}/extern/([^ )]+)" "add_subdirectory(${fur}/extern/\\1 \${CMAKE_CURRENT_BINARY_DIR}/extern/\\1" script "${script}")
string(APPEND script [=[

list(REMOVE_ITEM USED_SOURCES "@fur@/src/main.cpp")
# The Linux desktop metadata comes from a shell script; the engine needs none.
list(FILTER USED_SOURCES EXCLUDE REGEX "appdata\\.xml$")
list(TRANSFORM USED_SOURCES REPLACE "^@fur@/src/engine/platform/multipcm.cpp$" "@furbuild@/patched/multipcm.cpp")
add_library(furnace-engine STATIC ${USED_SOURCES})
target_include_directories(furnace-engine SYSTEM PUBLIC ${DEPENDENCIES_INCLUDE_DIRS} "@fur@/src" "@fur@/src/engine")
target_include_directories(furnace-engine PRIVATE "@fur@/src/engine/platform")
target_compile_options(furnace-engine PRIVATE ${DEPENDENCIES_COMPILE_OPTIONS})
target_compile_definitions(furnace-engine PUBLIC ${DEPENDENCIES_DEFINES})
target_link_libraries(furnace-engine PUBLIC ${DEPENDENCIES_LIBRARIES})
target_precompile_headers(furnace-engine PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:@fur@/src/pch.h>")
if(MSVC)
  target_compile_options(furnace-engine PRIVATE /utf-8 /bigobj /w)
else()
  # Without the GUI and SDL, a few engine files lose the headers that brought
  # memset and UINT_MAX in.
  target_compile_options(furnace-engine PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstring>" "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include climits>")
endif()
]=])
string(REPLACE "@fur@" "${fur}" script "${script}")
string(REPLACE "@furbuild@" "${fur_build}" script "${script}")

# Patched engine sources. MultiPCM's VGM writer never writes slot registers
# ("a<7 && a>9" is always false) and selects slot 0 or 1 only.
file(READ "${fur}/src/engine/platform/multipcm.cpp" text)
string(REPLACE "addWrite(1,slotsMPCM[(c>>4)&0x1f]); \\\n    if (a<7 && a>9) { \\\n      addWrite(2,a&0xf); \\\n      addWrite(0,v); \\\n    } \\"
  "addWrite(1,slotsMPCM[(c)&0x1f]); \\\n    addWrite(2,(a)&0xf); \\\n    addWrite(0,v); \\" text "${text}")
if(NOT text MATCHES "addWrite\\(2,\\(a\\)&0xf\\)")
  message(FATAL_ERROR "furnace.cmake: the MultiPCM patch no longer applies to this Furnace version")
endif()
file(CONFIGURE OUTPUT "${fur_build}/patched/multipcm.cpp" CONTENT "${text}" @ONLY)
set(old "")
if(EXISTS "${fur_build}/src/CMakeLists.txt")
  file(READ "${fur_build}/src/CMakeLists.txt" old)
endif()
if(NOT old STREQUAL script)
  file(WRITE "${fur_build}/src/CMakeLists.txt" "${script}")
endif()
add_subdirectory("${fur_build}/src" "${fur_build}/bin" EXCLUDE_FROM_ALL)
