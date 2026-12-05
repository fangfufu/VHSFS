// SPDX-License-Identifier: GPL-3.0-or-later
// vhsfs-encode: pack a directory (or an existing SquashFS image) into
// solid-colour video frames with RS FEC. See PLANNING.md sections 4
// and 5.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

#include "vhsfs/frame_codec.hpp"
#include "vhsfs/modulation.hpp"
#include "vhsfs/squashfs_build.hpp"

#include "frame_pool.hpp"
#include "video_sink.hpp"

using namespace vhsfs; // NOLINT(google-build-using-namespace)

namespace {

struct Options {
    std::string input;
    std::string output;
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int block = 16;
    std::string profile = "rgb111";
    int ecc = 32;
    std::string codec = "libx264";
    std::string preset = "superfast";
    double crf = 18.0;
    int gop = 15;
    std::string sqfs_comp = "zstd";
    size_t sqfs_block = 65536;
    int threads = 4;
    bool verify = false;
};

void usage(const char *prog) {
    std::fprintf(stderr,
                 "Usage: %s <input-dir-or-sqfs> <output-video> [options]\n"
                 "\n"
                 "Options:\n"
                 "  -W, --width <px>        video width (default: 1920)\n"
                 "  -H, --height <px>       video height (default: 1080)\n"
                 "  -r, --fps <num>         constant frame rate in Hz\n"
                 "                          (default: 60)\n"
                 "  -b, --block-size <px>   pixel size per cell\n"
                 "                          (default: 16)\n"
                 "  -p, --profile <name>    bw1 | grey2 | rgb111 | rgb222 |\n"
                 "                          rgb332 (default: rgb111)\n"
                 "  -e, --ecc-bytes <even>  RS parity bytes per codeword,\n"
                 "                          0..128 (default: 32)\n"
                 "  -c, --codec <name>      FFmpeg video codec\n"
                 "                          (default: libx264)\n"
                 "      --preset <name>     codec speed preset (libx264)\n"
                 "                          (default: superfast)\n"
                 "      --crf <val>         encoder CRF (libx264)\n"
                 "                          (default: 18)\n"
                 "      --gop <frames>      keyframe interval\n"
                 "                          (default: 15; 1 = all intra)\n"
                 "      --preset-profile <p>  convenience preset applied\n"
                 "                          before other options: youtube\n"
                 "                          (rgb111, ecc 32, 1080p60, crf 18)\n"
                 "                          or local (rgb332, ecc 8, 1080p60,\n"
                 "                          crf 18, preset medium)\n"
                 "      --sqfs-comp <alg>   SquashFS compressor: zstd | xz |\n"
                 "                          lz4 | gzip (default: zstd)\n"
                 "      --sqfs-block <n>    SquashFS block size in bytes\n"
                 "                          (default: 65536)\n"
                 "  -j, --threads <num>     worker threads for frame\n"
                 "                          generation & encoding\n"
                 "                          (default: 4)\n"
                 "      --verify            decode the output video after\n"
                 "                          encoding and byte-compare it\n"
                 "                          against the source image\n"
                 "  -h, --help              show this help\n",
                 prog);
}

[[noreturn]] void die(const std::string &msg) {
    std::fprintf(stderr, "vhsfs-encode: %s\n", msg.c_str());
    std::exit(1);
}

struct UniqueFd {
    int fd = -1;
    UniqueFd() = default;
    explicit UniqueFd(int f) : fd(f) {}
    ~UniqueFd() {
        if (fd >= 0)
            ::close(fd);
    }
    UniqueFd(const UniqueFd &) = delete;
    UniqueFd &operator=(const UniqueFd &) = delete;
    UniqueFd(UniqueFd &&o) noexcept : fd(o.fd) { o.fd = -1; }
    UniqueFd &operator=(UniqueFd &&o) noexcept {
        if (this != &o) {
            if (fd >= 0)
                ::close(fd);
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
    int get() const { return fd; }
};

UniqueFd create_temp_squashfs() {
    std::string tmpl = "/var/tmp/vhsfs-XXXXXX";
    const int fd = ::mkstemp(tmpl.data());
    if (fd < 0)
        throw std::runtime_error(
            "cannot create temporary file in /var/tmp: " +
            std::string(std::strerror(errno)));
    // Unlink immediately so the OS reclaims it on exit or crash.
    ::unlink(tmpl.c_str());
    return UniqueFd(fd);
}

void pread_exact(int fd, std::uint8_t *dst, size_t len,
                 std::uint64_t offset) {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(
            fd, dst + done, len - done,
            static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("pread failed: " +
                                     std::string(std::strerror(errno)));
        }
        if (n == 0)
            throw std::runtime_error("unexpected EOF reading SquashFS image");
        done += static_cast<size_t>(n);
    }
}

long parse_long(const char *s, const char *opt) {
    char *end = nullptr;
    const long v = std::strtol(s, &end, 0);
    if (end == s || (end != nullptr && *end != '\0'))
        die(std::string("invalid number for ") + opt + ": " + s);
    return v;
}

double parse_double(const char *s, const char *opt) {
    char *end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || (end != nullptr && *end != '\0'))
        die(std::string("invalid number for ") + opt + ": " + s);
    return v;
}

// Named convenience profiles. Applied BEFORE the regular options are
// parsed, so any explicit flag on the command line still wins.
//
//  youtube — tuned to survive hostile third-party re-encoding
//           (platform transcoders): 1-bit RGB cells are the most
//           robust to matrix/range shifts and 4:2:0 chroma loss,
//           generous ECC, frequent keyframes.
//  local   — direct file transfer, no hostile re-encode: maximise
//           density with 8-bit RGB332 cells and lower ECC.
void apply_preset_profile(Options &o, const std::string &name) {
    if (name == "youtube") {
        o.width = 1920;
        o.height = 1080;
        o.fps = 60;
        o.block = 16;
        o.profile = "rgb111";
        o.ecc = 32;
        o.codec = "libx264";
        o.preset = "superfast";
        o.crf = 18.0;
        o.gop = 15;
    } else if (name == "local") {
        o.width = 1920;
        o.height = 1080;
        o.fps = 60;
        o.block = 16;
        o.profile = "rgb332";
        o.ecc = 8;
        o.codec = "libx264";
        o.preset = "medium";
        o.crf = 18.0;
        o.gop = 15;
    } else {
        die("unknown --preset-profile: " + name + " (want youtube|local)");
    }
}

Options parse_args(int argc, char **argv) {
    Options o;
    if (argc < 3) {
        usage(argv[0]);
        std::exit(argc < 2 ? 1 : 0);
    }
    o.input = argv[1];
    o.output = argv[2];
    // Pre-scan: the preset profile fills defaults that explicit flags
    // below may override.
    for (int i = 3; i < argc - 1; ++i) {
        if (std::string(argv[i]) == "--preset-profile")
            apply_preset_profile(o, argv[i + 1]);
    }
    auto next = [&](int &i, const char *opt) -> const char * {
        if (i + 1 >= argc)
            die(std::string("missing value for ") + opt);
        return argv[++i];
    };
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-W" || a == "--width")
            o.width = (int)parse_long(next(i, "--width"), "--width");
        else if (a == "-H" || a == "--height")
            o.height = (int)parse_long(next(i, "--height"), "--height");
        else if (a == "-r" || a == "--fps")
            o.fps = (int)parse_long(next(i, "--fps"), "--fps");
        else if (a == "-b" || a == "--block-size")
            o.block = (int)parse_long(next(i, "--block-size"),
                                      "--block-size");
        else if (a == "-p" || a == "--profile")
            o.profile = next(i, "--profile");
        else if (a == "-e" || a == "--ecc-bytes")
            o.ecc = (int)parse_long(next(i, "--ecc-bytes"), "--ecc-bytes");
        else if (a == "-c" || a == "--codec")
            o.codec = next(i, "--codec");
        else if (a == "--preset")
            o.preset = next(i, "--preset");
        else if (a == "--crf")
            o.crf = parse_double(next(i, "--crf"), "--crf");
        else if (a == "--gop")
            o.gop = (int)parse_long(next(i, "--gop"), "--gop");
        else if (a == "--preset-profile")
            next(i, "--preset-profile"); // consumed by the pre-scan
        else if (a == "--sqfs-comp")
            o.sqfs_comp = next(i, "--sqfs-comp");
        else if (a == "--sqfs-block")
            o.sqfs_block = (size_t)parse_long(next(i, "--sqfs-block"),
                                              "--sqfs-block");
        else if (a == "-j" || a == "--threads")
            o.threads = (int)parse_long(next(i, "--threads"), "--threads");
        else if (a == "--verify")
            o.verify = true;
        else if (a == "-h" || a == "--help") {
            usage(argv[0]);
            std::exit(0);
        } else {
            die("unknown option: " + a);
        }
    }
    return o;
}

