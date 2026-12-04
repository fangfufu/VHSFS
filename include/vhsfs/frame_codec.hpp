// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-level codec: bootstrap superblock frames and data frames,
// including calibration, modulation and balanced interleaved RS FEC.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vhsfs/format.hpp"
#include "vhsfs/modulation.hpp"

namespace vhsfs {

// Geometry and FEC plan shared by the encoder and the decoder, derived
// from the SuperblockHeader fields (PLANNING.md sections 3.4, 4.2).
struct FrameGrid {
    int width = 0; // encode_width in pixels
    int height = 0; // encode_height in pixels
    int cell = 16; // cell pixel size B
    int gw = 0; // grid columns = width / B
    int gh = 0; // grid rows = height / B
    int cells = 0; // gw * gh
    int data_cells = 0; // cells - 8 (strip)
    Profile profile = Profile::RGB111;
    int parity = 32; // P, even, 0..128
    size_t c_raw = 0; // raw bytes per frame
    size_t m = 0; // codeword count ceil(c_raw / 255)
    std::vector<size_t> n_per; // block lengths, m entries
    size_t k_total = 0; // c_raw - m * P
    size_t max_payload = 0; // k_total - 20

    static FrameGrid make(int width, int height, int cell, Profile profile,
                          int parity);
};

// Render the 32x18 BW1 bootstrap grid (PLANNING.md section 4.1) onto a
// packed RGB24 canvas of width*height pixels. `hdr` must already carry
// a valid header_crc32. The canvas is zero-filled first.
void render_bootstrap(int width, int height, const SuperblockHeader &hdr,
                      std::uint8_t *rgb);

// Recognise and decode a bootstrap frame from a decoded RGB24 frame of
// dec_w x dec_h pixels (any resolution, proportional cell mapping).
// Checks the combined 64-bit sync within Hamming distance 6, demodulates
// the 64 payload bytes, runs RS(64,32) and validates the header.
// Returns the number of bytes corrected by RS, or -1 if the frame is
// not a valid bootstrap frame.
int decode_bootstrap(const std::uint8_t *rgb, int dec_w, int dec_h,
                     SuperblockHeader *out);

// Encode one data frame into a packed RGB24 canvas of width*height
// pixels: DataFrameHeader + `payload` (0 <= len <= max_payload) is
// zero-padded to k_total, split, RS-encoded, interleaved and modulated.
// `eof` sets the header EOF flag, `offset` is the SquashFS byte offset.
size_t encode_data_frame(const FrameGrid &g, const std::uint8_t *payload,
                         size_t len, bool eof, std::uint64_t offset,
                         std::uint8_t *rgb);

struct DecodedFrame {
    DataFrameHeader hdr;
    bool is_bootstrap = false;
    bool valid = false; // magic + CRC ok (after FEC)
    bool uncorrectable = false; // FEC reported > t errors in some block
    int corrected = 0; // total RS-corrected bytes across blocks
    std::vector<std::uint8_t> payload; // data_length bytes
};

// Decode a data frame from a decoded RGB24 frame of dec_w x dec_h
// pixels. Calibrates from the 8-cell strip, demodulates c_raw bytes,
// deinterleaves, RS-decodes each block and validates the header.
DecodedFrame decode_data_frame(const FrameGrid &g,
                               const std::uint8_t *rgb, int dec_w,
                               int dec_h);

} // namespace vhsfs
