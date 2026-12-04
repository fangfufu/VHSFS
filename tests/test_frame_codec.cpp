// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the frame codec: bootstrap render/decode, data-frame
// round-trips for every colour profile, balanced-FEC error correction
// and resolution-proportional decoding.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "vhsfs/frame_codec.hpp"
#include "vhsfs/modulation.hpp"

using namespace vhsfs;

#define CHECK(cond)                                                  \
    do {                                                             \
        if (!(cond)) {                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                           \
            return 1;                                                \
        }                                                            \
    } while (0)

static unsigned int seed = 0xC0FFEEu;
static std::uint8_t rnd() {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return static_cast<std::uint8_t>(seed & 0xFF);
}
static void fill(std::vector<uint8_t> &v) {
    v.resize(v.size());
    for (auto &b : v)
        b = rnd();
}

// Box-filter downscale of an RGB24 image (simulates a host re-encode
// at a lower resolution, sans chroma subsampling).
static void downscale(const std::vector<uint8_t> &src, int sw, int sh,
                      int dw, int dh, std::vector<uint8_t> &dst) {
    dst.assign(static_cast<size_t>(dw) * dh * 3, 0);
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            const int x0 = x * sw / dw, x1 = (x + 1) * sw / dw;
            const int y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
            double r = 0, g = 0, b = 0;
            int cnt = 0;
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx) {
                    const uint8_t *p =
                        src.data() + (static_cast<size_t>(yy) * sw + xx) * 3;
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    ++cnt;
                }
            uint8_t *o = dst.data() + (static_cast<size_t>(y) * dw + x) * 3;
            o[0] = static_cast<uint8_t>(r / cnt);
            o[1] = static_cast<uint8_t>(g / cnt);
            o[2] = static_cast<uint8_t>(b / cnt);
        }
    }
}

static SuperblockHeader make_header(int profile, int parity, int total) {
    SuperblockHeader h;
    h.colour_profile = static_cast<std::uint8_t>(profile);
    h.rs_parity_bytes = static_cast<std::uint8_t>(parity);
    h.total_data_frames = static_cast<uint32_t>(total);
    h.squashfs_size = 0x0102030405060708ULL;
    h.bootstrap_frames = 4;
    return h;
}

// Bootstrap: render then decode at native resolution, fields intact.
static int test_bootstrap_native() {
    const int W = 1920, H = 1080;
    const SuperblockHeader h = make_header(2, 32, 1234);
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 3);
    render_bootstrap(W, H, h, img.data());
    SuperblockHeader got;
    const int fixed = decode_bootstrap(img.data(), W, H, &got);
    CHECK(fixed == 0);
    CHECK(got.colour_profile == 2);
    CHECK(got.rs_parity_bytes == 32);
    CHECK(got.total_data_frames == 1234);
    CHECK(got.squashfs_size == 0x0102030405060708ULL);
    CHECK(got.encode_width == 1920 && got.encode_height == 1080);
    return 0;
}

// Bootstrap at a different (still proportional) resolution.
static int test_bootstrap_other_resolution() {
    const int W = 1280, H = 720;
    const SuperblockHeader h = make_header(4, 64, 42);
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 3);
    render_bootstrap(W, H, h, img.data());
    SuperblockHeader got;
    CHECK(decode_bootstrap(img.data(), W, H, &got) == 0);
    CHECK(got.colour_profile == 4);
    CHECK(got.rs_parity_bytes == 64);
    CHECK(got.total_data_frames == 42);
    return 0;
}

// Bootstrap survives a host downscale: render 1080p, box-downscale to
// 720p, decode proportionally.
static int test_bootstrap_downscaled() {
    const SuperblockHeader h = make_header(2, 32, 77);
    std::vector<uint8_t> hi(static_cast<size_t>(1920) * 1080 * 3);
    render_bootstrap(1920, 1080, h, hi.data());
    std::vector<uint8_t> lo;
    downscale(hi, 1920, 1080, 1280, 720, lo);
    SuperblockHeader got;
    CHECK(decode_bootstrap(lo.data(), 1280, 720, &got) == 0);
    CHECK(got.total_data_frames == 77);
    return 0;
}

// A non-bootstrap frame must be rejected.
static int test_bootstrap_reject() {
    const int W = 1920, H = 1080;
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 3, 0x40);
    SuperblockHeader got;
    CHECK(decode_bootstrap(img.data(), W, H, &got) < 0);
    return 0;
}