// --------------------------------------------------------------------
// --verify: sequential decode of the written file, byte compare.
// --------------------------------------------------------------------

struct VerifyCtx {
    const FrameGrid *grid = nullptr;
    const SuperblockHeader *hdr = nullptr;
    int image_fd = -1;
    std::uint64_t image_size = 0;
    std::vector<std::uint8_t> ref;
    SwsContext *sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = -1;
    std::vector<std::uint8_t> rgb;
    std::uint64_t frames = 0;
    std::uint64_t boot_frames = 0;
    std::uint64_t data_frames = 0;
    std::uint64_t expected = 0;
    int corrected = 0;
    bool boot_ok = false;
    bool saw_eof = false;
    bool trailing_seen = false;

    const std::uint8_t *to_rgb(const AVFrame *f) {
        if (f->format != sws_fmt || f->width != sws_w ||
            f->height != sws_h) {
            if (sws != nullptr)
                sws_freeContext(sws);
            sws = sws_getContext(f->width, f->height,
                                 static_cast<AVPixelFormat>(f->format),
                                 f->width, f->height, AV_PIX_FMT_RGB24,
                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (sws == nullptr)
                die("sws_getContext failed");
            const int *t709 = sws_getCoefficients(SWS_CS_ITU709);
            // Full-range BT.709 in, full-range RGB out.
            sws_setColorspaceDetails(sws, t709, 1, t709, 1, 0, 1 << 16,
                                     1 << 16);
            sws_w = f->width;
            sws_h = f->height;
            sws_fmt = f->format;
            rgb.resize((size_t)sws_w * sws_h * 3);
        }
        const std::uint8_t *srcs[4] = {f->data[0], f->data[1], f->data[2],
                                       f->data[3]};
        const int strs[4] = {f->linesize[0], f->linesize[1], f->linesize[2],
                             f->linesize[3]};
        std::uint8_t *dsts[4] = {rgb.data(), nullptr, nullptr, nullptr};
        const int dstrs[4] = {sws_w * 3, 0, 0, 0};
        sws_scale(sws, srcs, strs, 0, f->height, dsts, dstrs);
        return rgb.data();
    }

    void process(const AVFrame *f) {
        const std::uint8_t *p = to_rgb(f);
        SuperblockHeader b;
        const int bc = decode_bootstrap(p, f->width, f->height, &b);
        if (bc >= 0) {
            corrected += bc;
            if (!boot_ok) {
                if (b.squashfs_size != image_size ||
                    b.total_data_frames != hdr->total_data_frames ||
                    b.encode_width != hdr->encode_width ||
                    b.encode_height != hdr->encode_height ||
                    b.cell_size != hdr->cell_size ||
                    b.colour_profile != hdr->colour_profile ||
                    b.rs_parity_bytes != hdr->rs_parity_bytes)
                    die("leading bootstrap does not match encoder state");
                boot_ok = true;
            } else {
                trailing_seen = true;
            }
            ++boot_frames;
            return;
        }
        if (!boot_ok)
            die("frame " + std::to_string(frames) +
                ": not a bootstrap and no leading bootstrap found");
        DecodedFrame df = decode_data_frame(*grid, p, f->width, f->height);
        if (!df.valid || df.uncorrectable)
            die("frame " + std::to_string(frames) +
                ": invalid or uncorrectable data frame");
        if (df.hdr.data_offset != expected)
            die("frame " + std::to_string(frames) + ": data_offset drift");
        if (df.payload.size() > image_size - expected)
            die("frame " + std::to_string(frames) + ": payload mismatch");
        if (!df.payload.empty()) {
            ref.resize(df.payload.size());
            pread_exact(image_fd, ref.data(), df.payload.size(), expected);
            if (std::memcmp(ref.data(), df.payload.data(),
                            df.payload.size()) != 0)
                die("frame " + std::to_string(frames) + ": payload mismatch");
        }
        expected += df.payload.size();
        corrected += df.corrected;
        if (expected == image_size)
            saw_eof = (df.hdr.flags & 0x01) != 0;
        ++data_frames;
        return;
    }
};

void verify_video(const std::string &path, const FrameGrid &grid,
                  const SuperblockHeader &hdr, int image_fd,
                  std::uint64_t image_size) {
    std::fprintf(stderr, "verify: decoding %s\n", path.c_str());
    AVFormatContext *ictx = nullptr;
    if (avformat_open_input(&ictx, path.c_str(), nullptr, nullptr) < 0)
        die("cannot open " + path);
    if (avformat_find_stream_info(ictx, nullptr) < 0)
        die("avformat_find_stream_info failed for " + path);
    const AVCodec *dec = nullptr;
    const int si =
        av_find_best_stream(ictx, AVMEDIA_TYPE_VIDEO, -1, -1, &dec, 0);
    if (si < 0)
        die("no video stream in " + path);
    AVCodecContext *decctx = avcodec_alloc_context3(dec);
    if (decctx == nullptr)
        die("avcodec_alloc_context3 failed");
    if (avcodec_parameters_to_context(decctx, ictx->streams[si]->codecpar) < 0)
        die("avcodec_parameters_to_context failed");
    if (avcodec_open2(decctx, dec, nullptr) < 0)
        die("avcodec_open2 failed");

    VerifyCtx ctx;
    ctx.grid = &grid;
    ctx.hdr = &hdr;
    ctx.image_fd = image_fd;
    ctx.image_size = image_size;

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    for (;;) {
        const int r = av_read_frame(ictx, pkt);
        if (r < 0)
            break;
        if (pkt->stream_index == si) {
            avcodec_send_packet(decctx, pkt);
            for (;;) {
                const int rr = avcodec_receive_frame(decctx, frame);
                if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF)
                    break;
                if (rr < 0)
                    die("decode error in " + path);
                ctx.process(frame);
                ++ctx.frames;
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(decctx, nullptr);
    for (;;) {
        const int rr = avcodec_receive_frame(decctx, frame);
        if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF)
            break;
        if (rr < 0)
            die("decode flush error in " + path);
        ctx.process(frame);
        ++ctx.frames;
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&decctx);
    avformat_close_input(&ictx);
    if (ctx.sws != nullptr)
        sws_freeContext(ctx.sws);

    if (!ctx.boot_ok)
        die("verify: no valid leading bootstrap frame");
    if (ctx.expected != image_size)
        die("verify: recovered " + std::to_string(ctx.expected) + " of " +
            std::to_string(image_size) + " bytes");
    if (ctx.data_frames != hdr.total_data_frames)
        die("verify: data frame count mismatch");
    if (!ctx.saw_eof)
        die("verify: EOF flag not seen on the final data frame");
    if ((hdr.flags & 0x01) != 0 && !ctx.trailing_seen)
        die("verify: trailing backup bootstrap frame missing");
    std::fprintf(stderr,
                 "verify: OK: %llu frames (%llu bootstrap, %llu data), "
                 "%llu image bytes, %d RS-corrected bytes\n",
                 (unsigned long long)ctx.frames,
                 (unsigned long long)ctx.boot_frames,
                 (unsigned long long)ctx.data_frames,
                 (unsigned long long)image_size, ctx.corrected);
}

// --------------------------------------------------------------------
// Encode.
// --------------------------------------------------------------------

void encode(const Options &o, Profile profile, int image_fd,
            std::uint64_t image_size) {
    FrameGrid grid =
        FrameGrid::make(o.width, o.height, o.block, profile, o.ecc);
    if (grid.max_payload == 0)
        die("no payload capacity at this geometry/profile/parity; "
            "raise -W/-H, lower -b, or reduce -e");

    const std::uint64_t nd =
        (image_size + grid.max_payload - 1) / grid.max_payload;
    const int rboot = 4;
    const bool trailing = true; // one backup bootstrap at EOF
    const std::uint64_t total =
        (std::uint64_t)rboot + nd + (trailing ? 1 : 0);

    SuperblockHeader hdr;
    hdr.flags = trailing ? 1 : 0;
    hdr.cell_size = static_cast<std::uint8_t>(o.block);
    hdr.encode_width = static_cast<std::uint16_t>(o.width);
    hdr.encode_height = static_cast<std::uint16_t>(o.height);
    hdr.colour_profile = static_cast<std::uint8_t>(profile);
    hdr.rs_parity_bytes = static_cast<std::uint8_t>(o.ecc);
    hdr.bootstrap_frames = static_cast<std::uint16_t>(rboot);
    hdr.squashfs_size = image_size;
    hdr.total_data_frames = static_cast<std::uint32_t>(nd);

    std::fprintf(
        stderr,
        "encode: %dx%d @%d fps, %s, cell %d, profile %s, P=%d: "
        "%llu image bytes -> %llu data frames (%zu B/frame), "
        "%llu video frames\n",
        o.width, o.height, o.fps, o.codec.c_str(), o.block,
        o.profile.c_str(), o.ecc, (unsigned long long)image_size,
        (unsigned long long)nd, grid.max_payload,
        (unsigned long long)total);

    VideoSinkOptions vopts;
    vopts.width = o.width;
    vopts.height = o.height;
    vopts.fps = o.fps;
    vopts.codec = o.codec;
    vopts.preset = o.preset;
    vopts.crf = o.crf;
    vopts.gop = o.gop;
    vopts.threads = o.threads;
    VideoSink sink;
    sink.open(o.output, vopts);

    const size_t frame_bytes = (size_t)o.width * (size_t)o.height * 3;
    auto render = [&](std::uint64_t i, std::uint8_t *out) {
        if (i < (std::uint64_t)rboot || i >= (std::uint64_t)(rboot + nd)) {
            render_bootstrap(o.width, o.height, hdr, out);
        } else {
            const std::uint64_t fi = i - (std::uint64_t)rboot;
            const std::uint64_t off = fi * (std::uint64_t)grid.max_payload;
            const size_t len = static_cast<size_t>(
                std::min<std::uint64_t>(grid.max_payload, image_size - off));
            std::vector<std::uint8_t> payload(len);
            if (len > 0)
                pread_exact(image_fd, payload.data(), len, off);
            encode_data_frame(grid, payload.data(), len,
                              fi + 1 == nd, off, out);
        }
    };

    const int hw = std::thread::hardware_concurrency();
    const int nthreads =
        o.threads > 0 ? o.threads : std::max(1, std::min(4, hw));
    const size_t queue_depth = 4;
    FrameWorkerPool pool((size_t)nthreads, queue_depth, frame_bytes,
                         render);
    pool.start(total);

    std::vector<std::uint8_t> cur(frame_bytes);
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const std::uint64_t step = total / 20 + 1;
    for (std::uint64_t i = 0; i < total; ++i) {
        pool.next_frame(i, cur.data());
        sink.write_rgb_frame(cur.data());
        if (i % step == 0 || i + 1 == total) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                clock::now() - t0)
                                .count();
            std::fprintf(stderr, "\rencode: %llu/%llu frames (%.0f%%, "
                                 "%lld ms)",
                         (unsigned long long)i + 1, (unsigned long long)total,
                         100.0 * (double)(i + 1) / (double)total,
                         (long long)ms);
            std::fflush(stderr);
        }
    }
    std::fprintf(stderr, "\n");
    pool.wait();
    sink.close();

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        clock::now() - t0)
                        .count();
    std::fprintf(stderr, "encode: wrote %s (%llu video frames in %lld ms, "
                         "%.1f fps)\n",
                 o.output.c_str(), (unsigned long long)sink.frames_written(),
                 (long long)ms, ms > 0 ? 1000.0 * (double)total / (double)ms
                                       : 0.0);

    if (o.verify)
        verify_video(o.output, grid, hdr, image_fd, image_size);
}

} // namespace

