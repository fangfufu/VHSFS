// SPDX-License-Identifier: GPL-3.0-or-later
// Local media backend for vhsfs-mount: libavformat demuxing with
// cursor-aware GOP seeking, and a pool of independent cursors.
#include "video_source.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace vhsfs {

namespace {

[[noreturn]] void fail(const char *what, int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof(buf));
    throw std::runtime_error(std::string(what) + ": " + buf);
}

// The encoder writes CFR frames whose pts is the frame index scaled
// to the stream time base (e.g. 256 ticks per frame at 60 fps in a
// 1/15360 base). ticks_num_/ticks_den_ give that scale, derived from
// r_frame_rate at open time.
int64_t frame_ts(int idx, int64_t ticks_num, int64_t ticks_den) {
    return (int64_t)idx * ticks_num / ticks_den;
}

} // namespace

LocalFileVideoSource::LocalFileVideoSource(int forward_threshold)
    : forward_threshold_(forward_threshold) {
    raw_ = av_frame_alloc();
}

LocalFileVideoSource::~LocalFileVideoSource() {
    if (sws_)
        sws_freeContext((SwsContext *)sws_);
    if (raw_)
        av_frame_free((AVFrame **)&raw_);
    if (dec_)
        avcodec_free_context((AVCodecContext **)&dec_);
    if (fmt_)
        avformat_close_input((AVFormatContext **)&fmt_);
}

void LocalFileVideoSource::open(const std::string &uri) {
    AVFormatContext *ictx = nullptr;
    const int r = avformat_open_input(&ictx, uri.c_str(), nullptr, nullptr);
    if (r < 0)
        fail("avformat_open_input", r);
    fmt_ = ictx;

    const int ri = avformat_find_stream_info(ictx, nullptr);
    if (ri < 0)
        fail("avformat_find_stream_info", ri);

    const AVCodec *dec = nullptr;
    const int si = av_find_best_stream(ictx, AVMEDIA_TYPE_VIDEO, -1, -1,
                                       &dec, 0);
    if (si < 0)
        fail("no video stream found", si);
    if (dec == nullptr)
        throw std::runtime_error("no decoder for video stream");
    stream_ = si;

    AVCodecContext *dctx = avcodec_alloc_context3(dec);
    const int cp = avcodec_parameters_to_context(dctx, ictx->streams[si]->codecpar);
    if (cp < 0)
        fail("avcodec_parameters_to_context", cp);
    const int co = avcodec_open2(dctx, dec, nullptr);
    if (co < 0)
        fail("avcodec_open2", co);
    dec_ = dctx;

    const AVStream *st = ictx->streams[si];
    tb_num_ = (int)st->time_base.num;
    tb_den_ = (int)st->time_base.den;
    AVRational fps = st->r_frame_rate;
    if (fps.num <= 0)
        fps = st->avg_frame_rate;
    if (fps.num > 0) {
        // Ticks of the stream time base per frame: one frame lasts
        // fps.den/fps.num seconds, i.e.
        //   tb.den * fps.den / (tb.num * fps.num) ticks.
        ticks_num_ = (int64_t)st->time_base.den * fps.den;
        ticks_den_ = (int64_t)st->time_base.num * fps.num;
    } else {
        ticks_num_ = 1; // last resort: 1 tick per frame
        ticks_den_ = 1;
    }
    int64_t n = (int64_t)st->nb_frames;
    if (n <= 0 && st->duration > 0) {
        // Stream duration is in time-base ticks.
        n = ((int64_t)st->duration * ticks_den_ + ticks_num_ / 2) /
            ticks_num_;
    }
    if (n <= 0 && ictx->duration > 0) {
        // Container duration (AV_TIME_BASE, i.e. microseconds); needed
        // for containers that store duration only at format level
        // (e.g. webm: nb_frames and stream duration both unknown).
        const int64_t ticks =
            ictx->duration * (int64_t)st->time_base.den /
            ((int64_t)st->time_base.num * 1000000LL);
        n = (ticks * ticks_den_ + ticks_num_ / 2) / ticks_num_;
    }
    count_ = (int)(n > 0 ? n : 0);
}

