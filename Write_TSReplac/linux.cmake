# EDCB output plugin for Linux. Uses the FFmpeg libraries of the distribution, see README.md.
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavfilter libavcodec libswscale libavutil)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(EDCB_INI_ROOT "/var/local/edcb" CACHE STRING "EDCB settings directory, the same as EDCB was built with")
set(EDCB_LIB_ROOT "/usr/local/lib/edcb" CACHE STRING "EDCB plugin directory, the same as EDCB was built with")
add_compile_definitions(EDCB_INI_ROOT="${EDCB_INI_ROOT}" _FILE_OFFSET_BITS=64)

set(_app "${CMAKE_CURRENT_SOURCE_DIR}/../app")
set(_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY "${_app}" OUTPUT_VARIABLE _revision OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT _revision)
  set(_revision "source")
endif()
file(WRITE "${_generated}/rgy_rev.h" "#pragma once\n#define ENCODER_REV \"host-${_revision}\"\n#define ENABLE_METRIC_FRAMEWORK 0\n")

# The same checks and switches as in ../meson.build.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::FFMPEG)
check_cxx_source_compiles("#include <libavutil/channel_layout.h>
int main() { AVChannelLayout layout; (void)layout; return 0; }" AV_CHANNEL_LAYOUT_STRUCT_AVAIL)
check_cxx_source_compiles("#include <libavutil/frame.h>
int main() { AVFrame *frame = nullptr; return frame ? (int)frame->duration : 0; }" AV_FRAME_DURATION_AVAIL)
check_cxx_source_compiles("extern \"C\" {
#include <libavcodec/codec_par.h>
}
int main() { AVCodecParameters *par = nullptr; return par && par->coded_side_data; }" AVCODEC_PAR_CODED_SIDE_DATA_AVAIL)
unset(CMAKE_REQUIRED_LIBRARIES)
set(_config "#pragma once\n#define ENABLE_AVSW_READER 1\n#define ENABLE_CUSTOM_VPP 1\n#define ENABLE_AVCODEC_OUT_THREAD 1\n#define ENABLE_AVCODEC_AUDPROCESS_THREAD 1\n#define ENABLE_CPP_REGEX 1\n")
foreach(_off RAW_READER AVI_READER AVISYNTH_READER VAPOURSYNTH_READER SM_READER LIBASS_SUBBURN ADVANCED_DEINTERLACE MVC_ENCODING
    FPS_CONVERSION OPENCL SESSION_THREAD_CONFIG LIBAVDEVICE LIBDOVI LIBHDR10PLUS VULKAN LIBPLACEBO DTL)
  string(APPEND _config "#define ENABLE_${_off} 0\n")
endforeach()
foreach(_check AV_CHANNEL_LAYOUT_STRUCT_AVAIL AV_FRAME_DURATION_AVAIL AVCODEC_PAR_CODED_SIDE_DATA_AVAIL)
  if(${_check})
    string(APPEND _config "#define ${_check} 1\n")
  else()
    string(APPEND _config "#define ${_check} 0\n")
  endif()
endforeach()
file(WRITE "${_generated}/rgy_config.h" "${_config}")

set(_core_sources cpu_info gpu_info rgy_avlog rgy_avutil rgy_bitstream rgy_bitstream_aac rgy_codepage rgy_def rgy_env
  rgy_err rgy_event rgy_filesystem rgy_log rgy_memmem rgy_pipe rgy_pipe_linux rgy_simd rgy_tsdemux rgy_tscut rgy_tsstruct
  rgy_tsutil rgy_util rgy_version tsreplace)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  list(APPEND _core_sources rgy_bitstream_avx2 rgy_memmem_avx2 rgy_bitstream_avx512bw rgy_memmem_avx512bw)
  set_source_files_properties("${_app}/rgy_bitstream_avx2.cpp" "${_app}/rgy_memmem_avx2.cpp" PROPERTIES COMPILE_OPTIONS "-mavx2;-mpopcnt;-mbmi;-mbmi2")
  set_source_files_properties("${_app}/rgy_bitstream_avx512bw.cpp" "${_app}/rgy_memmem_avx512bw.cpp" PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512bw;-mpopcnt;-mbmi;-mbmi2")
endif()
list(TRANSFORM _core_sources PREPEND "${_app}/")
list(TRANSFORM _core_sources APPEND ".cpp")
# The core is built with its own warning settings; errors in it are handled upstream.
add_library(tsreplace_core STATIC ${_core_sources})
target_compile_definitions(tsreplace_core PUBLIC LINUX UNIX TSREPLACE_STATIC_FFMPEG __STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS PRIVATE TSREPLACE_LIBRARY)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  target_compile_definitions(tsreplace_core PUBLIC LINUX64)
else()
  target_compile_definitions(tsreplace_core PUBLIC LINUX32)
endif()
target_compile_options(tsreplace_core PRIVATE -w)
target_include_directories(tsreplace_core SYSTEM PUBLIC "${_generated}" "${_app}")
target_link_libraries(tsreplace_core PUBLIC PkgConfig::FFMPEG Threads::Threads ${CMAKE_DL_LIBS})

add_library(Write_TSReplac MODULE src/plugin.cpp src/WebSettings.cpp)
set_target_properties(Write_TSReplac PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(Write_TSReplac PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
target_link_options(Write_TSReplac PRIVATE -Wl,--no-undefined)
add_executable(TSReplacHost src/Host.cpp src/BuiltinEncoder.cpp)
target_link_libraries(TSReplacHost PRIVATE tsreplace_core)
foreach(_target Write_TSReplac TSReplacHost)
  target_compile_options(${_target} PRIVATE -Wall -Wextra)
endforeach()

install(TARGETS Write_TSReplac LIBRARY DESTINATION "${EDCB_LIB_ROOT}" PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
install(TARGETS TSReplacHost RUNTIME DESTINATION "${EDCB_LIB_ROOT}")

include(CTest)
if(BUILD_TESTING)
  add_executable(linux_tests tests/linux_tests.cpp)
  target_compile_options(linux_tests PRIVATE -Wall -Wextra)
  target_link_libraries(linux_tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  add_test(NAME plugin_integration COMMAND linux_tests $<TARGET_FILE:Write_TSReplac> $<TARGET_FILE:TSReplacHost>)
  set_tests_properties(plugin_integration PROPERTIES TIMEOUT 60)
endif()
