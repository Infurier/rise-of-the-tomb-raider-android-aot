cmake_minimum_required(VERSION 3.22)
project(rottrrecomp C CXX)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
option(W64_LAZY_JIT "Clean-room on-device Cranelift ARM64 JIT (zero lifted game code)" ON)
set(DXVK_SOURCE "${ROOT}/third_party/dxvk-3.2.1" CACHE PATH "Pinned DXVK 3.2.1 (tools/fetch_deps.sh)")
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


set(ADRENO_DIR "")
if(EXISTS ${ROOT}/third_party/libadrenotools/CMakeLists.txt)
  set(ADRENO_DIR ${ROOT}/third_party/libadrenotools)
  add_subdirectory(${ADRENO_DIR} adrenotools)
endif()

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${ROOT}/runtime/src/*.c)
add_library(main SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.c ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver.cpp
    ${RT_SOURCES} ${ROOT}/runtime/include/eh64.c ${ROOT}/gfx/hp_d3d11.cpp
    ${ROOT}/gfx/dxvk_modern/hp_platform.cpp)
target_include_directories(main PRIVATE ${ROOT}/runtime/include ${ROOT}/runtime/src ${ROOT}/third_party/stb
    ${ROOT}/gfx/dxvk_modern
    ${DXVK_SOURCE}/include ${DXVK_SOURCE}/include/native
    ${DXVK_SOURCE}/include/native/windows ${DXVK_SOURCE}/include/native/directx)
target_compile_definitions(main PRIVATE NOMINMAX VK_USE_PLATFORM_ANDROID_KHR)
if(W64_LAZY_JIT)
  target_compile_definitions(main PRIVATE W64_LAZY_JIT=1)
endif()
if(ADRENO_DIR)
  target_compile_definitions(main PRIVATE ROTTR_ADRENOTOOLS=1)
  target_link_libraries(main PRIVATE adrenotools)
  target_link_options(main PRIVATE "-Wl,--exclude-libs,libadrenotools.a:liblinkernsbypass.a")
endif()
target_compile_options(main PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -g -fwrapv -fno-strict-aliasing -ffp-contract=off -fsigned-char -Wno-unused-function>
    $<$<COMPILE_LANGUAGE:CXX>:-O2 -std=c++17 -w>)
target_link_libraries(main PRIVATE SDL3::SDL3-shared dxvk_d3d11 dxvk_dxgi vulkan log android m)
if(W64_LAZY_JIT)
  target_link_libraries(main PRIVATE "${ROTTR_JIT_LIB}" dl)
endif()
set_target_properties(main PROPERTIES LINKER_LANGUAGE CXX)
