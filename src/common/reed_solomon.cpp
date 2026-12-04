// SPDX-License-Identifier: GPL-3.0-or-later
#include "vhsfs/reed_solomon.hpp"

#include <cstring>
#include <map>
#include <vector>

namespace vhsfs {

namespace {

constexpr int kFullN = 255;

// Exponent/log tables; g_exp is doubled modulo 0x11d and extended to
// 512 entries so that addition of logs never wraps.
std::uint8_t g_exp_tbl[512];
std::uint8_t g_log_tbl[256];
bool g_tables_ready = false;

void gf_init() {
    int x = 1;
    for (int i = 0; i < kFullN; ++i) {
        g_exp_tbl[i] = static_cast<std::uint8_t>(x);
        g_log_tbl[x] = static_cast<std::uint8_t>(i);
        x <<= 1;
        if (x & 0x100)
            x ^= 0x11d;
    }
    for (int i = kFullN; i < 512; ++i)
        g_exp_tbl[i] = g_exp_tbl[i - kFullN];
    g_tables_ready = true;
}

std::uint8_t gf_pow(int e) {
    if (!g_tables_ready)
        gf_init();
    return g_exp_tbl[((e % kFullN) + kFullN) % kFullN];
}

// Generator polynomial g(x) = prod_{i=1}^{parity} (x + a^i),
// coefficients low-to-high, g[0..parity-1] (leading 1 implicit).
const std::vector<std::uint8_t> &gen_poly(size_t parity) {
    static const std::map<size_t, std::vector<std::uint8_t>> cache = [] {
        std::map<size_t, std::vector<std::uint8_t>> m;
        for (size_t p = 2; p <= 128; p += 2) {
            std::vector<std::uint8_t> g(1, 1);
            for (size_t i = 1; i <= p; ++i) {
                // multiply by (x + a^i)
                std::vector<std::uint8_t> ng(g.size() + 1, 0);
                for (size_t j = 0; j < g.size(); ++j) {
                    ng[j + 1] ^= g[j];  // x * g
                    ng[j] ^= gf_mul(g[j], gf_pow(static_cast<int>(i)));
                }
                g = std::move(ng);
            }
            g.pop_back(); // drop leading 1 (implicit)
            m.emplace(p, std::move(g));
        }
        return m;
    }();
    return cache.at(parity);
}

// x^e for a base x (e < 255); x = 0 gives 1 for e = 0 else 0.
std::uint8_t gf_pow_u(std::uint8_t x, size_t e) {
    if (e == 0)
        return 1;
    if (x == 0)
        return 0;
    if (!g_tables_ready)
        gf_init();
    return g_exp_tbl[(static_cast<int>(g_log_tbl[x]) *
                       static_cast<int>(e)) % kFullN];
}

// Evaluate poly c[0..deg] at x (Horner); c[0] is the coefficient of
// x^deg, i.e. the array is ordered highest power first (matching the
// systematic codeword layout used by rs_encode).
std::uint8_t poly_eval(const std::uint8_t *c, size_t deg, std::uint8_t x) {
    std::uint8_t acc = c[0];
    for (size_t i = 1; i <= deg; ++i)
        acc = gf_mul(acc, x) ^ c[i];
    return acc;
}

} // namespace

std::uint8_t gf_mul(std::uint8_t a, std::uint8_t b) {
    if (a == 0 || b == 0)
        return 0;
    if (!g_tables_ready)
        gf_init();
    return g_exp_tbl[static_cast<int>(g_log_tbl[a]) +
                     static_cast<int>(g_log_tbl[b])];
}

std::uint8_t gf_inv(std::uint8_t a) {
    if (a == 0)
        return 0;
    if (!g_tables_ready)
        gf_init();
    return g_exp_tbl[kFullN - g_log_tbl[a]];
}

void rs_encode(const std::uint8_t *data, size_t k, size_t n,
               std::uint8_t *cw) {
    const size_t parity = n - k;
    if (data != cw)
        std::memcpy(cw, data, k);
    if (parity == 0)
        return;
    if (parity > 128 || parity % 2 != 0)
        return; // caller bug; leave zeroed parity
    if (!g_tables_ready)
        gf_init();

    // Systematic encode via polynomial long division: the parity is the
    // remainder of (message shifted up by parity positions) divided by
    // g(x). The full-length working array holds the message at
    // [255-n .. 255-parity); the leading zeros and the parity region
    // [255-parity .. 254] start at zero and accumulate the remainder.
    std::vector<std::uint8_t> f(kFullN, 0);
    std::memcpy(f.data() + (kFullN - n), data, k);
    const auto &g = gen_poly(parity);
    for (size_t i = 0; i + parity < kFullN; ++i) {
        const std::uint8_t factor = f[i];
        if (factor == 0)
            continue;
        // g is stored low-to-high (leading 1 implicit); the j-th step
        // cancels f[i] and spreads factor * g over f[i+1 .. i+parity].
        for (size_t j = 1; j <= parity; ++j)
            f[i + j] ^= gf_mul(factor, g[parity - j]);
    }
    std::memcpy(cw + k, f.data() + (kFullN - parity), parity);
}

int rs_decode(const std::uint8_t *cw, size_t n, size_t parity,
              std::uint8_t *out) {
    if (cw != out)
        std::memcpy(out, cw, n);
    if (parity == 0)
        return 0;
    if (parity > 128 || parity % 2 != 0)
        return -1;
    if (!g_tables_ready)
        gf_init();

    const size_t t = parity / 2;
    // Lift to full length (leading zeros).
    std::vector<std::uint8_t> f(kFullN, 0);
    std::memcpy(f.data() + (kFullN - n), out, n);

    // Syndromes S[j] = f(a^(1+j)).
    std::vector<std::uint8_t> s(parity);
    bool any = false;
    for (size_t j = 0; j < parity; ++j) {
        s[j] = poly_eval(f.data(), kFullN - 1, gf_pow(static_cast<int>(1 + j)));
        any = any || s[j] != 0;
    }
    if (!any)
        return 0;

    // Berlekamp-Massey: locator Lambda(x) = 1 + sum_{i=1..L} C[i] x^i.
    std::vector<std::uint8_t> c(t + 1, 0), b(t + 1, 0), tmp(t + 1, 0);
    c[0] = b[0] = 1;
    size_t L = 0, m = 1;
    std::uint8_t bval = 1;
    for (size_t r = 0; r < parity; ++r) {
        std::uint8_t d = s[r];
        for (size_t i = 1; i <= L; ++i)
            d ^= gf_mul(c[i], s[r - i]);
        if (d == 0) {
            ++m;
            continue;
        }
        tmp = c;
        const std::uint8_t coef = gf_mul(d, gf_inv(bval));
        for (size_t i = m; i <= t; ++i)
            c[i] ^= gf_mul(coef, b[i - m]);
        if (2 * L <= r) {
            L = r + 1 - L;
            b = tmp;
            bval = d;
            m = 1;
        } else {
            ++m;
        }
    }
    if (L > t)
        return -1;

    // Chien search: an error at array position pos carries the
    // coefficient of x^(254-pos), so its locator root is at
    // x = a^-(254-pos) = a^(pos-254). Only shortened positions in
    // [255-n .. 254] can hold errors.
    const size_t pos_min = kFullN - n;
    std::vector<size_t> positions;
    for (size_t pos = pos_min; pos < kFullN; ++pos) {
        // Lambda(a^(pos-254))
        std::uint8_t x = gf_pow(static_cast<int>(pos) - (kFullN - 1));
        std::uint8_t acc = 0;
        for (int i = static_cast<int>(L); i >= 0; --i)
            acc = gf_mul(acc, x) ^ c[static_cast<size_t>(i)];
        if (acc == 0)
            positions.push_back(pos);
    }
    if (positions.size() != L)
        return -1;

    // Omega(x) = S(x) * Lambda(x) mod x^parity.
    std::vector<std::uint8_t> omega(parity, 0);
    for (size_t i = 0; i < parity && i < s.size(); ++i)
        for (size_t j = 0; j <= L; ++j)
            if (i + j < parity)
                omega[i + j] ^= gf_mul(s[i], c[j]);

    // Forney: e[pos] = Omega(X^-1) / Lambda'(X^-1) with X = a^(254-pos)
    // (FCR = 1, so the scaling factor X^(1-FCR) is 1). In char 2 the
    // derivative keeps only odd-index terms, each with coefficient 1
    // (the integer index reduces mod 2), so no extra factor of i.
    for (size_t pos : positions) {
        const std::uint8_t x = gf_pow(static_cast<int>(pos) - (kFullN - 1));
        // Lambda'(x) = sum_{i odd} c[i] x^(i-1)
        std::uint8_t lprime = 0;
        for (size_t i = 1; i <= L; i += 2)
            lprime ^= gf_mul(c[i], gf_pow_u(x, i - 1));
        std::uint8_t o = 0;
        for (size_t i = parity; i-- > 0;)
            o = gf_mul(o, x) ^ omega[i];
        const std::uint8_t e = gf_mul(o, gf_inv(lprime));
        f[pos] ^= e;
    }

    // Final validation: every syndrome must now evaluate to zero.
    for (size_t j = 0; j < parity; ++j) {
        if (poly_eval(f.data(), kFullN - 1,
                      gf_pow(static_cast<int>(1 + j))) != 0)
            return -1;
    }

    std::memcpy(out, f.data() + (kFullN - n), n);
    return static_cast<int>(positions.size());
}

size_t rs_plan_split(size_t c_raw, std::vector<size_t> *n_per) {
    n_per->clear();
    if (c_raw == 0)
        return 0;
    const size_t M = (c_raw + 254) / 255;
    const size_t base = c_raw / M;
    const size_t r = c_raw % M;
    n_per->resize(M);
    for (size_t i = 0; i < M; ++i)
        (*n_per)[i] = base + (i < r ? 1 : 0);
    return M;
}

namespace {
std::vector<size_t> block_offsets(size_t m, const size_t *n) {
    std::vector<size_t> off(m, 0);
    for (size_t i = 1; i < m; ++i)
        off[i] = off[i - 1] + n[i - 1];
    return off;
}
} // namespace

void rs_interleave(const std::uint8_t *cw, size_t m, const size_t *n,
                   std::uint8_t *out) {
    if (m == 0)
        return;
    const size_t n0 = n[0];
    const std::vector<size_t> off = block_offsets(m, n);
    size_t o = 0;
    for (size_t j = 0; j < n0; ++j)
        for (size_t i = 0; i < m; ++i)
            if (j < n[i])
                out[o++] = cw[off[i] + j];
}

void rs_deinterleave(const std::uint8_t *in, size_t m, const size_t *n,
                     std::uint8_t *cw) {
    if (m == 0)
        return;
    const size_t n0 = n[0];
    const std::vector<size_t> off = block_offsets(m, n);
    size_t iin = 0;
    for (size_t j = 0; j < n0; ++j)
        for (size_t i = 0; i < m; ++i)
            if (j < n[i])
                cw[off[i] + j] = in[iin++];
}

} // namespace vhsfs
