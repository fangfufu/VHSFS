# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.16)
project(vhsfs LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBSQUASHFS REQUIRED IMPORTED_TARGET libsquashfs1)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)

find_path(AVUTIL_INCLUDE_DIR libavutil/version.h REQUIRED)
find_path(AVFORMAT_INCLUDE_DIR libavformat/avformat.h REQUIRED)
find_path(AVCODEC_INCLUDE_DIR libavcodec/avcodec.h REQUIRED)
find_path(SWSCALE_INCLUDE_DIR libswscale/swscale.h REQUIRED)
find_library(AVUTIL_LIBRARY avutil REQUIRED)
find_library(AVFORMAT_LIBRARY avformat REQUIRED)
find_library(AVCODEC_LIBRARY avcodec REQUIRED)
find_library(SWSCALE_LIBRARY swscale REQUIRED)

# Core frame codec, RS FEC and SquashFS image builder.
add_library(vhsfs_core STATIC
  src/common/format.cpp
  src/common/reed_solomon.cpp
  src/common/modulation.cpp
  src/common/frame_codec.cpp
  src/common/squashfs_build.cpp
)
target_include_directories(vhsfs_core PUBLIC
  include
  ${AVUTIL_INCLUDE_DIR}
  ${AVFORMAT_INCLUDE_DIR}
  ${AVCODEC_INCLUDE_DIR}
  ${SWSCALE_INCLUDE_DIR}
)
target_link_libraries(vhsfs_core PUBLIC
  PkgConfig::LIBSQUASHFS
  PkgConfig::ZLIB
  ${AVUTIL_LIBRARY}
)

# Encoder: directory -> SquashFS -> video.
add_executable(vhsfs-encode
  src/encoder/main_encode.cpp
  src/encoder/video_sink.cpp
)
target_link_libraries(vhsfs-encode PRIVATE vhsfs_core
  ${AVFORMAT_LIBRARY} ${AVCODEC_LIBRARY} ${SWSCALE_LIBRARY}
)

# Decoder core (no FUSE): video source + virtual block reader.
add_library(vhsfs_decoder STATIC
  src/decoder/video_source.cpp
  src/decoder/block_reader.cpp
)
target_include_directories(vhsfs_decoder PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/decoder)
target_link_libraries(vhsfs_decoder PUBLIC vhsfs_core
  ${AVFORMAT_LIBRARY} ${AVCODEC_LIBRARY} ${SWSCALE_LIBRARY}
)

# Decoder / FUSE mount.
add_executable(vhsfs-mount
  src/decoder/main_mount.cpp
  src/decoder/squashfs_fuse.cpp
)
target_link_libraries(vhsfs-mount PRIVATE vhsfs_decoder PkgConfig::FUSE3)

enable_testing()
add_executable(test_modulation tests/test_modulation.cpp)
target_link_libraries(test_modulation PRIVATE vhsfs_core)
add_executable(test_rs_interleave tests/test_rs_interleave.cpp)
target_link_libraries(test_rs_interleave PRIVATE vhsfs_core)
add_executable(test_frame_codec tests/test_frame_codec.cpp)
target_link_libraries(test_frame_codec PRIVATE vhsfs_core)
# Self-contained video round trip: builds a fixture tree into a
# SquashFS image, renders it to a real mp4 (VideoSink), then exercises
# the decoder stack (cursor pool seeks, bootstrap, data frames,
# VirtualBlockReader random access) against the in-memory image.
add_executable(test_video_reader tests/test_video_reader.cpp
  src/encoder/video_sink.cpp)
target_include_directories(test_video_reader PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/encoder)
target_link_libraries(test_video_reader PRIVATE vhsfs_decoder)

add_test(NAME modulation COMMAND test_modulation)
add_test(NAME rs_interleave COMMAND test_rs_interleave)
add_test(NAME frame_codec COMMAND test_frame_codec)
add_test(NAME video_reader COMMAND test_video_reader)

# Hostile-transcode torture suite (M4): clean encode -> hostile ffmpeg
# re-encodes -> FUSE mount -> byte-exact compare. Slow (several minutes:
# full VP9/SVT-AV1 re-encodes at 1080p) and needs a user allowed to
# FUSE-mount; skip the fast suite with:  ctest -LE e2e
add_test(NAME e2e_transcode
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_e2e_transcode.sh
                 ${CMAKE_BINARY_DIR})
set_tests_properties(e2e_transcode PROPERTIES
  LABELS "e2e"
  SKIP_RETURN_CODE 2
  TIMEOUT 3600)