void LocalFileVideoSource::dimensions(int &width, int &height) const {
    const AVStream *st = ((AVFormatContext *)fmt_)->streams[stream_];
    width = st->codecpar->width;
    height = st->codecpar->height;
}

void LocalFileVideoSource::seek_to(int idx) {
    int r = av_seek_frame((AVFormatContext *)fmt_, stream_,
                          frame_ts(idx, ticks_num_, ticks_den_),
                          AVSEEK_FLAG_BACKWARD);
    if (r < 0)
        fail("av_seek_frame", r);
    avformat_flush((AVFormatContext *)fmt_);
    avcodec_flush_buffers((AVCodecContext *)dec_);
    cursor_ = -1;
}

void LocalFileVideoSource::convert_last() {
    const AVFrame *fr = (const AVFrame *)raw_;
    if (fr->format != sws_fmt_ || fr->width != sws_w_ ||
        fr->height != sws_h_) {
        if (sws_)
            sws_freeContext((SwsContext *)sws_);
        SwsContext *sws = sws_getContext(
            fr->width, fr->height, (AVPixelFormat)fr->format, fr->width,
            fr->height, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr,
            nullptr);
        if (sws == nullptr)
            throw std::runtime_error("sws_getContext failed");
        const int *tab = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(sws, tab, 1, tab, 1, 0, 1 << 16, 1 << 16);
        sws_ = sws;
        sws_w_ = fr->width;
        sws_h_ = fr->height;
        sws_fmt_ = fr->format;
    }
    // Make sure the destination buffer is big enough; the size is
    // only set together with the sws context, but the context may
    // already exist from an earlier (possibly cleared) frame.
    const size_t need = (size_t)fr->width * fr->height * 3;
    if (last_rgb_.size() != need)
        last_rgb_.resize(need);
    const uint8_t *srcs[4] = {fr->data[0], fr->data[1], fr->data[2],
                              fr->data[3]};
    const int ss[4] = {fr->linesize[0], fr->linesize[1], fr->linesize[2],
                       fr->linesize[3]};
    uint8_t *dsts[4] = {last_rgb_.data(), nullptr, nullptr, nullptr};
    const int ds[4] = {sws_w_ * 3, 0, 0, 0};
    sws_scale((SwsContext *)sws_, srcs, ss, 0, fr->height, dsts, ds);
}

void LocalFileVideoSource::advance_until(int idx) {
    AVPacket *pkt = av_packet_alloc();
    if (pkt == nullptr)
        throw std::runtime_error("av_packet_alloc failed");
    bool stream_eof = false; // av_read_frame exhausted
    for (;;) {
        // Drain every frame the decoder currently has, looking for
        // the target by pts (display index).
        bool found = false;
        bool dec_eof = false;
        for (;;) {
            const int rr =
                avcodec_receive_frame((AVCodecContext *)dec_,
                                      (AVFrame *)raw_);
            if (rr == AVERROR_EOF) {
                dec_eof = true;
                break;
            }
            if (rr == AVERROR(EAGAIN))
                break;
            if (rr < 0)
                fail("avcodec_receive_frame", rr);
            const int64_t pts = ((const AVFrame *)raw_)->pts;
            // Convert pts (stream time-base ticks) back to the
            // logical frame index.
            const int fi =
                (int)((pts * ticks_den_ + ticks_num_ / 2) / ticks_num_);
            if (fi > cursor_)
                cursor_ = fi;
            if (fi == idx) {
                convert_last();
                last_idx_ = idx;
                found = true;
                break;
            }
        }
        if (found)
            break;
        if (dec_eof)
            fail("stream ended before target frame", AVERROR_EOF);
        if (!stream_eof) {
            const int r = av_read_frame((AVFormatContext *)fmt_, pkt);
            if (r < 0) {
                // Packet stream exhausted. The decoder's reordering
                // buffer may still hold the tail frames: with
                // B-frames the last display-order frames are only
                // emitted after a flush packet, so drain it before
                // giving up.
                stream_eof = true;
                if (avcodec_send_packet((AVCodecContext *)dec_, nullptr) < 0)
                    fail("avcodec_send_packet (flush)", r);
                continue;
            }
            if (pkt->stream_index == stream_) {
                const int sp = avcodec_send_packet((AVCodecContext *)dec_, pkt);
                if (sp < 0)
                    fail("avcodec_send_packet", sp);
            }
            av_packet_unref(pkt);
            continue;
        }
        // Stream exhausted and flushed, the drain returned EAGAIN:
        // cannot happen (after a flush packet the decoder must drain
        // to EOF). Fail loudly instead of spinning.
        fail("stream ended before target frame", AVERROR_EOF);
    }
    av_packet_free(&pkt);
}

