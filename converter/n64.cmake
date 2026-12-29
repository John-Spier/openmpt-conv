# N64 ROMs: the N64 Soundbank Tool's libraries (jombo23/N64-Tools, public
# domain, vendored in n64tools/; see n64tools/README.md). N64SoundLibrary
# reads sound banks and N64MidiLibrary sequences, each with its game
# configuration reader. They are MFC code, built against n64tools/mfc_compat,
# a stand-in for the parts of MFC they use (and off Windows, Win32 too).
# CONV_N64_MFC=ON builds them against Microsoft's MFC instead (static,
# multi-byte; needs Visual Studio's ATL/MFC). Both libraries have classes of
# the same name with different code (GECompression, yay0, ...), so each source
# is compiled inside a namespace, n64sound or n64midi, by a wrapper generated
# here; n64_prelude.h includes every system header first, outside it.
set(n64 "${CMAKE_CURRENT_SOURCE_DIR}/n64tools")
if(MSVC)
  option(CONV_N64_MFC "Build the N64 tools against Microsoft's MFC instead of n64tools/mfc_compat" OFF)
else()
  set(CONV_N64_MFC OFF)
endif()
set(n64_gen "${CMAKE_CURRENT_BINARY_DIR}/n64")
function(n64_wrap out_var ns)
  set(result)
  foreach(src IN LISTS ARGN)
    get_filename_component(name "${src}" NAME_WE)
    get_filename_component(dir "${src}" DIRECTORY)
    get_filename_component(folder "${dir}" NAME)
    set(gen "${n64_gen}/${ns}/${folder}_${name}.cpp")
    file(WRITE "${gen}.tmp" "#include \"n64_prelude.h\"\nnamespace ${ns}\n{\n#include \"${src}\"\n}\n")
    configure_file("${gen}.tmp" "${gen}" COPYONLY)
    list(APPEND result "${gen}")
  endforeach()
  set(${out_var} ${result} PARENT_SCOPE)
endfunction()

file(GLOB n64_sound_sources CONFIGURE_DEPENDS "${n64}/N64SoundLibrary/*.cpp")
n64_wrap(n64_sound n64sound ${n64_sound_sources} "${n64}/N64SoundToolReader/N64SoundToolReader.cpp" "${n64}/N64SoundbankTool/vgmtrans2009/DLSFile.cpp")
file(GLOB n64_midi_sources CONFIGURE_DEPENDS "${n64}/N64MidiLibrary/*.cpp")
n64_wrap(n64_midi n64midi ${n64_midi_sources} "${n64}/N64MidiToolReader/N64MidiToolReader.cpp")
add_library(n64tools STATIC ${n64_sound} ${n64_midi} ${n64}/n64_export.cpp)
target_include_directories(n64tools PRIVATE ${n64} ${n64}/N64SoundbankTool ${n64}/N64SoundbankTool/vgmtrans2009 ${root}/include/zlib)
target_include_directories(n64tools PUBLIC ${n64}/api)
target_compile_features(n64tools PRIVATE cxx_std_17)
if(CONV_N64_MFC)
  target_compile_definitions(n64tools PRIVATE CONV_N64_MFC _MBCS)
else()
  target_include_directories(n64tools BEFORE PRIVATE ${n64}/mfc_compat)
  if(NOT WIN32)
    target_include_directories(n64tools BEFORE PRIVATE ${n64}/mfc_compat/posix)
  endif()
endif()
if(MSVC)
  set_property(TARGET n64tools PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(n64tools PRIVATE /w /bigobj /EHsc)
  target_compile_definitions(n64tools PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
else()
  target_compile_options(n64tools PRIVATE -w -fpermissive $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-c++11-narrowing>)
endif()
target_link_libraries(n64tools PRIVATE zlibstatic)
target_link_libraries(openmpt-conv PRIVATE n64tools)
# The games' bank and sequence locations, read at run time from next to the
# executable (in its configuration's folder with multi-configuration generators).
add_custom_command(TARGET openmpt-conv POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
  "${n64}/config/gameconfig.ini" "${n64}/config/gameconfigsound.ini" "${n64}/config/gameconfigmidi.ini" "$<TARGET_FILE_DIR:openmpt-conv>")
