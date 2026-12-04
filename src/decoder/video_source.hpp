// SPDX-License-Identifier: GPL-3.0-or-later
// Video demuxing/decoding abstraction for vhsfs-mount (PLANNING.md
// section 6.2, items 1 and 2). The interface keeps transport (file,
// HTTP, ...) separate from demodulation; LocalFileVideoSource is the
// v1 backend (libavformat + libavcodec), with cursor-aware GOP seeking.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace vhsfs {

// A decoded video frame as packed RGB24 (width * height * 3 bytes),
// already converted from the stream pixel format with full-range
// BT.709 coefficients (the encoder's exact inverse).
struct VideoFrame {
    std::vector<std::uint8_t> rgb24;
    int width = 0;
    int height = 0;
    int index = -1; // logical frame position in the stream
};

class IVideoSource {
  public:
    virtual ~IVideoSource() = default;

    // Total number of frames in the stream.
    virtual int frame_count() const = 0;

    // Dimensions of the (assumed constant) video stream.
    virtual void dimensions(int &width, int &height) const = 0;

    // Decode and return the frame at logical index `idx` (0-based).
    // Cursor-aware: sequential steps forward decode in order, large
    // jumps seek to the preceding keyframe first.
    virtual VideoFrame decode_frame_at(int idx) = 0;
};

// v1 backend: a local (or libavformat-reachable) media file.
//
// Cursor model: `cursor_` is the highest display index seen so far
// (-1 before the first decode). decode_frame_at(idx) either advances
// sequentially (cheap, no re-decode from a keyframe) or seeks
// backward to the keyframe at or before `idx` and advances. Only the
// target frame is converted to RGB; frames skipped while advancing
// keep the decoder warm but cost no swscale work.
class LocalFileVideoSource : public IVideoSource {
  public:
    // `forward_threshold`: a forward jump of at most this many frames
    // is served by sequential decode rather than a keyframe seek.
    explicit LocalFileVideoSource(int forward_threshold = 16);
    ~LocalFileVideoSource() override;

    LocalFileVideoSource(const LocalFileVideoSource &) = delete;
    LocalFileVideoSource &operator=(const LocalFileVideoSource &) = delete;

    // Opens the media file, locates the best video stream and primes
    // the decoder. Throws std::runtime_error on failure.
    void open(const std::string &uri);

    int frame_count() const override {
        return count_;
    }
    void dimensions(int &width, int &height) const override;
    VideoFrame decode_frame_at(int idx) override;

    // Highest display index seen so far (-1 before the first decode).
    // Exposed for cursor-affinity selection.
    int cursor() const {
        return cursor_;
    }

  private:
    // Drain the decoder until the frame at display index `idx` has
    // been received and converted to RGB (stored in last_rgb_).
    //
    // B-frame streams deliver decoded frames OUT of display order
    // (the P-frame at display 200 before the B-frames at 197..199),
    // so we must not stop at the first frame with index >= idx; we
    // keep draining until the target's pts itself appears. cursor_
    // tracks the HIGHEST display index seen so far, so a later
    // forward decode does not re-seek.
    void advance_until(int idx);
    // Seek to the keyframe at or before frame idx, flush state.
    void seek_to(int idx);
    // Convert the most recently received raw frame to RGB24.
    void convert_last();

    int forward_threshold_ = 16;
    void *fmt_ = nullptr; // AVFormatContext *
    int stream_ = -1;
    void *dec_ = nullptr; // AVCodecContext *
    void *sws_ = nullptr; // SwsContext *
    int sws_w_ = 0;
    int sws_h_ = 0;
    int sws_fmt_ = -1;
    int count_ = 0;
    int cursor_ = -1;
    int tb_num_ = 1; // stream time base
    int tb_den_ = 1;
    // Ticks of the stream time base per frame (from r_frame_rate for
    // our CFR streams); frame index -> pts = idx * ticks / ticks_den.
    int64_t ticks_num_ = 1;
    int64_t ticks_den_ = 1;
    void *raw_ = nullptr; // AVFrame * (last raw decode, owned)
    std::vector<std::uint8_t> last_rgb_;
    int last_idx_ = -1; // display index held in last_rgb_
};

// A pool of independent decoder contexts over the same media file
// (PLANNING.md section 6.2 item 2: "Decoder Cursor Pool"). Requests
// are routed to the cursor whose position is closest to the target,
// so a metadata-table lookup (late in the image) does not thrash a
// sequential file-data cursor. Thread-safe.
class VideoCursorPool : public IVideoSource {
  public:
    VideoCursorPool(const std::string &uri, int contexts,
                    int forward_threshold = 16);
    ~VideoCursorPool() override;

    int frame_count() const override {
        return count_;
    }
    void dimensions(int &width, int &height) const override;

    // Decode frame idx on the best-affinity cursor.
    VideoFrame decode_frame_at(int idx) override;

  private:
    std::string uri_;
    int count_ = 0;
    int width_ = 0;
    int height_ = 0;
    std::mutex mutex_;
    std::vector<std::unique_ptr<LocalFileVideoSource>> cursors_;
    std::vector<std::unique_ptr<std::mutex>> lock_;
};

} // namespace vhsfs
