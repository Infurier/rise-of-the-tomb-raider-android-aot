cmake_minimum_required(VERSION 3.22)
project(rottrrecomp C CXX)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
option(W64_LAZY_JIT "Clean-room on-device Cranelift ARM64 JIT (zero lifted game code)" ON)
set(DXVK32_SOURCE "${ROOT}/third_party/dxvk-3.2.1" CACHE PATH "Pinned DXVK 3.2.1 (tools/fetch_deps.sh)")
set(DXVK_SOURCE "${ROOT}/build/dxvk-src" CACHE PATH "DXVK 1.9 prepared by gfx/dxvk/prepare.py + shaders.py")
set(DXVK_LIBS "${ROOT}/build/dxvk-modern/lib" CACHE PATH "DXVK 3.2.1 shared libraries (tools/build_dxvk_android.sh)")
set(ROTTR_JIT_LIB "${ROOT}/jit/target/aarch64-linux-android/release/librottrjit.a" CACHE FILEPATH "Cranelift ARM64 static library for Lazy JIT")

# Ensure every shared library (SDL3, libmain, adrenotools hooks) is 16-KiB ELF page aligned for Android 15+.
add_link_options("-Wl,-z,max-page-size=16384")

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${ROOT}/third_party/SDL3-3.2.12 sdl3)

# Modern DXVK 3.2.1: upstream shared libraries, DT_NEEDED from
# libmain so the Android linker loads them from the APK exactly
# like libSDL3 (no dlopen path hunting, extractNativeLibs=false).
foreach(_dxvk dxgi d3d11)
  if(NOT EXISTS "${DXVK_LIBS}/libdxvk_${_dxvk}.so")
    message(FATAL_ERROR "missing ${DXVK_LIBS}/libdxvk_${_dxvk}.so - run tools/build_dxvk_android.sh first")
  endif()
  add_library(dxvk_${_dxvk} SHARED IMPORTED)
  set_target_properties(dxvk_${_dxvk} PROPERTIES IMPORTED_LOCATION "${DXVK_LIBS}/libdxvk_${_dxvk}.so")
endforeach()


# DXVK native 1.9 (static), for libmain19.
add_subdirectory(${ROOT}/gfx/dxvk dxvk)

set(ADRENO_DIR "")
if(EXISTS ${ROOT}/third_party/libadrenotools/CMakeLists.txt)
  set(ADRENO_DIR ${ROOT}/third_party/libadrenotools)
  add_subdirectory(${ADRENO_DIR} adrenotools)
endif()

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${ROOT}/runtime/src/*.c)

# dual-dxvk-v1: the same game code twice. libmain links DXVK 3.2.1 shared
# libraries; libmain19 links DXVK 1.9 statically (hp_wsi.cpp is its window
# layer). Only one is ever loaded into the :game process.
function(rottr_game_library name)
  add_library(${name} SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.c ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver.cpp
      ${RT_SOURCES} ${ROOT}/runtime/include/eh64.c ${ROOT}/gfx/hp_d3d11.cpp
      ${ROOT}/gfx/winfg/winfg_presenter.cpp ${ROOT}/gfx/winfg/framegen.cpp
      ${ROOT}/gfx/upscale/fsr1_constants.cpp ${ARGN})
  target_include_directories(${name} PRIVATE ${ROOT}/runtime/include ${ROOT}/runtime/src ${ROOT}/third_party/stb)
  if(W64_LAZY_JIT)
    target_compile_definitions(${name} PRIVATE W64_LAZY_JIT=1)
  endif()
  if(ADRENO_DIR)
    target_compile_definitions(${name} PRIVATE ROTTR_ADRENOTOOLS=1)
    target_link_libraries(${name} PRIVATE adrenotools)
    target_link_options(${name} PRIVATE "-Wl,--exclude-libs,libadrenotools.a:liblinkernsbypass.a")
  endif()
  target_compile_options(${name} PRIVATE $<$<COMPILE_LANGUAGE:C>:-O3 -g -fwrapv -fno-strict-aliasing -ffp-contract=off -fsigned-char -Wno-unused-function>
      $<$<COMPILE_LANGUAGE:CXX>:-O3 -std=c++17 -w>)
  target_link_libraries(${name} PRIVATE SDL3::SDL3-shared vulkan log android m)
  if(W64_LAZY_JIT)
    target_link_libraries(${name} PRIVATE "${ROTTR_JIT_LIB}" dl)
  endif()
  set_target_properties(${name} PROPERTIES LINKER_LANGUAGE CXX)
endfunction()

rottr_game_library(main ${ROOT}/gfx/dxvk_modern/hp_platform.cpp ${CMAKE_CURRENT_SOURCE_DIR}/shader_prewarm.cpp)
target_include_directories(main PRIVATE ${ROOT}/gfx/dxvk_modern
    ${DXVK32_SOURCE}/include ${DXVK32_SOURCE}/include/native
    ${DXVK32_SOURCE}/include/native/windows ${DXVK32_SOURCE}/include/native/directx)
target_compile_definitions(main PRIVATE NOMINMAX VK_USE_PLATFORM_ANDROID_KHR)
target_link_libraries(main PRIVATE dxvk_d3d11 dxvk_dxgi z)

rottr_game_library(main19)
target_compile_definitions(main19 PRIVATE ROTTR_DXVK19=1)
target_link_libraries(main19 PRIVATE hp_dxvk)
