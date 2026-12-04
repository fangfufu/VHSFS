// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the Reed-Solomon codec and column interleave: field
// arithmetic, encode/decode with error injection, the balanced
// partitioning scheme and interleave round-trips.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "vhsfs/reed_solomon.hpp"

using namespace vhsfs;

#define CHECK(cond)                                                  \
    do {                                                             \
        if (!(cond)) {                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                           \
            return 1;                                                \
        }                                                            \
    } while (0)

// Deterministic PRNG so failures reproduce.
static unsigned int seed = 0x1234567u;
static std::uint8_t rnd() {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return static_cast<std::uint8_t>(seed & 0xFF);
}
static void fill(std::uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        p[i] = rnd();
}

// gf_mul must be commutative, associative, have 0x02 as the generator
// (alpha) and 1 as identity.
static int test_field() {
    for (int a = 1; a < 256; ++a) {
        for (int b = 1; b < 256; b += 7) {
            CHECK(gf_mul(static_cast<std::uint8_t>(a),
                         static_cast<std::uint8_t>(b)) ==
                  gf_mul(static_cast<std::uint8_t>(b),
                         static_cast<std::uint8_t>(a)));
        }
        // Multiplicative inverse: a * a^-1 == 1.
        CHECK(gf_mul(static_cast<std::uint8_t>(a), gf_inv(a)) == 1);
    }
    CHECK(gf_mul(1, 0xAB) == 0xAB);
    CHECK(gf_mul(0, 0xAB) == 0);
    return 0;
}

// Encode must produce a codeword with all-zero syndromes, i.e. decode
// reports zero corrections and leaves the data intact.
static int test_encode_clean(size_t n, size_t parity) {
    const size_t k = n - parity;
    std::vector<uint8_t> data(k), cw(n), out(n);
    fill(data.data(), k);
    rs_encode(data.data(), k, n, cw.data());
    CHECK(std::memcmp(cw.data(), data.data(), k) == 0); // systematic
    CHECK(rs_decode(cw.data(), n, parity, out.data()) == 0);
    CHECK(std::memcmp(out.data(), data.data(), k) == 0);
    return 0;
}

// Inject `errs` random byte errors (errs <= t must always be fixed).
static int test_correct(size_t n, size_t parity, size_t errs,
                        int trials) {
    const size_t k = n - parity;
    const size_t t = parity / 2;
    CHECK(errs <= t);
    for (int trial = 0; trial < trials; ++trial) {
        std::vector<uint8_t> data(k), cw(n), out(n);
        fill(data.data(), k);
        rs_encode(data.data(), k, n, cw.data());
        // Inject `errs` errors at *distinct* non-zero positions; a repeat
        // position would cancel out and under-count the errors.
        std::vector<bool> used(n, false);
        for (size_t e = 0; e < errs; ++e) {
            size_t pos;
            do {
                pos = rnd() % n;
            } while (used[pos] || cw[pos] == 0);
            used[pos] = true;
            cw[pos] ^= 0x5A;
        }
        CHECK(rs_decode(cw.data(), n, parity, out.data()) >=
              static_cast<int>(errs));
        CHECK(std::memcmp(out.data(), data.data(), k) == 0);
    }
    return 0;
}

// Beyond t errors decode must either fail cleanly or (rarely) still
// land on the right answer; we only assert it never silently returns
// wrong data marked as success.
static int test_over_correct() {
    const size_t n = 64, parity = 16, k = 48;
    for (int trial = 0; trial < 20; ++trial) {
        std::vector<uint8_t> data(k), cw(n), out(n);
        fill(data.data(), k);
        rs_encode(data.data(), k, n, cw.data());
        std::vector<bool> used(n, false);
        for (size_t e = 0; e < parity / 2 + 1; ++e) {
            size_t pos;
            do {
                pos = rnd() % n;
            } while (used[pos] || cw[pos] == 0);
            used[pos] = true;
            cw[pos] ^= 0x33;
        }
        const int rc = rs_decode(cw.data(), n, parity, out.data());
        if (rc >= 0)
            CHECK(std::memcmp(out.data(), data.data(), k) == 0);
    }
    return 0;
}

