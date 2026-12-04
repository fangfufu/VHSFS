// SPDX-License-Identifier: GPL-3.0-or-later
#include "vhsfs/frame_codec.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "vhsfs/reed_solomon.hpp"

namespace vhsfs {

namespace {

constexpr int kBootRows = 18;
constexpr int kBootCols = 32;
constexpr uint8_t kSyncRow[4] = {0xE3, 0xAA, 0xAA, 0xA7};
constexpr int kSyncHammingTol = 6;

// Mean of the central 50% x 50% core of [x0,x1) x [y0,y1), falling
// back to the centre 2x2 on very small cells (PLANNING.md 3.2).
CellRGB sample_core(const std::uint8_t *rgb, int frame_w, int x0, int x1,
                    int y0, int y1) {
    const int w = x1 - x0, h = y1 - y0;
    int ix0 = x0 + w / 4, ix1 = x0 + 3 * w / 4;
    int iy0 = y0 + h / 4, iy1 = y0 + 3 * h / 4;
    if (ix1 - ix0 < 2) {
        ix0 = x0 + (w - 2) / 2;
        ix1 = ix0 + 2;
    }
    if (iy1 - iy0 < 2) {
        iy0 = y0 + (h - 2) / 2;
        iy1 = iy0 + 2;
    }
    std::int64_t sr = 0, sg = 0, sb = 0;
    for (int y = iy0; y < iy1; ++y) {
        const std::uint8_t *p =
            rgb + static_cast<std::size_t>(y) * frame_w * 3 +
            static_cast<std::size_t>(ix0) * 3;
        for (int x = ix0; x < ix1; ++x) {
            sr += p[0];
            sg += p[1];
            sb += p[2];
            p += 3;
        }
    }
    const std::int64_t n = static_cast<std::int64_t>(ix1 - ix0) * (iy1 - iy0);
    auto r8 = [n](std::int64_t v) {
        return static_cast<std::uint8_t>((v + n / 2) / n);
    };
    return CellRGB{r8(sr), r8(sg), r8(sb)};
}

// B-cell grid cell (c, r) of the encode canvas, mapped proportionally
// onto the decoded frame (PLANNING.md 3.1).
void cell_rect(const FrameGrid &g, int dec_w, int dec_h, int c, int r,
               int *x0, int *x1, int *y0, int *y1) {
    *x0 = static_cast<int>(
        (static_cast<std::int64_t>(c) * g.cell * dec_w) / g.width);
    *x1 = static_cast<int>((static_cast<std::int64_t>(c + 1) * g.cell *
                            dec_w) /
                           g.width);
    *y0 = static_cast<int>(
        (static_cast<std::int64_t>(r) * g.cell * dec_h) / g.height);
    *y1 = static_cast<int>((static_cast<std::int64_t>(r + 1) * g.cell *
                            dec_h) /
                           g.height);
}

void paint_cell(std::uint8_t *rgb, int frame_w, int B, int c, int r,
                const CellRGB &col) {
    for (int y = r * B; y < (r + 1) * B; ++y) {
        std::uint8_t *p =
            rgb + static_cast<std::size_t>(y) * frame_w * 3 +
            static_cast<std::size_t>(c) * B * 3;
        for (int x = 0; x < B; ++x) {
            p[0] = col.r;
            p[1] = col.g;
            p[2] = col.b;
            p += 3;
        }
    }
}

int sync_bit(const uint8_t row0[4], int c, bool invert) {
    const int b = (row0[c / 8] >> (7 - c % 8)) & 1;
    return invert ? b ^ 1 : b;
}

} // namespace

FrameGrid FrameGrid::make(int width, int height, int cell, Profile profile,
                          int parity) {
    FrameGrid g;
    g.width = width;
    g.height = height;
    g.cell = cell;
    g.gw = width / cell;
    g.gh = height / cell;
    g.cells = g.gw * g.gh;
    g.data_cells = g.cells - 8;
    g.profile = profile;
    g.parity = parity;
    g.c_raw = raw_bytes_per_frame(g.gw, g.gh, profile);
    if (g.c_raw == 0)
        return g;
    if (parity > 0) {
        g.m = rs_plan_split(g.c_raw, &g.n_per);
    } else {
        // ECC disabled: a single "block" of the whole frame.
        g.m = 1;
        g.n_per = {g.c_raw};
    }
    g.k_total = g.c_raw - g.m * static_cast<size_t>(parity);
    g.max_payload = g.k_total >= 20 ? g.k_total - 20 : 0;
    return g;
}

void render_bootstrap(int width, int height, const SuperblockHeader &hdr,
                      std::uint8_t *rgb) {
    std::memset(rgb, 0, static_cast<size_t>(width) * height * 3);
    uint8_t bytes[64];
    hdr.serialise(bytes); // 0..31
    rs_encode(bytes, 32, 64, bytes); // 32..63 = RS(64,32) parity
    for (int r = 0; r < kBootRows; ++r) {
        for (int c = 0; c < kBootCols; ++c) {
            const int bit =
                (r == 0) ? sync_bit(kSyncRow, c, false)
                : (r == kBootRows - 1)
                    ? sync_bit(kSyncRow, c, true)
                    : (bytes[(r - 1) * 4 + c / 8] >> (7 - c % 8)) & 1;
            if (!bit)
                continue;
            const int x0 = c * width / kBootCols;
            const int x1 = (c + 1) * width / kBootCols;
            const int y0 = r * height / kBootRows;
            const int y1 = (r + 1) * height / kBootRows;
            for (int y = y0; y < y1; ++y) {
                std::uint8_t *p =
                    rgb + static_cast<std::size_t>(y) * width * 3 +
                    static_cast<std::size_t>(x0) * 3;
                for (int x = x0; x < x1; ++x) {
                    p[0] = p[1] = p[2] = 255;
                    p += 3;
                }
            }
        }
    }
}

int decode_bootstrap(const std::uint8_t *rgb, int dec_w, int dec_h,
                     SuperblockHeader *out) {
    double yv[kBootRows][kBootCols];
    for (int r = 0; r < kBootRows; ++r) {
        for (int c = 0; c < kBootCols; ++c) {
            const int x0 = c * dec_w / kBootCols;
            const int x1 = (c + 1) * dec_w / kBootCols;
            const int y0 = r * dec_h / kBootRows;
            const int y1 = (r + 1) * dec_h / kBootRows;
            yv[r][c] = luma709(sample_core(rgb, dec_w, x0, x1, y0, y1));
        }
    }
    // Black/white reference cells in row 0 give the BW1 threshold.
    const double blk = 0.5 * (yv[0][4] + yv[0][5]);
    const double wht = 0.5 * (yv[0][6] + yv[0][7]);
    if (wht - blk < 16.0)
        return -1;
    const double T = 0.5 * (blk + wht);

    int dist = 0;
    for (int c = 0; c < kBootCols; ++c) {
        const int got0 = yv[0][c] > T ? 1 : 0;
        const int got17 = yv[kBootRows - 1][c] > T ? 1 : 0;
        dist += got0 ^ sync_bit(kSyncRow, c, false);
        dist += got17 ^ sync_bit(kSyncRow, c, true);
    }
    if (dist > kSyncHammingTol)
        return -1;

    uint8_t bytes[64];
    for (int b = 0; b < 64; ++b) {
        const int r = 1 + b / 4, col = (b % 4) * 8;
        uint8_t v = 0;
        for (int j = 0; j < 8; ++j)
            v = static_cast<uint8_t>((v << 1) |
                                     (yv[r][col + j] > T ? 1 : 0));
        bytes[b] = v;
    }
    const int fixed = rs_decode(bytes, 64, 32, bytes);
    if (fixed < 0)
        return -1;
    if (!SuperblockHeader::deserialise(bytes, out))
        return -1;
    return fixed;
}

size_t encode_data_frame(const FrameGrid &g, const std::uint8_t *payload,
                         size_t len, bool eof, std::uint64_t offset,
                         std::uint8_t *rgb) {
    // 1. Logical buffer: header + payload, zero-padded to k_total.
    std::vector<uint8_t> buf(g.k_total, 0);
    DataFrameHeader hdr;
    hdr.flags = eof ? 1 : 0;
    hdr.data_length = static_cast<std::uint32_t>(len);
    hdr.data_offset = offset;
    hdr.set_crc(payload, len);
    hdr.serialise(buf.data());
    std::memcpy(buf.data() + DataFrameHeader::kSize, payload, len);

    // 2. Balanced split + per-block RS encode.
    std::vector<uint8_t> cw(g.c_raw, 0);
    size_t doff = 0, coff = 0;
    for (size_t i = 0; i < g.m; ++i) {
        const size_t n = g.n_per[i];
        const size_t k = n - static_cast<size_t>(g.parity);
        rs_encode(buf.data() + doff, k, n, cw.data() + coff);
        doff += k;
        coff += n;
    }

    // 3. Column interleave onto screen order.
    std::vector<uint8_t> raw(g.c_raw, 0);
    rs_interleave(cw.data(), g.m, g.n_per.data(), raw.data());

    // 4. Modulate: black canvas, calibration strip, data groups.
    std::memset(rgb, 0, static_cast<size_t>(g.width) * g.height * 3);
    CellRGB refs[8];
    calibration_strip_rgb(refs);
    for (int c = 0; c < 8; ++c)
        paint_cell(rgb, g.width, g.cell, c, 0, refs[c]);
    const ProfileInfo &pi = profile_info(g.profile);
    const size_t groups = g.data_cells / pi.cells_per_group;
    for (size_t gi = 0; gi < groups; ++gi) {
        std::uint32_t word = 0;
        switch (g.profile) {
        case Profile::BW1:
        case Profile::GREY2:
        case Profile::RGB332:
            word = raw[gi];
            break;
        case Profile::RGB111:
        case Profile::RGB222:
            word = (static_cast<std::uint32_t>(raw[gi * 3]) << 16) |
                   (static_cast<std::uint32_t>(raw[gi * 3 + 1]) << 8) |
                   raw[gi * 3 + 2];
            break;
        }
        for (int j = 0; j < pi.cells_per_group; ++j) {
            int sym;
            switch (g.profile) {
            case Profile::BW1:
                sym = (word >> (7 - j)) & 1;
                break;
            case Profile::GREY2:
                sym = (word >> (6 - 2 * j)) & 3;
                break;
            case Profile::RGB111:
                sym = (word >> (21 - 3 * j)) & 7;
                break;
            case Profile::RGB222:
                sym = (word >> (18 - 6 * j)) & 0x3F;
                break;
            case Profile::RGB332:
                sym = word;
                break;
            default:
                sym = 0;
                break;
            }
            const size_t phys = 8 + gi * pi.cells_per_group + j;
            const CellRGB col = encode_symbol(g.profile, j, sym);
            paint_cell(rgb, g.width, g.cell, phys % g.gw, phys / g.gw, col);
        }
    }
    return len;
}

DecodedFrame decode_data_frame(const FrameGrid &g, const std::uint8_t *rgb,
                               int dec_w, int dec_h) {
    DecodedFrame df;
    // 1. Per-frame calibration from the 8-cell strip.
    CellRGB strip[8];
    for (int c = 0; c < 8; ++c) {
        int x0, x1, y0, y1;
        cell_rect(g, dec_w, dec_h, c, 0, &x0, &x1, &y0, &y1);
        strip[c] = sample_core(rgb, dec_w, x0, x1, y0, y1);
    }
    const Calibration cal = Calibration::make(strip, g.profile);
    if (!cal.valid)
        return df;

    // 2. Demodulate every data cell into raw bytes.
    std::vector<uint8_t> raw(g.c_raw, 0);
    const ProfileInfo &pi = profile_info(g.profile);
    const size_t groups = g.data_cells / pi.cells_per_group;
    for (size_t gi = 0; gi < groups; ++gi) {
        int sym[8];
        for (int j = 0; j < pi.cells_per_group; ++j) {
            const size_t phys = 8 + gi * pi.cells_per_group + j;
            int x0, x1, y0, y1;
            cell_rect(g, dec_w, dec_h, phys % g.gw, phys / g.gw, &x0, &x1,
                      &y0, &y1);
            sym[j] =
                demod_symbol(g.profile, cal, sample_core(rgb, dec_w, x0, x1,
                                                         y0, y1));
            if (sym[j] < 0)
                return df;
        }
        switch (g.profile) {
        case Profile::BW1: {
            uint8_t b = 0;
            for (int j = 0; j < 8; ++j)
                b = static_cast<uint8_t>((b << 1) | (sym[j] & 1));
            raw[gi] = b;
            break;
        }
        case Profile::GREY2: {
            uint8_t b = 0;
            for (int j = 0; j < 4; ++j)
                b = static_cast<uint8_t>((b << 2) | (sym[j] & 3));
            raw[gi] = b;
            break;
        }
        case Profile::RGB111:
        case Profile::RGB222: {
            const int per = (g.profile == Profile::RGB111) ? 3 : 6;
            const int cells = (g.profile == Profile::RGB111) ? 8 : 4;
            std::uint32_t w = 0;
            for (int j = 0; j < cells; ++j)
                w = (w << per) | static_cast<std::uint32_t>(sym[j]);
            raw[gi * 3 + 0] = static_cast<uint8_t>(w >> 16);
            raw[gi * 3 + 1] = static_cast<uint8_t>(w >> 8);
            raw[gi * 3 + 2] = static_cast<uint8_t>(w);
            break;
        }
        case Profile::RGB332:
            raw[gi] = static_cast<uint8_t>(sym[0]);
            break;
        }
    }

    // 3. Deinterleave + per-block RS decode.
    std::vector<uint8_t> cw(g.c_raw, 0);
    rs_deinterleave(raw.data(), g.m, g.n_per.data(), cw.data());
    std::vector<uint8_t> buf(g.k_total, 0);
    size_t coff = 0, doff = 0;
    for (size_t i = 0; i < g.m; ++i) {
        const size_t n = g.n_per[i];
        const size_t k = n - static_cast<size_t>(g.parity);
        const int fixed =
            rs_decode(cw.data() + coff, n, static_cast<size_t>(g.parity),
                      cw.data() + coff);
        if (fixed < 0)
            df.uncorrectable = true;
        else
            df.corrected += fixed;
        std::memcpy(buf.data() + doff, cw.data() + coff, k);
        coff += n;
        doff += k;
    }

    // 4. Header + CRC validation, then expose the payload.
    DataFrameHeader::deserialise(buf.data(), &df.hdr);
    if (df.hdr.frame_magic != DataFrameHeader::kMagic)
        return df;
    if (df.hdr.data_length > g.max_payload)
        return df;
    if (!df.hdr.crc_ok(buf.data() + DataFrameHeader::kSize,
                       df.hdr.data_length))
        return df;
    df.payload.assign(buf.begin() + DataFrameHeader::kSize,
                      buf.begin() + DataFrameHeader::kSize +
                          df.hdr.data_length);
    df.valid = true;
    return df;
}

} // namespace vhsfs
