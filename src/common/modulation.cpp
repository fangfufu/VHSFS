// SPDX-License-Identifier: GPL-3.0-or-later
#include "vhsfs/modulation.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vhsfs {

namespace {
constexpr int kLevels4[4] = {0, 85, 170, 255};
constexpr int kLevels8[8] = {0, 36, 73, 109, 146, 182, 219, 255};
} // namespace

const ProfileInfo kProfiles[5] = {
    {Profile::BW1, "bw1", 1, 8, 1, true},
    {Profile::GREY2, "grey2", 2, 4, 1, true},
    {Profile::RGB111, "rgb111", 3, 8, 3, false},
    {Profile::RGB222, "rgb222", 6, 4, 3, false},
    {Profile::RGB332, "rgb332", 8, 1, 1, false},
};

const ProfileInfo &profile_info(Profile p) {
    return kProfiles[static_cast<int>(p)];
}

bool profile_parse(const char *name, Profile *out) {
    for (auto &p : kProfiles)
        if (std::strcmp(name, p.name) == 0) {
            *out = p.id;
            return true;
        }
    return false;
}

size_t raw_bytes_per_frame(int grid_w, int grid_h, Profile p) {
    const long long n = static_cast<long long>(grid_w) * grid_h - 8;
    if (n <= 0)
        return 0;
    const ProfileInfo &pi = profile_info(p);
    return static_cast<size_t>(n) / pi.cells_per_group * pi.bytes_per_group;
}

void calibration_strip_rgb(CellRGB out[8]) {
    out[0] = {0, 0, 0};
    out[1] = {255, 255, 255};
    out[2] = {255, 0, 0};
    out[3] = {0, 255, 0};
    out[4] = {0, 0, 255};
    out[5] = {85, 85, 85};
    out[6] = {170, 170, 170};
    out[7] = {128, 128, 128};
}

CellRGB encode_symbol(Profile p, size_t cell_in_group, int symbol) {
    (void)cell_in_group;
    CellRGB c{};
    switch (p) {
    case Profile::BW1:
        c = {static_cast<std::uint8_t>(symbol ? 255 : 0),
             static_cast<std::uint8_t>(symbol ? 255 : 0),
             static_cast<std::uint8_t>(symbol ? 255 : 0)};
        break;
    case Profile::GREY2: {
        const int v = kLevels4[symbol & 3];
        c = {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v),
             static_cast<std::uint8_t>(v)};
        break;
    }
    case Profile::RGB111:
        c = {static_cast<std::uint8_t>((symbol & 4) ? 255 : 0),
             static_cast<std::uint8_t>((symbol & 2) ? 255 : 0),
             static_cast<std::uint8_t>((symbol & 1) ? 255 : 0)};
        break;
    case Profile::RGB222:
        c = {static_cast<std::uint8_t>(kLevels4[(symbol >> 4) & 3]),
             static_cast<std::uint8_t>(kLevels4[(symbol >> 2) & 3]),
             static_cast<std::uint8_t>(kLevels4[symbol & 3])};
        break;
    case Profile::RGB332:
        c = {static_cast<std::uint8_t>(kLevels8[(symbol >> 5) & 7]),
             static_cast<std::uint8_t>(kLevels8[(symbol >> 2) & 7]),
             static_cast<std::uint8_t>(kLevels4[symbol & 3])};
        break;
    }
    return c;
}

double luma709(const CellRGB &c) {
    return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
}

Calibration Calibration::make(const CellRGB strip[8], Profile p) {
    Calibration cal;
    cal.luma = profile_info(p).luma;
    if (cal.luma) {
        cal.y[0] = luma709(strip[0]); // C0 black
        cal.y[1] = luma709(strip[5]); // C5 1/3 grey
        cal.y[2] = luma709(strip[6]); // C6 2/3 grey
        cal.y[3] = luma709(strip[1]); // C1 white
        cal.valid = cal.y[3] - cal.y[0] > 8.0;
    } else {
        for (int ch = 0; ch < 3; ++ch) {
            const CellRGB &c0 = strip[0], &c1 = strip[1], &c5 = strip[5],
                         &c6 = strip[6], &pri = strip[2 + ch];
            auto chan = [](const CellRGB &c, int ch) -> double {
                return ch == 0 ? c.r : ch == 1 ? c.g : c.b;
            };
            const double w = chan(c1, ch);
            cal.ch[ch][0] = chan(c0, ch);
            cal.ch[ch][1] = chan(c5, ch);
            cal.ch[ch][2] = chan(c6, ch);
            cal.ch[ch][3] = w;
            // Saturated ceiling for 1-bit slicing: halfway between white
            // and the channel's pure primary.
            cal.hbin[ch] = 0.5 * (w + chan(pri, ch));
        }
        cal.valid = true;
    }
    return cal;
}

