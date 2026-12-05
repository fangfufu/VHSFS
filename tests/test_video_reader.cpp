// SPDX-License-Identifier: GPL-3.0-or-later
// test_video_reader: full in-process round trip. Builds a small fixture
// tree into a SquashFS image (in memory), renders it to a real mp4 with
// the project's own encoder path, then verifies the decoder stack:
// VideoCursorPool seeks (including non-monotonic), bootstrap decode,
// direct data-frame decode, and VirtualBlockReader random access — all
// byte-compared against the in-memory image.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "block_reader.hpp"
#include "video_sink.hpp"
#include "video_source.hpp"
#include "vhsfs/frame_codec.hpp"
#include "vhsfs/modulation.hpp"
#include "vhsfs/squashfs_build.hpp"

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

#define CHECK(cond, ...)                              \
    do {                                              \
        if (cond) {                                   \
            std::printf("ok: " __VA_ARGS__);          \
            std::printf("\n");                        \
        } else {                                      \
            ++g_failures;                             \
            std::printf("FAIL: " __VA_ARGS__);        \
            std::printf(" (%s:%d)\n", __FILE__, __LINE__); \
        }                                             \
    } while (0)

void write_file(const fs::path &p, const std::vector<std::uint8_t> &data) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char *>(data.data()),
            static_cast<std::streamsize>(data.size()));
}

// Deterministic pseudo-random bytes (not secret-grade; test data only).
std::vector<std::uint8_t> pattern(size_t n, unsigned seed) {
    std::vector<std::uint8_t> out(n);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(0, 255);
    for (auto &b : out)
        b = static_cast<std::uint8_t>(dist(rng));
    return out;
}

} // namespace

