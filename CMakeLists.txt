cmake_minimum_required(VERSION 3.24)
project(OPWSUpscale LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the .asi must not depend on a VC++ redistributable being installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "OPWSUpscale must be built for x64")
endif()

add_compile_options(/W4 /permissive- /utf-8 /EHsc)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)

# ---- game-independent helpers: scanner, PE helpers, signature table, log ----
add_library(opws_common STATIC
  src/common/pattern.cpp
  src/common/pe_image.cpp
  src/common/signatures.cpp
  src/common/memory.cpp
  src/common/win.cpp
  src/common/log.cpp)
target_include_directories(opws_common PUBLIC src/common)

# ---- pure logic shared by the mod and the tests ----
add_library(opwsu_logic STATIC src/upscale/config.cpp src/upscale/perfstats.cpp src/upscale/cmdbuf.cpp src/upscale/cpuprof.cpp src/upscale/cpusave.cpp
  src/upscale/gpuqueue.cpp src/upscale/inplace.cpp
  src/upscale/reproject.cpp src/upscale/upscalerparams.cpp src/upscale/nearcode.cpp src/upscale/pinned.cpp
  src/upscale/expab.cpp src/upscale/drawsort.cpp src/upscale/hudraster.cpp)
target_link_libraries(opwsu_logic PUBLIC opws_common)
target_include_directories(opwsu_logic PUBLIC src/upscale)

# ---- the mod ----
add_library(OPWSUpscale SHARED src/upscale/main.cpp src/upscale/frame.cpp
  src/upscale/optiscaler.cpp src/upscale/threadstats.cpp src/upscale/validate.cpp
  src/upscale/d3dutil.cpp src/upscale/upscaler.cpp src/upscale/passtimers.cpp src/upscale/mipbias.cpp
  src/upscale/experiments.cpp src/upscale/enginestats.cpp src/upscale/envpass.cpp src/upscale/sigcache.cpp src/upscale/hud.cpp
  src/upscale/version.rc)
target_link_libraries(OPWSUpscale PRIVATE opwsu_logic opws_common)
set_target_properties(OPWSUpscale PROPERTIES SUFFIX ".asi")

# ---- offline tests ----
enable_testing()
add_executable(opwsu_tests tests/tests.cpp)
target_link_libraries(opwsu_tests PRIVATE opwsu_logic opws_common)
# the shipped ini, checked against the code defaults by the unit tests
target_compile_definitions(opwsu_tests PRIVATE OPWSU_DIST_INI=L"${CMAKE_CURRENT_SOURCE_DIR}/dist/OPWSUpscale.ini")
# The game exe for the signature test: -DOPWS_GAME_EXE=<path>, or the OPWS_GAME_EXE environment variable at the
# first configure. Empty = not configured.
if(DEFINED ENV{OPWS_GAME_EXE})
  file(TO_CMAKE_PATH "$ENV{OPWS_GAME_EXE}" _opws_game_exe_default)
else()
  set(_opws_game_exe_default "")
endif()
set(OPWS_GAME_EXE "${_opws_game_exe_default}"
    CACHE FILEPATH "Game executable (OPWS.exe) used by the offline signature test; empty = test skipped")
add_test(NAME unit COMMAND opwsu_tests --unit)
add_test(NAME signatures_vs_exe COMMAND opwsu_tests --exe "${OPWS_GAME_EXE}")
# without the game exe (not configured, another machine, CI) the signature test reports "skipped", not "failed"
set_tests_properties(signatures_vs_exe PROPERTIES SKIP_RETURN_CODE 77)
