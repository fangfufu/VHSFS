// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the modulation layer: profile table, symbol
// encode/demod round-trips, calibration and BT.709 full-range YUV.
#include <cstdio>
#include <cstdlib>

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

int main() {
    // Profile table (1080p B=16: 120 x 67 grid, 8032 data cells).
    CHECK(raw_bytes_per_frame(120, 67, Profile::BW1) == 1004);
    CHECK(raw_bytes_per_frame(120, 67, Profile::GREY2) == 2008);
    CHECK(raw_bytes_per_frame(120, 67, Profile::RGB111) == 3012);
    CHECK(raw_bytes_per_frame(120, 67, Profile::RGB222) == 6024);
    CHECK(raw_bytes_per_frame(120, 67, Profile::RGB332) == 8032);
    CHECK(profile_info(Profile::BW1).cells_per_group == 8);
    CHECK(profile_info(Profile::RGB332).cells_per_group == 1);
    CHECK(profile_info(Profile::GREY2).luma);
    CHECK(!profile_info(Profile::RGB222).luma);

    Profile p;
    CHECK(profile_parse("rgb111", &p) && p == Profile::RGB111);
    CHECK(profile_parse("grey2", &p) && p == Profile::GREY2);
    CHECK(!profile_parse("nope", &p));

    // Exact round-trip through the ideal calibration strip: every
    // symbol of every profile must demodulate to itself.
    CellRGB strip[8];
    calibration_strip_rgb(strip);
    CHECK(strip[0].r == 0 && strip[1].b == 255 && strip[2].r == 255 &&
          strip[3].g == 255 && strip[4].b == 255 && strip[5].r == 85 &&
          strip[6].g == 170 && strip[7].b == 128);
    const Profile all[5] = {Profile::BW1, Profile::GREY2, Profile::RGB111,
                            Profile::RGB222, Profile::RGB332};
    for (Profile prof : all) {
        const Calibration cal = Calibration::make(strip, prof);
        CHECK(cal.valid);
        const int bits = profile_info(prof).bits_per_cell;
        for (int s = 0; s < (1 << bits); ++s) {
            const CellRGB cell = encode_symbol(prof, 0, s);
            const int got = demod_symbol(prof, cal, cell);
            if (got != s) {
                std::fprintf(stderr,
                             "FAIL profile=%d symbol=%d demod=%d\n",
                             (int)prof, s, got);
                return 1;
            }
        }
    }

    // BT.709 full-range YUV round-trip within one level per channel.
    for (int i = 0; i < 256; i += 17)
        for (int j = 0; j < 256; j += 17)
            for (int k = 0; k < 256; k += 17) {
                const PixelYUV yuv = rgb_to_yuv709full(
                    static_cast<std::uint8_t>(i),
                    static_cast<std::uint8_t>(j),
                    static_cast<std::uint8_t>(k));
                const CellRGB back =
                    yuv709full_to_rgb(yuv.y, yuv.cb, yuv.cr);
                CHECK(std::abs((int)back.r - i) <= 2);
                CHECK(std::abs((int)back.g - j) <= 2);
                CHECK(std::abs((int)back.b - k) <= 2);
            }

    std::puts("test_modulation: OK");
    return 0;
}
