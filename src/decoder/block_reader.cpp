// SPDX-License-Identifier: GPL-3.0-or-later
// VirtualBlockReader implementation: LRU payload cache, single-flight
// coalescing, drift-anchor recovery and opportunistic prefetch.
#include "block_reader.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <future>
#include <utility>

extern "C" {
#include <sqfs/error.h>
}

namespace vhsfs {

namespace {
// Frames scanned at the head (and, as a fallback, at the tail) for a
// valid bootstrap superblock, and the bounded drift-scan radius.
constexpr int kBootstrapScan = 16;
constexpr int kDriftRadius = 64;
// Neighbouring data frames share a drift delta (frame order is
// preserved by drops/duplicates), so anchors propagate this far.
constexpr long kAnchorSpan = 32;
} // namespace

VirtualBlockReader::VirtualBlockReader(IVideoSource &source,
                                       const Options &opt)
    : source_(source), opt_(opt) {
    const int count = source.frame_count();

    auto try_bootstrap = [this, &source](int vi) {
        VideoFrame vf;
        try {
            vf = source.decode_frame_at(vi);
        } catch (...) {
            return false;
        }
        return decode_bootstrap(vf.rgb24.data(), vf.width, vf.height,
                                &hdr_) >= 0;
    };

    bool found = false;
    for (int i = 0; i < kBootstrapScan && i < count; ++i) {
        if (try_bootstrap(i)) {
            found = true;
            break;
        }
    }
    if (!found) {
        // All leading bootstrap frames damaged: try the trailing
        // backup frame (always emitted by vhsfs-encode).
        for (int i = count - 1; i >= 0 && i >= count - kBootstrapScan;
             --i) {
            if (try_bootstrap(i)) {
                found = true;
                break;
            }
        }
    }
    if (!found)
        throw std::runtime_error(
            "vhsfs: no valid bootstrap superblock found in video");

    grid_ = FrameGrid::make(
        hdr_.encode_width, hdr_.encode_height, (int)hdr_.cell_size,
        Profile(hdr_.colour_profile), (int)hdr_.rs_parity_bytes);

    const int expected = hdr_.bootstrap_frames +
                         (int)hdr_.total_data_frames +
                         ((hdr_.flags & 0x01) ? 1 : 0);
    total_frames_ = std::max(count, expected);

    adapter_.base.base.destroy = sqfs_destroy_cb;
    adapter_.base.base.copy = nullptr;
    adapter_.base.read_at = sqfs_read_at_cb;
    adapter_.base.write_at = nullptr;
    adapter_.base.get_size = sqfs_get_size_cb;
    adapter_.base.truncate = nullptr;
    adapter_.vbr = this;
}

std::unique_ptr<VirtualBlockReader> VirtualBlockReader::create(
    IVideoSource &source, const Options &opt) {
    return std::unique_ptr<VirtualBlockReader>(
        new VirtualBlockReader(source, opt));
}

VirtualBlockReader::~VirtualBlockReader() = default;

void VirtualBlockReader::sqfs_destroy_cb(sqfs_object_t *obj) {
    (void)obj; // owned by the enclosing VirtualBlockReader
}

int VirtualBlockReader::sqfs_read_at_cb(sqfs_file_t *file, sqfs_u64 offset,
                                        void *buffer, size_t size) {
    auto *a = reinterpret_cast<SqfsAdapter *>(file);
    // libsquashfs expects 0 on success, a negative SQFS_ERROR on
    // failure (NOT the number of bytes read). Catch here: the reader
    // may throw FrameError (uncorrectable RS / drift), and this is a
    // C-ABI boundary — the exception must not cross it.
    try {
        const long n = a->vbr->read_bytes(offset, buffer, size);
        if (n < 0)
            return SQFS_ERROR_IO;
        return 0;
    } catch (const FrameError &e) {
        std::fprintf(stderr, "vhsfs: frame %d: %s (read at offset %llu)\n",
                     e.frame, e.what(), (unsigned long long)offset);
        return SQFS_ERROR_IO;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "vhsfs: read at offset %llu failed: %s\n",
                     (unsigned long long)offset, e.what());
        return SQFS_ERROR_IO;
    }
}

std::uint64_t VirtualBlockReader::sqfs_get_size_cb(
    const sqfs_file_t *file) {
    auto *a = reinterpret_cast<const SqfsAdapter *>(file);
    return a->vbr->image_size();
}

