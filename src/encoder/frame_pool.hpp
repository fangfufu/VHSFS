// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded, in-order frame pre-render pool: `workers` threads render
// frame indices into a ring of `capacity` slots; the consumer pulls
// frames strictly in order via next_frame. The ring bounds memory to
// capacity * frame_bytes.
//
// A worker may only *take* index i once the slot i % capacity has
// had its previous occupant (index i - capacity) consumed by the
// consumer. That invariant makes per-slot hand-off race-free: no
// writer can ever overwrite a frame the consumer has not pulled.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace vhsfs {

class FrameWorkerPool {
  public:
    FrameWorkerPool(size_t workers, size_t capacity,
                    std::uint64_t frame_bytes,
                    std::function<void(std::uint64_t, std::uint8_t *)>
                        render)
        : workers_(workers == 0 ? 1 : workers),
          capacity_(capacity == 0 ? 1 : capacity),
          frame_bytes_(frame_bytes),
          render_(std::move(render)),
          slots_(capacity_) {
        for (auto &s : slots_)
            s.data.resize(frame_bytes, 0);
    }

    ~FrameWorkerPool() {
        if (!threads_.empty()) {
            // Consumer went away early (e.g. an exception); let the
            // workers finish and join so destruction is safe. The
            // caller will report the underlying failure.
            stop();
        }
    }

    // Ask the workers to exit as soon as convenient. Workers that
    // already hold an index finish that frame and then exit.
    void stop() {
        {
            std::lock_guard<std::mutex> lk(gate_mu_);
            stopping_ = true;
        }
        gate_cv_.notify_all();
        for (auto &th : threads_)
            th.join();
        threads_.clear();
    }

    // Launch the renderers; returns immediately.
    void start(std::uint64_t total) {
        if (!threads_.empty())
            throw std::runtime_error("start() called twice");
        total_ = total;
        for (size_t t = 0; t < workers_; ++t)
            threads_.emplace_back([this] { worker(); });
    }

    // Copy frame `i` (already rendered) into `out`. Blocks until the
    // frame has been rendered.
    void next_frame(std::uint64_t i, std::uint8_t *out) {
        const size_t si = static_cast<size_t>(i % capacity_);
        {
            std::unique_lock<std::mutex> lk(slots_[si].mu);
            slots_[si].cv.wait(lk, [this, si, i] {
                return slots_[si].has_rendered &&
                       slots_[si].rendered_seq == i;
            });
            std::memcpy(out, slots_[si].data.data(), frame_bytes_);
        }
        // Release the slot for the frame capacity ahead and let any
        // gate-waiting worker proceed.
        {
            std::lock_guard<std::mutex> lk(gate_mu_);
            consumed_ = i + 1;
        }
        gate_cv_.notify_all();
    }

    // Block until every frame has been rendered (call after pulling
    // the last frame, so workers can exit).
    void wait() {
        for (auto &th : threads_)
            th.join();
        threads_.clear();
    }

  private:
    struct Slot {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<std::uint8_t> data;
        bool has_rendered = false;
        std::uint64_t rendered_seq = 0;
    };

    void worker() {
        for (;;) {
            std::uint64_t i;
            {
                std::unique_lock<std::mutex> lk(gate_mu_);
                // Free to take i only if its slot's previous occupant
                // (i - capacity, when i >= capacity) is already
                // consumed; on the first lap there is no occupant.
                gate_cv_.wait(lk, [this] {
                    return next_ >= total_ || stopping_ ||
                           next_ < capacity_ ||
                           next_ - capacity_ < consumed_;
                });
                if (next_ >= total_ || stopping_)
                    return;
                i = next_++;
            }
            const size_t si = static_cast<size_t>(i % capacity_);
            render_(i, slots_[si].data.data());
            {
                std::lock_guard<std::mutex> lk(slots_[si].mu);
                slots_[si].rendered_seq = i;
                slots_[si].has_rendered = true;
            }
            slots_[si].cv.notify_all();
        }
    }

    const size_t workers_;
    const size_t capacity_;
    const std::uint64_t frame_bytes_;
    std::function<void(std::uint64_t, std::uint8_t *)> render_;
    std::vector<Slot> slots_;
    std::vector<std::thread> threads_;
    std::mutex gate_mu_;
    std::condition_variable gate_cv_;
    std::uint64_t next_ = 0; // guarded by gate_mu_
    std::uint64_t consumed_ = 0; // guarded by gate_mu_
    std::atomic<bool> stopping_{false};
    std::uint64_t total_ = 0;
};

} // namespace vhsfs
