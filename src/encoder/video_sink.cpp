// SPDX-License-Identifier: GPL-3.0-or-later
// Constant-framerate YUV420P video muxer (see video_sink.hpp).

#include "video_sink.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include "vhsfs/modulation.hpp"

namespace vhsfs {

void rgb24_to_yuv420p(const std::uint8_t *rgb, int width, int height,
                      std::uint8_t *y, std::uint8_t *u, std::uint8_t *v) {
    const int cw = width / 2;
    for (int row = 0; row < height; ++row) {
        const std::uint8_t *src = rgb + (size_t)row * width * 3;
        std::uint8_t *yrow = y + (size_t)row * width;
        const bool ch_row = (row & 1) == 0;
        std::uint8_t *urow = u + (size_t)(row / 2) * cw;
        std::uint8_t *vrow = v + (size_t)(row / 2) * cw;
        int x = 0;
        while (x < width) {
            // Solid colour run [x, x1): cells are uniform, so run
            // filling is exact.
            int x1 = x + 1;
            while (x1 < width && src[x1 * 3] == src[x * 3] &&
                   src[x1 * 3 + 1] == src[x * 3 + 1] &&
                   src[x1 * 3 + 2] == src[x * 3 + 2])
                ++x1;
            const PixelYUV py =
                rgb_to_yuv709full(src[x * 3], src[x * 3 + 1], src[x * 3 + 2]);
            std::memset(yrow + x, py.y, (size_t)(x1 - x));
            if (ch_row) {
                // Chroma column cx samples pixel 2*cx (top-left of
                // the 2x2 block); fill columns whose sample pixel is
                // inside the run.
                const int c0 = (x + 1) / 2;
                const int c1 = (x1 - 1) / 2 + 1;
                if (c1 > c0) {
                    std::memset(urow + c0, py.cb, (size_t)(c1 - c0));
                    std::memset(vrow + c0, py.cr, (size_t)(c1 - c0));
                }
            }
            x = x1;
        }
    }
}

struct VideoSink::Impl {
    AVFormatContext *fmt = nullptr;
    AVStream *st = nullptr;
    AVCodecContext *enc = nullptr;
    VideoSinkOptions opts;
    std::vector<std::uint8_t> y, u, v;
    std::uint64_t seq = 0;

    // Releases anything still held (close() clears the pointers it
    // frees, so this only runs on the exception/unopened paths).
    ~Impl() {
        if (fmt != nullptr && fmt->pb != nullptr)
            avio_closep(&fmt->pb);
        if (enc != nullptr)
            avcodec_free_context(&enc);
        if (fmt != nullptr)
            avformat_free_context(fmt);
    }

    [[noreturn]] void fail(const std::string &msg, int err) {
        char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(err, buf, sizeof(buf));
        throw std::runtime_error(msg + ": " + buf);
    }

    void open(const std::string &path, const VideoSinkOptions &o) {
        opts = o;
        if (opts.width < 2 || opts.height < 2 || opts.fps <= 0)
            throw std::runtime_error("invalid video geometry or fps");

        if (avformat_alloc_output_context2(&fmt, nullptr, nullptr,
                                           path.c_str()) < 0) {
            const AVOutputFormat *mp4 =
                av_guess_format("mp4", nullptr, nullptr);
            if (mp4 == nullptr)
                throw std::runtime_error("mp4 muxer not available");
            if (avformat_alloc_output_context2(&fmt, mp4, "mp4",
                                               path.c_str()) < 0)
                throw std::runtime_error("cannot create mp4 output context: " +
                                         path);
        }
        if (fmt == nullptr)
            throw std::runtime_error("cannot create output context: " + path);

        const AVCodec *codec = avcodec_find_encoder_by_name(opts.codec.c_str());
        if (codec == nullptr)
            throw std::runtime_error("unknown video codec: " + opts.codec);

        enc = avcodec_alloc_context3(codec);
        if (enc == nullptr)
            throw std::runtime_error("avcodec_alloc_context3 failed");
        enc->width = opts.width;
        enc->height = opts.height;
        enc->time_base = AVRational{1, opts.fps};
        enc->framerate = AVRational{opts.fps, 1};
        enc->pix_fmt = AV_PIX_FMT_YUV420P;
        // Full-range BT.709, matching the encoder-side render and the
        // tags the decoder calibrates against.
        enc->color_range = AVCOL_RANGE_JPEG;
        enc->colorspace = AVCOL_SPC_BT709;
        enc->color_primaries = AVCOL_PRI_BT709;
        enc->color_trc = AVCOL_TRC_BT709;
        enc->gop_size = opts.gop > 0 ? opts.gop : 1;
        if (opts.threads > 0)
            enc->thread_count = opts.threads;

        st = avformat_new_stream(fmt, nullptr);
        if (st == nullptr)
            throw std::runtime_error("avformat_new_stream failed");
        avcodec_parameters_from_context(st->codecpar, enc);
        st->time_base = AVRational{1, opts.fps};
        st->avg_frame_rate = AVRational{opts.fps, 1};

        // Codec-specific quality options (libx264). bf=0 avoids
        // reordering so decode order equals presentation order.
        AVDictionary *cdict = nullptr;
        if (std::strcmp(codec->name, "libx264") == 0) {
            av_dict_set(&cdict, "preset", opts.preset.c_str(), 0);
            char crf[32];
            std::snprintf(crf, sizeof(crf), "%d", (int)opts.crf);
            av_dict_set(&cdict, "crf", crf, 0);
            av_dict_set(&cdict, "bf", "0", 0);
            if (opts.threads > 0) {
                char th[16];
                std::snprintf(th, sizeof(th), "%d", opts.threads);
                av_dict_set(&cdict, "threads", th, 0);
            }
        }
        const int oerr = avcodec_open2(enc, codec, &cdict);
        if (oerr < 0)
            fail("avcodec_open2", oerr);
        av_dict_free(&cdict);

        y.resize((size_t)opts.width * opts.height);
        u.resize((size_t)(opts.width / 2) * (opts.height / 2));
        v.resize(u.size());

        if (avio_open2(&fmt->pb, path.c_str(), AVIO_FLAG_WRITE, nullptr,
                       nullptr) < 0)
            fail("avio_open2", AVERROR(errno));
        AVDictionary *mdict = nullptr;
        if (opts.faststart &&
            (std::strcmp(fmt->oformat->name, "mp4") == 0 ||
             std::strcmp(fmt->oformat->name, "mov") == 0))
            av_dict_set(&mdict, "movflags", "+faststart", 0);
        const int herr = avformat_write_header(fmt, &mdict);
        if (herr < 0)
            fail("avformat_write_header", herr);
        av_dict_free(&mdict);
    }