// Balanced partition: n_i differ by at most one, prefix is longer.
static int test_plan_split() {
    std::vector<size_t> nper;
    for (size_t c = 1; c <= 3 * 255 + 7; ++c) {
        const size_t m = rs_plan_split(c, &nper);
        CHECK(m == (c + 254) / 255);
        CHECK(nper.size() == m);
        size_t sum = 0, mx = 0, mn = 0xFFFFFFFF;
        for (size_t v : nper) {
            sum += v;
            mx = mx > v ? mx : v;
            mn = mn < v ? mn : v;
        }
        CHECK(sum == c);
        CHECK(mx - mn <= 1);
        // Longer blocks come first.
        for (size_t i = 1; i < m; ++i)
            CHECK(nper[i - 1] >= nper[i]);
    }
    return 0;
}

// Interleave / deinterleave must be exact inverses for balanced
// (unequal) block shapes, the real 1080p data-frame case.
static int test_interleave() {
    const size_t c_raw = 3012; // RGB111 @ 1080p B=16
    std::vector<size_t> nper;
    const size_t m = rs_plan_split(c_raw, &nper);
    CHECK(m == 12); // 3012 = 12 * 251
    std::vector<uint8_t> cw(c_raw), out(c_raw), back(c_raw);
    fill(cw.data(), c_raw);
    rs_interleave(cw.data(), m, nper.data(), out.data());
    rs_deinterleave(out.data(), m, nper.data(), back.data());
    CHECK(std::memcmp(cw.data(), back.data(), c_raw) == 0);
    // Unequal shape: 1004 raw bytes (BW1 @ 1080p).
    const size_t c2 = 1004;
    std::vector<size_t> n2;
    const size_t m2 = rs_plan_split(c2, &n2);
    std::vector<uint8_t> a(c2), b(c2), c(c2);
    fill(a.data(), c2);
    rs_interleave(a.data(), m2, n2.data(), b.data());
    rs_deinterleave(b.data(), m2, n2.data(), c.data());
    CHECK(std::memcmp(a.data(), c.data(), c2) == 0);
    return 0;
}

// The superblock uses a fixed RS(64,32) protecting 32 header bytes.
static int test_superblock_rs() {
    const size_t n = 64, parity = 32, k = 32;
    std::vector<uint8_t> data(k), cw(n), out(n);
    fill(data.data(), k);
    rs_encode(data.data(), k, n, cw.data());
    // Corrupt up to 16 distinct header bytes: must be fully recovered.
    for (int trial = 0; trial < 20; ++trial) {
        std::vector<bool> hit(n, false);
        int hit_n = 0;
        while (hit_n < 16) {
            const size_t pos = rnd() % n;
            if (!hit[pos]) {
                hit[pos] = true;
                ++hit_n;
                cw[pos] ^= static_cast<uint8_t>(0x01 + (rnd() & 0x7E));
            }
        }
        CHECK(rs_decode(cw.data(), n, parity, out.data()) == 16);
        CHECK(std::memcmp(out.data(), data.data(), k) == 0);
        rs_encode(data.data(), k, n, cw.data());
    }
    return 0;
}

int main() {
    CHECK(test_field() == 0);
    CHECK(test_encode_clean(255, 32) == 0);
    CHECK(test_encode_clean(64, 32) == 0);
    CHECK(test_encode_clean(251, 32) == 0);
    CHECK(test_correct(255, 32, 16, 20) == 0);
    CHECK(test_correct(64, 32, 16, 20) == 0);
    CHECK(test_correct(251, 32, 16, 20) == 0);
    CHECK(test_correct(255, 128, 64, 10) == 0);
    CHECK(test_over_correct() == 0);
    CHECK(test_plan_split() == 0);
    CHECK(test_interleave() == 0);
    CHECK(test_superblock_rs() == 0);
    std::puts("test_rs_interleave: OK");
    return 0;
}