int main(int argc, char **argv) {
    try {
        const Options o = parse_args(argc, argv);
        if (o.width < 2 || o.height < 2 || o.fps <= 0)
            die("invalid --width/--height/--fps");
        if (o.block < 2)
            die("--block-size must be >= 2");
        if (o.width / o.block < 8 || o.height / o.block < 2)
            die("video grid too small: need >= 8 columns and >= 2 rows "
                "of cells");
        if (o.ecc % 2 != 0 || o.ecc < 0 || o.ecc > 128)
            die("--ecc-bytes must be even and within 0..128");
        if (o.gop < 1)
            die("--gop must be >= 1");
        Profile profile;
        if (!profile_parse(o.profile.c_str(), &profile))
            die("unknown --profile: " + o.profile);

        UniqueFd image_fd;
        std::uint64_t image_size = 0;
        std::error_code ec;
        if (std::filesystem::is_directory(o.input, ec)) {
            SquashFSOptions sqo;
            sqo.block_size = o.sqfs_block;
            sqo.compressor = o.sqfs_comp;
            image_fd = create_temp_squashfs();
            image_size = build_squashfs_fd(o.input, sqo, image_fd.get());
        } else {
            const int fd = ::open(o.input.c_str(), O_RDONLY);
            if (fd < 0)
                die("cannot open input: " + o.input + ": " +
                    std::strerror(errno));
            image_fd = UniqueFd(fd);
            struct stat st{};
            if (::fstat(image_fd.get(), &st) != 0)
                die("cannot stat input: " + o.input + ": " +
                    std::strerror(errno));
            image_size = static_cast<std::uint64_t>(st.st_size);
            std::uint8_t magic[4] = {0, 0, 0, 0};
            if (image_size >= 4)
                pread_exact(image_fd.get(), magic, 4, 0);
            if (!is_squashfs(magic, image_size >= 4 ? 4 : 0))
                die("input is not a SquashFS image (missing hsqs magic): " +
                    o.input);
        }
        std::fprintf(stderr, "squashfs: %llu bytes from %s\n",
                     (unsigned long long)image_size, o.input.c_str());

        encode(o, profile, image_fd.get(), image_size);
    } catch (const std::exception &e) {
        die(e.what());
    }
    return 0;
}