    void write_rgb_frame(const std::uint8_t *rgb) {
        rgb24_to_yuv420p(rgb, opts.width, opts.height, y.data(), u.data(),
                         v.data());
        AVFrame *f = av_frame_alloc();
        if (f == nullptr)
            throw std::runtime_error("av_frame_alloc failed");
        f->format = AV_PIX_FMT_YUV420P;
        f->width = opts.width;
        f->height = opts.height;
        f->data[0] = y.data();
        f->linesize[0] = opts.width;
        f->data[1] = u.data();
        f->linesize[1] = opts.width / 2;
        f->data[2] = v.data();
        f->linesize[2] = opts.width / 2;
        f->pts = seq; // encoder time base = 1 / fps
        if (avcodec_send_frame(enc, f) < 0) {
            av_frame_free(&f);
            fail("avcodec_send_frame", -1);
        }
        av_frame_free(&f);

        for (;;) {
            AVPacket *pkt = av_packet_alloc();
            if (pkt == nullptr)
                throw std::runtime_error("av_packet_alloc failed");
            const int r = avcodec_receive_packet(enc, pkt);
            if (r == AVERROR(EAGAIN)) {
                av_packet_free(&pkt);
                break;
            }
            if (r < 0) {
                av_packet_free(&pkt);
                fail("avcodec_receive_packet", r);
            }
            pkt->stream_index = 0;
            if (pkt->pts != AV_NOPTS_VALUE)
                pkt->pts = av_rescale_q(pkt->pts, enc->time_base,
                                        st->time_base);
            if (pkt->dts != AV_NOPTS_VALUE)
                pkt->dts = av_rescale_q(pkt->dts, enc->time_base,
                                        st->time_base);
            if (av_interleaved_write_frame(fmt, pkt) < 0) {
                av_packet_free(&pkt);
                fail("av_interleaved_write_frame", -1);
            }
            av_packet_free(&pkt);
        }
        ++seq;
    }

    void close() {
        if (enc == nullptr)
            return; // already closed
        if (avcodec_send_frame(enc, nullptr) < 0)
            fail("avcodec_send_frame (flush)", -1);
        for (;;) {
            AVPacket *pkt = av_packet_alloc();
            if (pkt == nullptr)
                throw std::runtime_error("av_packet_alloc failed");
            const int r = avcodec_receive_packet(enc, pkt);
            if (r == AVERROR_EOF) {
                av_packet_free(&pkt);
                break;
            }
            if (r < 0) {
                av_packet_free(&pkt);
                fail("avcodec_receive_packet (flush)", r);
            }
            pkt->stream_index = 0;
            if (pkt->pts != AV_NOPTS_VALUE)
                pkt->pts = av_rescale_q(pkt->pts, enc->time_base,
                                        st->time_base);
            if (pkt->dts != AV_NOPTS_VALUE)
                pkt->dts = av_rescale_q(pkt->dts, enc->time_base,
                                        st->time_base);
            if (av_interleaved_write_frame(fmt, pkt) < 0) {
                av_packet_free(&pkt);
                fail("av_interleaved_write_frame (flush)", -1);
            }
            av_packet_free(&pkt);
        }
        if (av_write_trailer(fmt) < 0)
            fail("av_write_trailer", -1);
        // For mp4/mov, +faststart rewrites the file here so the moov
        // atom sits at the front.
        if (!(fmt->oformat->flags & AVFMT_NOFILE))
            avio_closep(&fmt->pb);
        avcodec_free_context(&enc);
        avformat_free_context(fmt);
        fmt = nullptr;
    }

    std::uint64_t frames_written() const {
        return seq;
    }
};

VideoSink::VideoSink() : impl_(std::make_unique<Impl>()) {}

VideoSink::~VideoSink() = default;

void VideoSink::open(const std::string &path, const VideoSinkOptions &opts) {
    impl_->open(path, opts);
}

void VideoSink::write_rgb_frame(const std::uint8_t *rgb) {
    impl_->write_rgb_frame(rgb);
}

void VideoSink::close() {
    impl_->close();
}

std::uint64_t VideoSink::frames_written() const {
    return impl_->frames_written();
}

} // namespace vhsfs
