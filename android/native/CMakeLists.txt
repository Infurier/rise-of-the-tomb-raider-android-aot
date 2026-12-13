cmake_minimum_required(VERSION 3.22)
project(rottrrecomp C CXX)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
option(W64_LAZY_JIT "Clean-room on-device Cranelift ARM64 JIT (zero lifted game code)" ON)
set(DXVK_SOURCE "${ROOT}/build/dxvk-src" CACHE PATH "DXVK prepared by gfx/dxvk/prepare.py + shaders.py")
set(ROTTR_JIT_LIB "${ROOT}/jit/target/aarch64-linux-android/release/librottrjit.a" CACHE FILEPATH "Cranelift ARM64 static library for Lazy JIT")

# Ensure every shared library (SDL3, libmain, adrenotools hooks) is 16-KiB ELF page aligned for Android 15+.
add_link_options("-Wl,-z,max-page-size=16384")

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${ROOT}/third_party/SDL3-3.2.12 sdl3)

add_subdirectory(${ROOT}/gfx/dxvk dxvk)

# ZeroFG frame generation (Apache-2.0, fetched by tools/fetch_deps.sh into
# third_party/ZeroFG, never committed). Presenter hook: gfx/dxvk/zerofg_presenter.cpp.
if(EXISTS ${ROOT}/third_party/ZeroFG/CMakeLists.txt)
  set(ZEROFG_PREBUILT_SHADERS ON CACHE STRING "" FORCE)
  set(ZEROFG_VULKAN_HEADERS_DIR "${ROOT}/third_party/Vulkan-Headers/include" CACHE PATH "" FORCE)
  add_subdirectory(${ROOT}/third_party/ZeroFG zerofg)
  target_link_libraries(hp_dxvk PUBLIC zerofg::zerofg)
  # DXVK's bundled Vulkan headers predate 1.3 (no VkPhysicalDeviceVulkan13Features /
  # VkFormatFeatureFlags2, which ZeroFG needs); fetched 1.3 headers first.
  target_include_directories(hp_dxvk BEFORE PRIVATE "${ROOT}/third_party/Vulkan-Headers/include")
  target_compile_features(hp_dxvk PRIVATE cxx_std_20)
endif()

set(ADRENO_DIR "")
if(EXISTS ${ROOT}/third_party/libadrenotools/CMakeLists.txt)
  set(ADRENO_DIR ${ROOT}/third_party/libadrenotools)
  add_subdirectory(${ADRENO_DIR} adrenotools)
endif()

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${ROOT}/runtime/src/*.c)
add_library(main SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.c ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver.cpp
    ${RT_SOURCES} ${ROOT}/runtime/include/eh64.c ${ROOT}/gfx/hp_d3d11.cpp)
target_include_directories(main PRIVATE ${ROOT}/runtime/include ${ROOT}/runtime/src ${ROOT}/third_party/stb)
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
target_link_libraries(main PRIVATE SDL3::SDL3-shared hp_dxvk vulkan log android m)
if(W64_LAZY_JIT)
  target_link_libraries(main PRIVATE "${ROTTR_JIT_LIB}" dl)
endif()
set_target_properties(main PROPERTIES LINKER_LANGUAGE CXX)
