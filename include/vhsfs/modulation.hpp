// SPDX-License-Identifier: GPL-3.0-or-later
// Colour/symbol profiles: byte<->cell mapping and decoder calibration.
#pragma once

#include <cstddef>
#include <cstdint>

namespace vhsfs {

enum class Profile : std::uint8_t {
    BW1 = 0,
    GREY2 = 1,
    RGB111 = 2,
    RGB222 = 3,
    RGB332 = 4,
};

struct ProfileInfo {
    Profile id;
    const char *name;
    int bits_per_cell;
    int cells_per_group; // G_cells
    int bytes_per_group; // G_bytes
    bool luma;           // decoded via luma thresholds
};

const ProfileInfo &profile_info(Profile p);
bool profile_parse(const char *name, Profile *out);

// Raw byte capacity per data frame: floor((gw*gh - 8)/G_cells)*G_bytes.
size_t raw_bytes_per_frame(int grid_w, int grid_h, Profile p);

// One sampled/encoded cell in RGB.
struct CellRGB {
    std::uint8_t r = 0, g = 0, b = 0;
};

// The 8 fixed calibration colours C0..C7 (section 3.3).
void calibration_strip_rgb(CellRGB out[8]);

// Encode a symbol value into its cell colour.
// BW1: 0/1; GREY2: 0..3; RGB111: 0..7; RGB222: 0..63; RGB332: 0..255.
CellRGB encode_symbol(Profile p, size_t cell_in_group, int symbol);

// Decoder-side calibration derived from the 8 sampled strip cells.
struct Calibration {
    bool valid = false;
    bool luma = false;
    double y[4];      // luma profiles: Y(C0), Y(C5), Y(C6), Y(C1)
    double ch[3][4];  // rgb profiles: measured C0,C5,C6,C1 per channel
    double hbin[3];   // rgb 1-bit ceiling: 0.5*(white + primary) per channel
    static Calibration make(const CellRGB strip[8], Profile p);
};

// Demodulate one data cell to its symbol value; -1 if calibration invalid.
int demod_symbol(Profile p, const Calibration &cal, const CellRGB &cell);

// Exact full-range BT.709 pixel conversion (encode side).
struct PixelYUV {
    std::uint8_t y, cb, cr;
};
PixelYUV rgb_to_yuv709full(std::uint8_t r, std::uint8_t g, std::uint8_t b);

// Exact inverse (decode side), returns clamped RGB.
CellRGB yuv709full_to_rgb(std::uint8_t y, std::uint8_t cb, std::uint8_t cr);

// BT.709 luma of a cell (calibration/decoding helper).
double luma709(const CellRGB &c);

} // namespace vhsfs
