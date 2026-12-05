// SPDX-License-Identifier: GPL-3.0-or-later
// Constant-framerate YUV420P video muxer on top of libavformat /
// libavcodec. Frames are supplied as packed RGB24 canvases and
// rendered into YUV420P with the exact full-range BT.709 transform
// before encoding (see rgb24_to_yuv420p below).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vhsfs {

// Render a packed RGB24 canvas (width*height pixels) into YUV420P
// planes. Uses the exact full-range BT.709 coefficients and 2x2
// chroma subsampling that takes the top-left sample, so solid
// colour runs (the VHSFS cells) survive losslessly. `y` needs
// width*height bytes; `u` and `v` each need (width/2)*(height/2).
void rgb24_to_yuv420p(const std::uint8_t *rgb, int width, int height,
                      std::uint8_t *y, std::uint8_t *u, std::uint8_t *v);

struct VideoSinkOptions {
    int width = 3840;
    int height = 2160;
    int fps = 60;
    std::string codec = "libx264";
    std::string preset = "superfast"; // libx264 only
    double crf = 18.0; // libx264 only
    int gop = 15; // keyframe interval; 1 = all intra
    int threads = 0; // 0: codec default
    bool faststart = true; // mp4/mov: index at the front
};

// A video file being written. One instance per output file.
class VideoSink {
  public:
    VideoSink();
    ~VideoSink();
    VideoSink(const VideoSink &) = delete;
    VideoSink &operator=(const VideoSink &) = delete;

    void open(const std::string &path, const VideoSinkOptions &opts);
    // Append the next frame (packed RGB24, width*height pixels).
    void write_rgb_frame(const std::uint8_t *rgb);
    void close();
    std::uint64_t frames_written() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vhsfs