void VirtualBlockReader::cache_put(int vi, const DemodFrame &frame) {
    if (opt_.cache_bytes == 0)
        return;
    auto it = lru_idx_.find(vi);
    if (it != lru_idx_.end()) {
        cache_bytes_ -= it->second->second.payload.size();
        lru_.erase(it->second);
        lru_idx_.erase(it);
    }
    lru_.emplace_front(vi, frame);
    lru_idx_[vi] = lru_.begin();
    cache_bytes_ += lru_.front().second.payload.size();
    while (!lru_.empty() && cache_bytes_ > opt_.cache_bytes) {
        cache_bytes_ -= lru_.back().second.payload.size();
        lru_idx_.erase(lru_.back().first);
        lru_.pop_back();
    }
}

DemodFrame VirtualBlockReader::decode_video_frame(int vi) {
    if (vi < 0 || vi >= total_frames_)
        throw FrameError("frame index out of range", vi, false);
    // total_frames_ is max(stream count, expected layout); when the
    // stream is shorter (dropped frames), indices in between are not
    // decodable. Throw FrameError so the drift scan skips them like
    // any other unusable candidate.
    if (vi >= source_.frame_count())
        throw FrameError("frame index out of range", vi, false);
    VideoFrame vf = source_.decode_frame_at(vi);
    DecodedFrame df =
        decode_data_frame(grid_, vf.rgb24.data(), vf.width, vf.height);
    if (!df.valid) {
        char msg[96];
        std::snprintf(
            msg, sizeof(msg), "frame %d: %s", vi,
            df.uncorrectable ? "uncorrectable RS errors"
                             : "post-FEC CRC/magic mismatch");
        if (opt_.verbose)
            std::fprintf(stderr, "vhsfs: %s (corrected=%d)\n", msg,
                         df.corrected);
        throw FrameError(msg, vi, df.uncorrectable);
    }
    if (df.corrected > 0 && opt_.verbose)
        std::fprintf(stderr, "vhsfs: frame %d: RS corrected %d bytes\n", vi,
                     df.corrected);
    DemodFrame out;
    out.hdr = df.hdr;
    out.uncorrectable = df.uncorrectable;
    out.corrected = df.corrected;
    out.payload = std::move(df.payload);
    return out;
}

DemodFrame VirtualBlockReader::get_demod(int vi) {
    std::shared_ptr<std::promise<DemodFrame>> pr;
    std::shared_future<DemodFrame> fut;
    bool decider = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = lru_idx_.find(vi);
        if (it != lru_idx_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->second;
        }
        auto in = inflight_.find(vi);
        if (in != inflight_.end()) {
            fut = in->second.fut;
        } else {
            pr = std::make_shared<std::promise<DemodFrame>>();
            InFlight ifl;
            ifl.pr = pr;
            ifl.fut = pr->get_future().share();
            inflight_[vi] = ifl;
            fut = ifl.fut;
            decider = true;
        }
    }

    if (!decider)
        return fut.get();

    std::exception_ptr eptr;
    DemodFrame f;
    try {
        f = decode_video_frame(vi);
    } catch (...) {
        eptr = std::current_exception();
    }
    if (eptr != nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        inflight_.erase(vi);
        pr->set_exception(eptr);
        std::rethrow_exception(eptr);
    }
    // Copy for the future waiters; the frame is also copied into the
    // cache below so that the caller gets an intact payload.
    pr->set_value(f);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        inflight_.erase(vi);
        cache_put(vi, f);
    }
    prefetch_forward(vi);
    return f;
}

void VirtualBlockReader::prefetch_forward(int vi) {
    if (opt_.prefetch_frames <= 0)
        return;
    // The trailing bootstrap backup (when present) is the last video
    // frame; it must never be prefetched as a data frame. Containers
    // without exact nb_frames (e.g. MKV/WebM) estimate frame_count()
    // from duration, which can overshoot past the trailing backup and
    // stream EOF when audio is present.
    const int nominal_last =
        hdr_.bootstrap_frames + (int)hdr_.total_data_frames - 1;
    int last_data = std::min(total_frames_, source_.frame_count()) - 1;
    if (hdr_.flags & 0x01)
        last_data -= 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_data = std::min(last_data, nominal_last + max_pos_delta_);
        if (known_eof_ >= 0)
            last_data = std::min(last_data, known_eof_ - 1);
    }
    for (int j = vi + 1; j <= vi + opt_.prefetch_frames && j <= last_data;
         ++j) {
        std::shared_ptr<std::promise<DemodFrame>> pr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (lru_idx_.count(j) || inflight_.count(j))
                continue;
            pr = std::make_shared<std::promise<DemodFrame>>();
            InFlight ifl;
            ifl.pr = pr;
            ifl.fut = pr->get_future().share();
            inflight_[j] = ifl;
        }
        try {
            DemodFrame f = decode_video_frame(j);
            pr->set_value(f); // copy before the move below
            std::lock_guard<std::mutex> lock(mutex_);
            inflight_.erase(j);
            cache_put(j, f);
        } catch (const std::exception &e) {
            // Log it: a swallowed decode failure here used to mask a
            // wedged cursor (and the pool is shared with the request
            // path).
            std::fprintf(stderr,
                         "vhsfs: prefetch frame %d failed: %s\n", j, e.what());
            const bool is_eof =
                dynamic_cast<const FrameError *>(&e) == nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                inflight_.erase(j);
                if (is_eof && (known_eof_ < 0 || j < known_eof_))
                    known_eof_ = j;
                pr->set_exception(std::current_exception());
            }
            if (is_eof)
                break;
        }
    }
}