// Data-frame round-trip for a given profile at parity 32.
static int roundtrip_profile(int profile, int W, int H, int cell) {
    const FrameGrid g =
        FrameGrid::make(W, H, cell, static_cast<Profile>(profile), 32);
    CHECK(g.max_payload > 0);
    std::vector<uint8_t> payload(g.max_payload);
    fill(payload);
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 3);
    encode_data_frame(g, payload.data(), payload.size(), /*eof=*/true,
                      /*offset=*/0xABCULL, img.data());
    const DecodedFrame df = decode_data_frame(g, img.data(), W, H);
    CHECK(df.valid);
    CHECK(!df.uncorrectable);
    CHECK(df.corrected == 0);
    CHECK(df.hdr.flags & 1);
    CHECK(df.hdr.data_offset == 0xABCULL);
    CHECK(df.hdr.data_length == payload.size());
    CHECK(df.payload == payload);
    return 0;
}

static int test_all_profiles() {
    for (int p = 0; p < 5; ++p)
        CHECK(roundtrip_profile(p, 1920, 1080, 16) == 0);
    // A non-1080p shape too.
    CHECK(roundtrip_profile(2, 1280, 720, 16) == 0);
    CHECK(roundtrip_profile(3, 3840, 2160, 16) == 0);
    return 0;
}

// A short final frame (payload shorter than max) still round-trips and
// the header reports the true length.
static int test_short_tail() {
    const FrameGrid g =
        FrameGrid::make(1920, 1080, 16, Profile::RGB111, 32);
    std::vector<uint8_t> payload(1000);
    fill(payload);
    std::vector<uint8_t> img(static_cast<size_t>(1920) * 1080 * 3);
    encode_data_frame(g, payload.data(), payload.size(), true, 55, img.data());
    const DecodedFrame df = decode_data_frame(g, img.data(), 1920, 1080);
    CHECK(df.valid);
    CHECK(df.hdr.data_length == 1000);
    CHECK(df.payload.size() == 1000);
    CHECK(df.payload == payload);
    return 0;
}

// Corrupt a bounded number of cells; balanced FEC must recover.
static int test_data_correction() {
    const int W = 1920, H = 1080;
    const FrameGrid g = FrameGrid::make(W, H, 16, Profile::BW1, 32);
    std::vector<uint8_t> payload(g.max_payload);
    fill(payload);
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 3);
    encode_data_frame(g, payload.data(), payload.size(), false, 0, img.data());

    // BW1: one cell == one bit. Corrupt a handful of cells (well under
    // the per-block t = 16 byte budget once interleaved).
    for (int k = 0; k < 8; ++k) {
        const int c = 9 + (int)(rnd() % (g.gw - 9));
        const int r = 1 + (int)(rnd() % (g.gh - 1));
        for (int y = r * 16; y < (r + 1) * 16; ++y)
            for (int x = c * 16; x < (c + 1) * 16; ++x) {
                uint8_t *p =
                    img.data() + (static_cast<size_t>(y) * W + x) * 3;
                p[0] = p[1] = p[2] = p[0] ? 0 : 255;
            }
    }
    const DecodedFrame df = decode_data_frame(g, img.data(), W, H);
    CHECK(df.valid);
    CHECK(df.payload == payload);
    return 0;
}

// P = 0 disables ECC: identity framing must still round-trip.
static int test_no_ecc() {
    const FrameGrid g =
        FrameGrid::make(1920, 1080, 16, Profile::GREY2, 0);
    std::vector<uint8_t> payload(g.max_payload);
    fill(payload);
    std::vector<uint8_t> img(static_cast<size_t>(1920) * 1080 * 3);
    encode_data_frame(g, payload.data(), payload.size(), false, 9, img.data());
    const DecodedFrame df = decode_data_frame(g, img.data(), 1920, 1080);
    CHECK(df.valid);
    CHECK(df.hdr.data_offset == 9);
    CHECK(df.payload == payload);
    return 0;
}

int main() {
    CHECK(test_bootstrap_native() == 0);
    CHECK(test_bootstrap_other_resolution() == 0);
    CHECK(test_bootstrap_downscaled() == 0);
    CHECK(test_bootstrap_reject() == 0);
    CHECK(test_all_profiles() == 0);
    CHECK(test_short_tail() == 0);
    CHECK(test_data_correction() == 0);
    CHECK(test_no_ecc() == 0);
    std::puts("test_frame_codec: OK");
    return 0;
}
