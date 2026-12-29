# Build just the PCSX-Redux conversion code, without the emulator.
set(redux "${CMAKE_CURRENT_SOURCE_DIR}/pcsx-redux")
if(NOT EXISTS "${redux}/third_party/fmt/src/format.cc" OR NOT EXISTS "${redux}/third_party/args/args.hxx")
  message(FATAL_ERROR "Run git submodule update --init converter/pcsx-redux and then git -C converter/pcsx-redux submodule update --init third_party/fmt third_party/args")
endif()

# xmconv has a fixed SPU ceiling. Give its existing layout and fitting passes
# a per-call limit in the build tree. Leave the pinned checkout untouched.
set(xm_dir "${redux}/src/supportpsx")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${xm_dir}/xm-convert.h" "${xm_dir}/xm-convert.cc")
file(READ "${xm_dir}/xm-convert.h" header)
file(READ "${xm_dir}/xm-convert.cc" xm)
string(REPLACE "struct Options {" "struct Options {\n    unsigned spuBudget = 512 * 1024 - 0x1010;\n    bool *reduced = nullptr;" header "${header}")
string(REPLACE "constexpr unsigned c_spuMemory = 512 * 1024 - 0x1010;" "" xm "${xm}")
string(REPLACE "c_spuMemory" "options.spuBudget" xm "${xm}")
string(REPLACE "biggest->rateShift++;" "biggest->rateShift++; if(options.reduced) *options.reduced = true;" xm "${xm}")
# The CLI budget is inclusive. Keep exact fits rather than halving them again.
string(REPLACE ">= options.spuBudget" "> options.spuBudget" xm "${xm}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/supportpsx/xm-convert.h" CONTENT "${header}" @ONLY)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/xm-budget.cc" CONTENT "${xm}" @ONLY)

set(mod_source "${redux}/tools/modconv/modconv.cc")
# modconv expands a 16-bit MOD word count to bytes in place. Widen that
# temporary to avoid wrapping long one-shots and misreading subsequent PCM.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${mod_source}")
file(READ "${mod_source}" mod)
string(REPLACE "auto length = sample.get<SampleLength>().value;" "unsigned length = sample.get<SampleLength>().value;" mod "${mod}")
string(REPLACE "fullLength >= spuMemory" "fullLength > spuMemory" mod "${mod}")
set(mod_source "${CMAKE_CURRENT_BINARY_DIR}/modconv.cc")
file(CONFIGURE OUTPUT "${mod_source}" CONTENT "${mod}" @ONLY)
set_source_files_properties("${mod_source}" PROPERTIES COMPILE_DEFINITIONS "main=redux_modconv")
add_library(psx STATIC psx.cpp console_xm.cpp "${mod_source}" "${CMAKE_CURRENT_BINARY_DIR}/xm-budget.cc"
  ${redux}/src/support/file.cc ${redux}/src/supportpsx/adpcm.cc
  ${redux}/src/supportpsx/spu-sample-layout.cc ${redux}/third_party/fmt/src/format.cc)
target_include_directories(psx PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" ${redux} ${redux}/src ${redux}/third_party
  ${redux}/third_party/fmt/include ${root}/include/zlib)
target_compile_features(psx PRIVATE cxx_std_20)
if(MSVC)
  set_property(TARGET psx PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_compile_options(psx PRIVATE /utf-8 /bigobj)
  target_compile_definitions(psx PRIVATE UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(openmpt-conv PRIVATE psx)
