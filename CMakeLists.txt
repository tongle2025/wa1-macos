cmake_minimum_required(VERSION 3.20)
project(wa1_macos LANGUAGES C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libswscale libavutil)
pkg_check_modules(OPUS REQUIRED opus)

set(WR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tools/winrecomp")
set(GEN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/generated/wa1-recomp")

# Portable x87 SoftFloat3e transcendental library
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/x87_math/library.cmake")

# WinRecomp runtime library
add_library(wr_runtime STATIC
    ${WR_ROOT}/src/pe.cpp
    ${WR_ROOT}/src/resources.cpp
    ${WR_ROOT}/src/runtime/native_memory.cpp
    ${WR_ROOT}/src/runtime/process.cpp
    ${WR_ROOT}/src/runtime/win32.cpp
    ${WR_ROOT}/src/runtime/gui.cpp
    ${WR_ROOT}/src/runtime/directdraw.cpp
    src/fp/extended80.cpp
)
target_include_directories(wr_runtime PUBLIC
    ${WR_ROOT}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/x87_math
)
target_link_libraries(wr_runtime PUBLIC wa2_x87_transcend)
target_compile_options(wr_runtime PRIVATE -O3 -mcpu=native -flto=thin)

# Lifted WA1 code pages (275 generated C++20 files)
file(GLOB WA1_CODE_PAGES CONFIGURE_DEPENDS "${GEN_ROOT}/code_page_*.cpp")
add_library(wa1_lifted STATIC
    ${GEN_ROOT}/dispatch.cpp
    ${GEN_ROOT}/fp_thunks.cpp
    ${WA1_CODE_PAGES}
)
target_include_directories(wa1_lifted PRIVATE
    ${WR_ROOT}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
# Use -O3 + native ARM64 + ThinLTO + skip static .text SMC check for locked 60 FPS execution
target_compile_options(wa1_lifted PRIVATE -O3 -mcpu=native -flto=thin -DWA1_SKIP_CODE_CHECK -Wno-unused-variable -Wno-unused-parameter)

# Native ARM64 WA1 host executable
add_executable(wa1_macos
    src/main.cpp
    src/wa1_host.cpp
    src/wa1_macos_window.mm
    src/wa1_shims.cpp
    src/wa1_scheduler.cpp
    src/wa1_fs.cpp
    src/wa1_d3d11.cpp
    src/wa1_audio.cpp
    src/wa1_ffmpeg.cpp
)
set_source_files_properties(src/wa1_macos_window.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
target_compile_options(wa1_macos PRIVATE -O3 -mcpu=native -flto=thin -DWA1_SKIP_CODE_CHECK)
target_link_options(wa1_macos PRIVATE -flto=thin "-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto_cache")
target_include_directories(wa1_macos PRIVATE ${SDL2_INCLUDE_DIRS} ${FFMPEG_INCLUDE_DIRS} ${OPUS_INCLUDE_DIRS})
target_link_directories(wa1_macos PRIVATE ${SDL2_LIBRARY_DIRS} ${FFMPEG_LIBRARY_DIRS} ${OPUS_LIBRARY_DIRS})
target_link_libraries(wa1_macos PRIVATE
    wa1_lifted
    wr_runtime
    ${SDL2_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    ${OPUS_LIBRARIES}
    "-framework OpenGL"
    "-framework Cocoa"
)