namespace {
// Piecewise-linear normalisation of a measured channel value v onto
// [0,1] across the references (0, 1/3, 2/3, 1) = (L, G1, G2, H).
double normalise(double v, const double ref[4]) {
    if (v <= ref[0])
        return 0.0;
    if (v >= ref[3])
        return 1.0;
    for (int k = 0; k < 3; ++k) {
        if (v <= ref[k + 1]) {
            const double span = ref[k + 1] - ref[k];
            const double f = span > 1e-6 ? (v - ref[k]) / span : 0.5;
            return (k + f) / 3.0;
        }
    }
    return 1.0;
}
} // namespace

int demod_symbol(Profile p, const Calibration &cal, const CellRGB &cell) {
    if (!cal.valid)
        return -1;
    const ProfileInfo &pi = profile_info(p);
    if (pi.luma) {
        const double yv = luma709(cell);
        if (p == Profile::BW1)
            return yv > 0.5 * (cal.y[0] + cal.y[3]) ? 1 : 0;
        // GREY2: count thresholds exceeded.
        int level = 0;
        for (int k = 0; k < 3; ++k)
            if (yv > 0.5 * (cal.y[k] + cal.y[k + 1]))
                ++level;
        return level;
    }
    // RGB profiles: per-channel demod, bits MSB-first.
    int symbol = 0;
    for (int ch = 0; ch < 3; ++ch) {
        const int bits = (p == Profile::RGB111) ? 1
                         : (p == Profile::RGB222) ? 2
                                                  : (ch == 2 ? 2 : 3);
        const double v = ch == 0 ? cell.r : ch == 1 ? cell.g : cell.b;
        int level;
        if (p == Profile::RGB111)
            level = v > 0.5 * (cal.ch[ch][0] + cal.hbin[ch]) ? 1 : 0;
        else {
            // Multi-level: normalise onto [0,1] across the measured
            // (C0, C5, C6, C1) references, quantise to K levels.
            const double vhat = normalise(v, cal.ch[ch]);
            const int levels = 1 << bits; // K
            level = static_cast<int>(std::lround(vhat * (levels - 1)));
            level = std::max(0, std::min(levels - 1, level));
        }
        symbol = (symbol << bits) | level;
    }
    return symbol;
}

PixelYUV rgb_to_yuv709full(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    // Full-range BT.709, 16-bit fixed point:
    //   Y  = 0.2126r + 0.7152g + 0.0722b
    //   Cb = 128 - 0.114572r - 0.385432g + 0.5b
    //   Cr = 128 + 0.5r - 0.454146g - 0.045849b
    const int R = r, G = g, B = b;
    int y = (13933 * R + 46872 * G + 4732 * B + 32768) >> 16;
    int cb = (8388608 - 7508 * R - 25260 * G + 32768 * B + 32768) >> 16;
    int cr = (8388608 + 32768 * R - 29763 * G - 3005 * B + 32768) >> 16;
    return {static_cast<std::uint8_t>(std::max(0, std::min(255, y))),
            static_cast<std::uint8_t>(std::max(0, std::min(255, cb))),
            static_cast<std::uint8_t>(std::max(0, std::min(255, cr)))};
}

CellRGB yuv709full_to_rgb(std::uint8_t y, std::uint8_t cb, std::uint8_t cr) {
    // Exact inverse of the forward matrix:
    //   R = Y + 1.5748(Cr-128)
    //   G = Y - 0.187291(Cb-128) - 0.468122(Cr-128)
    //   B = Y + 1.8556(Cb-128)
    const int Y = y, CB = cb - 128, CR = cr - 128;
    auto clamp8 = [](int v) {
        return static_cast<std::uint8_t>(std::max(0, std::min(255, v)));
    };
    int r = (Y * 65536 + 103204 * CR + 32768) >> 16;
    int g = (Y * 65536 - 12277 * CB - 30679 * CR + 32768) >> 16;
    int b = (Y * 65536 + 121624 * CB + 32768) >> 16;
    return {clamp8(r), clamp8(g), clamp8(b)};
}

} // namespace vhsfs