int main() {
    using namespace vhsfs;

    // -- 1. Fixture tree -> SquashFS image (in memory). ---------------
    const fs::path root =
        fs::temp_directory_path() / "vhsfs_test_video_reader_tree";
    fs::remove_all(root);
    fs::create_directories(root / "sub" / "deep");
    {
        const std::string hello = "hello vhsfs\n";
        write_file(root / "hello.txt", std::vector<std::uint8_t>(hello.begin(),
                                                                hello.end()));
        write_file(root / "empty.txt", {});
        write_file(root / "small.bin", pattern(1024, 1));
        write_file(root / "big.bin", pattern(200000, 2));
        write_file(root / "sub" / "deep" / "exact_block.bin",
                   pattern(65536, 3));
        fs::create_symlink("../hello.txt", root / "sub" / "link.txt");
        fs::create_hard_link(root / "hello.txt",
                             root / "sub" / "deep" / "hardlink.txt");
    }

    SquashFSOptions sopts;
    sopts.block_size = 4096; // small blocks: forces multi-block files
    std::vector<std::uint8_t> image;
    try {
        image = build_squashfs(root.string(), sopts);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "build_squashfs failed: %s\n", e.what());
        return 1;
    }
    CHECK(!image.empty() && is_squashfs(image.data(), image.size()),
          "squashfs image built (%zu bytes)", image.size());

    // -- 2. Encode the image to a real mp4. ---------------------------
    const int W = 1280, H = 720, FPS = 30, CELL = 16, ECC = 32;
    const Profile profile = Profile::RGB111;
    FrameGrid grid = FrameGrid::make(W, H, CELL, profile, ECC);
    CHECK(grid.max_payload > 0, "grid %dx%d cell=%d -> max_payload=%zu", grid.gw,
          grid.gh, grid.cell, grid.max_payload);
    if (grid.max_payload == 0)
        return 1;

    const int rboot = 4;
    const bool trailing = true;
    const std::uint64_t nd =
        (image.size() + grid.max_payload - 1) / grid.max_payload;
    const std::uint64_t total = (std::uint64_t)rboot + nd +
                                (trailing ? 1 : 0);

    SuperblockHeader hdr;
    hdr.flags = trailing ? 1 : 0;
    hdr.cell_size = static_cast<std::uint8_t>(CELL);
    hdr.encode_width = static_cast<std::uint16_t>(W);
    hdr.encode_height = static_cast<std::uint16_t>(H);
    hdr.colour_profile = static_cast<std::uint8_t>(profile);
    hdr.rs_parity_bytes = static_cast<std::uint8_t>(ECC);
    hdr.bootstrap_frames = static_cast<std::uint16_t>(rboot);
    hdr.squashfs_size = image.size();
    hdr.total_data_frames = static_cast<std::uint32_t>(nd);

    const fs::path video =
        fs::temp_directory_path() / "vhsfs_test_video_reader.mp4";
    {
        VideoSinkOptions vopts;
        vopts.width = W;
        vopts.height = H;
        vopts.fps = FPS;
        vopts.codec = "libx264";
        vopts.preset = "superfast";
        vopts.crf = 18.0;
        vopts.gop = 15;
        vopts.faststart = true;
        VideoSink sink;
        sink.open(video.string(), vopts);
        std::vector<std::uint8_t> canvas(static_cast<size_t>(W) * H * 3);
        for (std::uint64_t i = 0; i < total; ++i) {
            if (i < (std::uint64_t)rboot || i >= (std::uint64_t)(rboot + nd)) {
                render_bootstrap(W, H, hdr, canvas.data());
            } else {
                const std::uint64_t fi = i - (std::uint64_t)rboot;
                const size_t off = (size_t)fi * grid.max_payload;
                const size_t len =
                    std::min(grid.max_payload, image.size() - off);
                encode_data_frame(grid, image.data() + off, len,
                                  fi + 1 == nd, (std::uint64_t)off,
                                  canvas.data());
            }
            sink.write_rgb_frame(canvas.data());
        }
        sink.close();
    }
    CHECK(std::filesystem::file_size(video) > 0,
          "video written (%llu frames)", (unsigned long long)total);

    // -- 3. Cursor pool: seeks, including non-monotonic. --------------
    VideoCursorPool pool(video.string(), 2, 8);
    CHECK(pool.frame_count() == (int)total,
          "frame_count=%d (want %llu)", pool.frame_count(),
          (unsigned long long)total);
    int w = 0, h = 0;
    pool.dimensions(w, h);
    CHECK(w == W && h == H, "dimensions %dx%d (want %dx%d)", w, h, W, H);

    bool seeks_ok = true;
    for (int idx : {0, (int)total - 1, 4, 4, (int)(total / 2), 0,
                    (int)total - 2}) {
        VideoFrame vf;
        try {
            vf = pool.decode_frame_at(idx);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "decode_frame_at(%d): %s\n", idx, e.what());
            seeks_ok = false;
            break;
        }
        if (vf.width != W || vf.height != H ||
            vf.rgb24.size() != (size_t)W * H * 3) {
            seeks_ok = false;
            break;
        }
    }
    CHECK(seeks_ok, "cursor pool seeks (non-monotonic, repeated)");

    // -- 4. Bootstrap decode from frame 0. ----------------------------
    {
        VideoFrame vf = pool.decode_frame_at(0);
        SuperblockHeader got;
        const int fixed =
            decode_bootstrap(vf.rgb24.data(), vf.width, vf.height, &got);
        CHECK(fixed >= 0, "bootstrap decodes (fixed=%d cells)", fixed);
        CHECK(got.squashfs_size == image.size() &&
                  got.total_data_frames == nd &&
                  got.bootstrap_frames == rboot &&
                  got.encode_width == W && got.encode_height == H &&
                  got.cell_size == CELL && got.rs_parity_bytes == ECC,
              "bootstrap header matches (size=%llu nd=%u)",
              (unsigned long long)got.squashfs_size,
              (unsigned)got.total_data_frames);
    }

    // -- 5. Direct data-frame decode: first, middle, last. ------------
    for (std::uint64_t fi : {static_cast<std::uint64_t>(0), nd / 2, nd - 1}) {
        VideoFrame vf = pool.decode_frame_at(rboot + (int)fi);
        DecodedFrame df =
            decode_data_frame(grid, vf.rgb24.data(), vf.width, vf.height);
        const size_t off = (size_t)fi * grid.max_payload;
        const size_t len = std::min(grid.max_payload, image.size() - off);
        CHECK(df.valid && df.hdr.data_offset == off &&
                  df.payload.size() == len &&
                  std::memcmp(df.payload.data(), image.data() + off, len) == 0,
              "data frame %llu: valid, off=%llu, %zu payload bytes match",
              (unsigned long long)fi, (unsigned long long)df.hdr.data_offset,
              df.payload.size());
    }

    // -- 6. VirtualBlockReader: sequential full image + random reads. -
    VirtualBlockReader::Options ropt;
    ropt.prefetch_frames = 4;
    ropt.verbose = false;
    std::unique_ptr<VirtualBlockReader> reader;
    try {
        reader = VirtualBlockReader::create(pool, ropt);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "VirtualBlockReader::create: %s\n", e.what());
        return 1;
    }
    CHECK(reader->image_size() == image.size(),
          "reader image_size=%llu (want %zu)",
          (unsigned long long)reader->image_size(), image.size());

    bool seq_ok = true;
    std::vector<std::uint8_t> buf(65536);
    for (std::uint64_t off = 0; off < image.size(); off += buf.size()) {
        const size_t want = std::min(buf.size(), image.size() - off);
        const long n = reader->read_bytes(off, buf.data(), want);
        if (n != (long)want ||
            std::memcmp(buf.data(), image.data() + off, want) != 0) {
            std::fprintf(stderr, "seq mismatch at off=%llu (n=%ld)\n",
                         (unsigned long long)off, n);
            seq_ok = false;
            break;
        }
    }
    CHECK(seq_ok, "full-image sequential read byte-exact (%zu bytes)",
          image.size());

    // Random accesses: arbitrary offsets/sizes, some spanning chunk
    // boundaries; offsets drawn deterministically.
    bool rnd_ok = true;
    std::mt19937 rng(0xC0FFEE);
    for (int t = 0; t < 32; ++t) {
        const std::uint64_t off =
            (t == 31) ? image.size() - 1
                      : (std::mt19937::result_type)
                            (rng() % (image.size() / 2));
        const size_t want =
            (size_t)(1 + rng() % 4096);
        const long n = reader->read_bytes(off, buf.data(), want);
        const long want_clamped =
            (long)std::min<std::uint64_t>(want, image.size() - off);
        if (n != want_clamped ||
            std::memcmp(buf.data(), image.data() + off, (size_t)n) != 0) {
            std::fprintf(stderr, "rnd mismatch at off=%llu want=%zu n=%ld\n",
                         (unsigned long long)off, want, n);
            rnd_ok = false;
            break;
        }
    }
    CHECK(rnd_ok, "32 random-access reads byte-exact (incl. boundary-span)");

    // Read at/after EOF returns 0, not an error.
    CHECK(reader->read_bytes(image.size(), buf.data(), 16) == 0,
          "read at EOF returns 0");

    // Overestimated frame_count() (as in MKV/WebM with audio): prefetch
    // must not probe the trailing backup frame or past actual EOF.
    {
        struct OvershootSource : IVideoSource {
            IVideoSource &inner;
            int extra;
            int max_idx = -1;
            OvershootSource(IVideoSource &s, int ex) : inner(s), extra(ex) {}
            int frame_count() const override {
                return inner.frame_count() + extra;
            }
            void dimensions(int &w, int &h) const override {
                inner.dimensions(w, h);
            }
            VideoFrame decode_frame_at(int idx) override {
                if (idx > max_idx)
                    max_idx = idx;
                if (idx >= inner.frame_count())
                    throw std::runtime_error("End of file");
                return inner.decode_frame_at(idx);
            }
        } os(pool, 5);
        VirtualBlockReader::Options oopt;
        oopt.prefetch_frames = 8;
        auto ordr = VirtualBlockReader::create(os, oopt);
        std::vector<std::uint8_t> tail(image.size());
        const long rn = ordr->read_bytes(0, tail.data(), tail.size());
        CHECK(rn == (long)image.size() && tail == image,
              "overshoot source reads full image bit-exact");
        CHECK(os.max_idx <= pool.frame_count() - 2,
              "prefetch stopped before trailing backup (max_idx=%d, total=%d)",
              os.max_idx, pool.frame_count());
    }

    // -- Cleanup + summary. -------------------------------------------
    fs::remove_all(root);
    std::filesystem::remove(video);
    if (g_failures == 0)
        std::printf("test_video_reader: ALL PASS\n");
    else
        std::printf("test_video_reader: %d FAILURES\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
