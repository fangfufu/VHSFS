// SPDX-License-Identifier: GPL-3.0-or-later
// VirtualBlockReader: presents the SquashFS image embedded in a video
// as a random-access byte source (PLANNING.md section 6.2, items 3 and
// 4). It implements the libsquashfs sqfs_file_t interface so the
// reference readers (superblock, inodes, directories, data blocks)
// run unmodified on top of demodulated video frames.
//
//  - Thread-safe LRU cache of decoded frame payloads (byte budget).
//  - Single-flight coalescing: concurrent requests for the same
//    uncached frame wait on one decode.
//  - Drift resilience: each data frame is self-describing
//    (DataFrameHeader.data_offset); if a host dropped or duplicated
//    frames, sparse (data-frame -> video-frame delta) anchors are
//    learned and propagated to nearby frames.
//  - Opportunistic forward prefetch after a decode.
#pragma once

#include <cstddef>
#include <cstdint>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
#include <sqfs/io.h>
}

#include "video_source.hpp"
#include "vhsfs/frame_codec.hpp"

namespace vhsfs {

// Thrown when a frame cannot be demodulated (uncorrectable RS
// failure or post-FEC CRC mismatch); surfaced to FUSE as -EIO.
struct FrameError : public std::runtime_error {
    int frame;
    bool uncorrectable;
    FrameError(const std::string &what, int frame, bool uncorrectable)
        : std::runtime_error(what), frame(frame),
          uncorrectable(uncorrectable) {}
};

// One demodulated data frame: header + repaired payload.
struct DemodFrame {
    DataFrameHeader hdr;
    bool uncorrectable = false;
    int corrected = 0;
    std::vector<std::uint8_t> payload;
};

class VirtualBlockReader {
  public:
    struct Options {
        size_t cache_bytes = 128u << 20; // --cache-size MiB
        int prefetch_frames = 8; // --prefetch
        bool verbose = false; // -d
    };

    // Scans the leading bootstrap frames (falling back to the
    // trailing backup frame), validates the SuperblockHeader via
    // RS(64, 32) + CRC and derives the frame grid. Throws
    // std::runtime_error if no valid bootstrap is found.
    static std::unique_ptr<VirtualBlockReader> create(
        IVideoSource &source, const Options &opt);

    ~VirtualBlockReader();

    VirtualBlockReader(const VirtualBlockReader &) = delete;
    VirtualBlockReader &operator=(const VirtualBlockReader &) = delete;

    // libsquashfs adapter; valid for the lifetime of this object.
    sqfs_file_t *file() {
        return &adapter_.base;
    }

    std::uint64_t image_size() const {
        return hdr_.squashfs_size;
    }
    const SuperblockHeader &header() const {
        return hdr_;
    }
    const FrameGrid &grid() const {
        return grid_;
    }
    // Logical frame count of the stream (bootstrap + data + any
    // trailing backup frame).
    int total_frames() const {
        return total_frames_;
    }

    // Raw byte read of [off, off+size), clamped at image_size.
    // Returns the number of bytes read, or -SQFS_ERROR_IO on
    // uncorrectable/corrupt frames.
    long read_bytes(std::uint64_t off, void *buf, size_t size);

  private:
    struct SqfsAdapter {
        sqfs_file_t base;
        VirtualBlockReader *vbr;
    };

    explicit VirtualBlockReader(IVideoSource &source, const Options &opt);

    // Demodulate (and cache) video frame vi. Coalesces concurrent
    // callers onto a single decode.
    DemodFrame get_demod(int vi);
    // Decode video frame vi and demodulate it (cache miss path).
    DemodFrame decode_video_frame(int vi);
    void prefetch_forward(int vi);
    void cache_put(int vi, const DemodFrame &frame);
    // Resolve the payload for data frame d, learning drift anchors.
    DemodFrame payload_for_data_frame(size_t d);
    // Bounded scan around `hint` for the frame carrying `expected`.
    int scan_for_data_frame(size_t d, size_t expected, int hint);

    static int sqfs_read_at_cb(sqfs_file_t *file, sqfs_u64 offset,
                               void *buffer, size_t size);
    static std::uint64_t sqfs_get_size_cb(const sqfs_file_t *file);
    static void sqfs_destroy_cb(sqfs_object_t *obj);

    IVideoSource &source_;
    Options opt_;
    SuperblockHeader hdr_;
    FrameGrid grid_;
    int total_frames_ = 0;
    SqfsAdapter adapter_;

    std::mutex mutex_; // guards the cache, inflight_ and anchors
    std::list<std::pair<int, DemodFrame>> lru_; // front = newest
    std::unordered_map<int,
                       std::list<std::pair<int, DemodFrame>>::iterator>
        lru_idx_;
    size_t cache_bytes_ = 0;

    struct InFlight {
        std::shared_ptr<std::promise<DemodFrame>> pr;
        std::shared_future<DemodFrame> fut;
    };
    std::unordered_map<int, InFlight> inflight_;

    // data-frame index -> (video index - nominal video index); only
    // non-zero deltas are stored.
    std::unordered_map<size_t, int> anchor_delta_;
    int max_pos_delta_ = 0;
    int known_eof_ = -1;
};

} // namespace vhsfs