int VirtualBlockReader::scan_for_data_frame(size_t d, size_t expected,
                                            int hint) {
    (void)d; // anchors are written by the caller
    const int lo = hdr_.bootstrap_frames;
    // Duplicated frames push the real data frames *past* the nominal
    // tail, so bound the scan by the actual video length, not by
    // bootstrap + total_data_frames.
    const int hi = total_frames_ - 1;
    for (int r = 1; r <= kDriftRadius; ++r) {
        for (int s : {hint - r, hint + r}) {
            if (s < lo || s > hi)
                continue;
            DemodFrame f;
            try {
                f = get_demod(s);
            } catch (std::exception &) {
                continue; // corrupt or past-EOF candidate
            }
            if (f.hdr.data_offset == expected)
                return s;
        }
    }
    return -1;
}

DemodFrame VirtualBlockReader::payload_for_data_frame(size_t d) {
    const size_t mp = grid_.max_payload;
    const size_t expected = d * mp;
    const int nominal = hdr_.bootstrap_frames + (int)d;

    int delta = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto a = anchor_delta_.find(d);
        if (a != anchor_delta_.end())
            delta = a->second;
    }

    int vi = nominal + delta;
    for (int attempt = 0; attempt < 3; ++attempt) {
        DemodFrame f;
        bool got = false;
        try {
            f = get_demod(vi);
            got = true;
        } catch (const FrameError &) {
            // The nominal position is not decodable as data (bootstrap
            // region under a duplicated stream, damaged frame). The
            // drift scan below is exactly the fallback for that: the
            // target chunk must live somewhere else.
        }
        if (got && f.hdr.data_offset == expected) {
            if (delta != 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (delta > max_pos_delta_)
                    max_pos_delta_ = delta;
                for (long k = -kAnchorSpan; k <= kAnchorSpan; ++k)
                    anchor_delta_[(size_t)(d + k)] = delta;
            }
            return f;
        }
        const int found = scan_for_data_frame(d, expected, vi);
        if (found < 0)
            throw FrameError("frame drift unrecoverable", vi, false);
        delta = found - nominal;
        if (delta > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (delta > max_pos_delta_)
                max_pos_delta_ = delta;
        }
        vi = found;
    }
    throw FrameError("frame drift unrecoverable", vi, false);
}

long VirtualBlockReader::read_bytes(std::uint64_t off, void *buf,
                                    size_t size) {
    const std::uint64_t size_ = image_size();
    if (off >= size_)
        return 0;
    size = std::min(size, (size_t)(size_ - off));
    const size_t mp = grid_.max_payload;
    auto *p = (std::uint8_t *)buf;
    std::uint64_t cur = off;
    size_t done = 0;
    while (done < size) {
        const size_t d = (size_t)(cur / mp);
        const size_t in_frame = (size_t)(cur % mp);
        DemodFrame f = payload_for_data_frame(d);
        if (in_frame >= f.payload.size()) {
            // Tail padding is only legal in the final, shorter
            // frame; anywhere else it means a corrupted/empty
            // payload and must fail loudly.
            if (f.payload.empty() ||
                d != (size_t)hdr_.total_data_frames - 1)
                return -1;
            const size_t want =
                std::min(size - done, mp - in_frame);
            std::memset(p + done, 0, want);
            done += want;
            cur += want;
            continue;
        }
        const size_t want =
            std::min(size - done,
                     std::min(mp - in_frame, f.payload.size() - in_frame));
        std::memcpy(p + done, f.payload.data() + in_frame, want);
        done += want;
        cur += want;
    }
    return (long)done;
}

} // namespace vhsfs