VideoFrame LocalFileVideoSource::decode_frame_at(int idx) {
    if (idx < 0 || idx >= count_)
        throw std::runtime_error("frame index out of range");
    if (idx == last_idx_ && !last_rgb_.empty()) {
        // Target is already converted in memory; serve from there.
        return VideoFrame{last_rgb_, sws_w_, sws_h_, idx};
    }
    if (idx < cursor_) {
        // Stepping backward: re-seek.
        seek_to(idx);
    } else if (idx - cursor_ > forward_threshold_) {
        // Large forward jump: keyframe seek beats N sequential frames.
        seek_to(idx);
    }
    advance_until(idx);
    int w = 0, h = 0;
    dimensions(w, h);
    return VideoFrame{last_rgb_, w, h, idx};
}

VideoCursorPool::VideoCursorPool(const std::string &uri, int contexts,
                                 int forward_threshold)
    : uri_(uri) {
    contexts = std::max(1, contexts);
    cursors_.reserve(contexts);
    for (int i = 0; i < contexts; ++i) {
        auto src = std::make_unique<LocalFileVideoSource>(forward_threshold);
        src->open(uri_);
        if (i == 0) {
            count_ = src->frame_count();
            src->dimensions(width_, height_);
        }
        cursors_.push_back(std::move(src));
        lock_.push_back(std::make_unique<std::mutex>());
    }
}

VideoCursorPool::~VideoCursorPool() = default;

void VideoCursorPool::dimensions(int &width, int &height) const {
    width = width_;
    height = height_;
}

VideoFrame VideoCursorPool::decode_frame_at(int idx) {
    // Prefer a FREE cursor (closest to the target); only when every
    // cursor is busy, wait on the closest one. A free cursor must
    // always win: waiting on a busy cursor while a free one sits
    // idle is how one slow (or wedged) decode serialises the whole
    // pool.
    size_t free_best = cursors_.size(), busy_best = cursors_.size();
    long free_d = 0, busy_d = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < cursors_.size(); ++i) {
            const long d =
                std::labs((long)cursors_[i]->cursor() - (long)idx);
            const bool free = lock_[i]->try_lock();
            if (free)
                lock_[i]->unlock();
            if (free) {
                if (free_best == cursors_.size() || d < free_d) {
                    free_best = i;
                    free_d = d;
                }
            } else if (busy_best == cursors_.size() || d < busy_d) {
                busy_best = i;
                busy_d = d;
            }
        }
    }
    const size_t best =
        (free_best != cursors_.size()) ? free_best : busy_best;
    // RAII: an exception inside the decode must never orphan the
    // cursor's mutex — a leaked lock wedges every later request that
    // selects this cursor.
    std::lock_guard<std::mutex> cl(*lock_[best]);
    return cursors_[best]->decode_frame_at(idx);
}

} // namespace vhsfs
