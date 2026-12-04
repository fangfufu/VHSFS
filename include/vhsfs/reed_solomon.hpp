// SPDX-License-Identifier: GPL-3.0-or-later
// Self-contained Reed-Solomon codec over GF(2^8).
//
// Parameters (PLANNING.md section 4.2): primitive polynomial
// p(x) = x^8+x^4+x^3+x^2+1 (0x11d), primitive element alpha = 2,
// first consecutive root FCR = 1. Full RS(255, 255-2t) is shortened to
// any n <= 255 with even parity 2t <= 128 by prepending zero bytes,
// which preserves error-correcting strength.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vhsfs {

// GF(2^8) helpers (poly 0x11d, alpha = 2). gf_mul(0, x) = 0;
// gf_inv(0) is 0 (undefined, never queried in practice).
std::uint8_t gf_mul(std::uint8_t a, std::uint8_t b);
std::uint8_t gf_inv(std::uint8_t a);

// Systematic encode: `cw` (n bytes) = k data bytes followed by
// `n - k` parity bytes. Requires 1 <= n <= 255 and (n - k) even,
// in [2, 128], or (n - k) == 0 (identity copy).
void rs_encode(const std::uint8_t *data, size_t k, size_t n,
               std::uint8_t *cw);

// Decode an n-byte codeword with `parity` parity bytes (even, 0..128).
// Corrects in place: up to parity/2 arbitrary byte errors per codeword.
// Returns the number of corrected bytes, or -1 if uncorrectable
// (out is then unmodified). out may alias cw.
int rs_decode(const std::uint8_t *cw, size_t n, size_t parity,
              std::uint8_t *out);

// Balanced split of c_raw bytes into M = ceil(c_raw/255) blocks:
// n_base = c_raw/M, r = c_raw%M, blocks 0..r-1 get n_base+1 bytes,
// the rest n_base. Fills *n_per with M entries and returns M.
size_t rs_plan_split(size_t c_raw, std::vector<size_t> *n_per);

// Column interleave of M codewords stored contiguously in block order
// (block i occupies n[i] bytes at offset n[0]+...+n[i-1]). Emits byte
// (i, j) order: for j: for i: if j < n_i emit cw[i][j].
void rs_interleave(const std::uint8_t *cw, size_t m, const size_t *n,
                   std::uint8_t *out);
// Inverse of rs_interleave (same layout).
void rs_deinterleave(const std::uint8_t *in, size_t m, const size_t *n,
                     std::uint8_t *cw);

} // namespace vhsfs
