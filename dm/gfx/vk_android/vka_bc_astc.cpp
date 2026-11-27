#include "vka_bc_decode.h"
#include "bc_decoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

// ---------- ASTC 4x4 bit-packing & lookup tables (Khronos Data Format / ASTC spec) ----------

struct QEnt {
    uint8_t trit;
    uint8_t m;
    uint8_t unq;
};

static std::once_flag g_init_flag;
static uint8_t g_trit5_to_T[243];
static QEnt g_q48[256];     // range 14: TRIT + 4 bits (0..47)
static QEnt g_q192[256];    // range 20: TRIT + 6 bits (0..191)
static uint16_t g_mask_to_part2[65536]; // bit 15 = polarity swap (1 => seed assigns 1 to mask, 0 to ~mask), 0xFFFF = none

static inline void decode_trit_byte(uint32_t T, uint8_t t[5]) {
    uint32_t C = 0, z = 0;
    if (((T >> 2) & 7u) == 7u) {
        C = (((T >> 5) & 7u) << 2) | (T & 3u);
        z = 2u;
        t[3] = 2u;
    } else {
        C = T & 0x1Fu;
        if (((T >> 5) & 3u) == 3u) {
            z = 2u;
            t[3] = (uint8_t)((T >> 7) & 1u);
        } else {
            z = (T >> 7) & 1u;
            t[3] = (uint8_t)((T >> 5) & 3u);
        }
    }
    if ((C & 3u) == 3u) {
        t[2] = 2u;
        t[1] = (uint8_t)((C >> 4) & 1u);
        t[0] = (uint8_t)((((C >> 3) & 1u) << 1) | (((C >> 2) & 1u) & ~((C >> 3) & 1u)));
    } else if (((C >> 2) & 3u) == 3u) {
        t[2] = 2u;
        t[1] = 2u;
        t[0] = (uint8_t)(C & 3u);
    } else {
        t[2] = (uint8_t)((C >> 4) & 1u);
        t[1] = (uint8_t)((C >> 2) & 3u);
        t[0] = (uint8_t)((((C >> 1) & 1u) << 1) | ((C & 1u) & ~((C >> 1) & 1u)));
    }
    t[4] = (uint8_t)z;
}

static inline uint8_t unquant_trit_val(uint32_t D, uint32_t bitval, uint32_t bitlen) {
    uint32_t A = (bitval & 1u) ? 511u : 0u;
    uint32_t B = 0u, C = 0u;
    if (bitlen == 4u) {
        C = 22u;
        uint32_t dcb = (bitval >> 1) & 7u;
        B = (dcb << 6) | dcb;
    } else {
        C = 5u;
        uint32_t fedcb = (bitval >> 1) & 0x1Fu;
        B = (fedcb << 4) | (fedcb >> 4);
    }
    uint32_t T = (D * C) + B;
    T ^= A;
    T = (A & 0x80u) | (T >> 2);
    return (uint8_t)T;
}

static inline uint32_t hash52(uint32_t p) {
    p ^= p >> 15;
    p -= p << 17;
    p += p << 7;
    p += p << 4;
    p ^= p >> 5;
    p += p << 16;
    p ^= p >> 7;
    p ^= p >> 3;
    p ^= p << 6;
    p ^= p >> 17;
    return p;
}

static inline uint32_t select_2d_part2(uint32_t seed, uint32_t x, uint32_t y) {
    x <<= 1;
    y <<= 1;
    seed += 1024u;
    uint32_t rnum = hash52(seed);
    uint32_t s[8];
    for (int i = 0; i < 8; i++) {
        s[i] = (rnum >> (4 * i)) & 0xFu;
        s[i] *= s[i];
    }
    uint32_t sh1 = (seed & 1u) ? ((seed & 2u) ? 4u : 5u) : 5u;
    uint32_t sh2 = (seed & 1u) ? 5u : ((seed & 2u) ? 4u : 5u);
    for (int i = 0; i < 8; i += 2) s[i] >>= sh1;
    for (int i = 1; i < 8; i += 2) s[i] >>= sh2;
    uint32_t a = (s[0] * x + s[1] * y + (rnum >> 14)) & 0x3Fu;
    uint32_t b = (s[2] * x + s[3] * y + (rnum >> 10)) & 0x3Fu;
    return a >= b ? 0u : 1u;
}

static void init_tables_once() {
    std::memset(g_trit5_to_T, 0xFF, sizeof(g_trit5_to_T));
    for (uint32_t T = 0; T < 256u; T++) {
        uint8_t t[5];
        decode_trit_byte(T, t);
        if (t[0] < 3u && t[1] < 3u && t[2] < 3u && t[3] < 3u && t[4] < 3u) {
            uint32_t idx = t[0] + 3u * t[1] + 9u * t[2] + 27u * t[3] + 81u * t[4];
            if (g_trit5_to_T[idx] == 0xFF) g_trit5_to_T[idx] = (uint8_t)T;
        }
    }

    QEnt lvl48[48];
    int n48 = 0;
    for (uint32_t d = 0; d < 3u; d++)
        for (uint32_t m = 0; m < 16u; m++)
            lvl48[n48++] = {(uint8_t)d, (uint8_t)m, unquant_trit_val(d, m, 4u)};
    for (int v = 0; v < 256; v++) {
        int best = 0, best_d = 1000;
        for (int i = 0; i < 48; i++) {
            int d = std::abs((int)lvl48[i].unq - v);
            if (d < best_d) { best_d = d; best = i; }
        }
        g_q48[v] = lvl48[best];
    }

    QEnt lvl192[192];
    int n192 = 0;
    for (uint32_t d = 0; d < 3u; d++)
        for (uint32_t m = 0; m < 64u; m++)
            lvl192[n192++] = {(uint8_t)d, (uint8_t)m, unquant_trit_val(d, m, 6u)};
    for (int v = 0; v < 256; v++) {
        int best = 0, best_d = 1000;
        for (int i = 0; i < 192; i++) {
            int d = std::abs((int)lvl192[i].unq - v);
            if (d < best_d) { best_d = d; best = i; }
        }
        g_q192[v] = lvl192[best];
    }

    std::memset(g_mask_to_part2, 0xFF, sizeof(g_mask_to_part2));
    for (uint32_t seed = 0; seed < 1024u; seed++) {
        uint16_t m = 0;
        for (uint32_t y = 0; y < 4u; y++)
            for (uint32_t x = 0; x < 4u; x++)
                if (select_2d_part2(seed, x, y)) m |= (uint16_t)(1u << (y * 4u + x));
        if (m == 0u || m == 0xFFFFu) continue;
        // Normal polarity: bit 1 in m corresponds to partition 1; 0 to partition 0.
        if (g_mask_to_part2[m] == 0xFFFFu) g_mask_to_part2[m] = (uint16_t)seed;
        uint16_t inv = (uint16_t)(m ^ 0xFFFFu);
        if (g_mask_to_part2[inv] == 0xFFFFu) g_mask_to_part2[inv] = (uint16_t)(seed | 0x8000u);
    }
}

static inline void ensure_tables() {
    std::call_once(g_init_flag, init_tables_once);
}

static inline uint64_t rbit64(uint64_t x) {
#if defined(__clang__)
    return __builtin_bitreverse64(x);
#else
    x = ((x & 0x5555555555555555ULL) << 1) | ((x >> 1) & 0x5555555555555555ULL);
    x = ((x & 0x3333333333333333ULL) << 2) | ((x >> 2) & 0x3333333333333333ULL);
    x = ((x & 0x0F0F0F0F0F0F0F0FULL) << 4) | ((x >> 4) & 0x0F0F0F0F0F0F0F0FULL);
    x = ((x & 0x00FF00FF00FF00FFULL) << 8) | ((x >> 8) & 0x00FF00FF00FF00FFULL);
    x = ((x & 0x0000FFFF0000FFFFULL) << 16) | ((x >> 16) & 0x0000FFFF0000FFFFULL);
    return (x << 32) | (x >> 32);
#endif
}

struct BitBuf128 {
    uint64_t lo = 0;
    uint64_t hi = 0;

    inline void write(int pos, int nbits, uint64_t val) {
        if (nbits <= 0) return;
        uint64_t mask = (nbits == 64) ? ~0ULL : ((1ULL << nbits) - 1ULL);
        val &= mask;
        if (pos < 64) {
            lo |= val << pos;
            if (pos + nbits > 64) hi |= val >> (64 - pos);
        } else {
            hi |= val << (pos - 64);
        }
    }

    inline void finish_weights(uint64_t ws) {
        hi |= rbit64(ws);
    }

    inline void store(uint8_t out[16]) const {
        std::memcpy(out, &lo, 8);
        std::memcpy(out + 8, &hi, 8);
    }
};

static inline void write_trits_128(BitBuf128 &b, int &pos, const uint8_t trits[], const uint8_t ms[], int n, int bbits) {
    int end_pos = pos + n * bbits + (n * 8 + 4) / 5;
    for (int i = 0; i < n; i += 5) {
        int rem = std::min(5, n - i);
        uint32_t t0 = trits[i];
        uint32_t t1 = rem > 1 ? trits[i + 1] : 0u;
        uint32_t t2 = rem > 2 ? trits[i + 2] : 0u;
        uint32_t t3 = rem > 3 ? trits[i + 3] : 0u;
        uint32_t t4 = rem > 4 ? trits[i + 4] : 0u;
        uint32_t T = g_trit5_to_T[t0 + 3u * t1 + 9u * t2 + 27u * t3 + 81u * t4];

        auto emit = [&](uint32_t m_val, uint32_t t_bits, int t_len) {
            if (bbits > 0 && pos < end_pos) {
                int w = std::min(bbits, end_pos - pos);
                b.write(pos, w, m_val);
                pos += w;
            }
            if (pos < end_pos) {
                int w = std::min(t_len, end_pos - pos);
                b.write(pos, w, t_bits);
                pos += w;
            }
        };

        emit(ms[i], T & 3u, 2);
        if (rem > 1) emit(ms[i + 1], (T >> 2) & 3u, 2);
        if (rem > 2) emit(ms[i + 2], (T >> 4) & 1u, 1);
        if (rem > 3) emit(ms[i + 3], (T >> 5) & 3u, 2);
        if (rem > 4) emit(ms[i + 4], (T >> 7) & 1u, 1);
    }
}

static inline uint64_t pack_trits_u64(const uint8_t trits[], int n) {
    uint64_t ws = 0;
    int pos = 0;
    int end_pos = (n * 8 + 4) / 5;
    for (int i = 0; i < n; i += 5) {
        int rem = std::min(5, n - i);
        uint32_t t0 = trits[i];
        uint32_t t1 = rem > 1 ? trits[i + 1] : 0u;
        uint32_t t2 = rem > 2 ? trits[i + 2] : 0u;
        uint32_t t3 = rem > 3 ? trits[i + 3] : 0u;
        uint32_t t4 = rem > 4 ? trits[i + 4] : 0u;
        uint32_t T = g_trit5_to_T[t0 + 3u * t1 + 9u * t2 + 27u * t3 + 81u * t4];
        auto emit_t = [&](uint32_t bits, int len) {
            if (pos >= end_pos) return;
            int w = std::min(len, end_pos - pos);
            ws |= (uint64_t)(bits & ((1u << w) - 1u)) << pos;
            pos += w;
        };
        emit_t(T & 3u, 2);
        if (rem > 1) emit_t((T >> 2) & 3u, 2);
        if (rem > 2) emit_t((T >> 4) & 1u, 1);
        if (rem > 3) emit_t((T >> 5) & 3u, 2);
        if (rem > 4) emit_t((T >> 7) & 1u, 1);
    }
    return ws;
}

static inline void pack_void_extent(uint8_t out[16], uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint64_t lo = 0xFFFFFFFFFFFFFDFCULL;
    uint64_t hi = (uint64_t)(r * 0x101u) |
                  ((uint64_t)(g * 0x101u) << 16) |
                  ((uint64_t)(b * 0x101u) << 32) |
                  ((uint64_t)(a * 0x101u) << 48);
    std::memcpy(out, &lo, 8);
    std::memcpy(out + 8, &hi, 8);
}

static inline void unpack_565(uint16_t c, uint8_t rgb[3]) {
    uint32_t r5 = (c >> 11) & 31u;
    uint32_t g6 = (c >> 5) & 63u;
    uint32_t b5 = c & 31u;
    rgb[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
    rgb[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
    rgb[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
}

// Single-plane 1-partition 8-bit CEM 8 (RGB, weights <= 64 bits).
static inline void emit_1p_cem8(uint8_t out[16], uint32_t mode, int wb_bits_per_texel, bool use_trits,
                                const uint8_t e0[3], const uint8_t e1[3], const uint8_t w[16]) {
    uint8_t c0[3] = {e0[0], e0[1], e0[2]};
    uint8_t c1[3] = {e1[0], e1[1], e1[2]};
    uint8_t lw[16];
    std::memcpy(lw, w, 16);
    int max_w = use_trits ? 2 : ((1 << wb_bits_per_texel) - 1);
    if ((int)c1[0] + c1[1] + c1[2] < (int)c0[0] + c0[1] + c0[2]) {
        std::swap(c0[0], c1[0]);
        std::swap(c0[1], c1[1]);
        std::swap(c0[2], c1[2]);
        for (int i = 0; i < 16; i++) lw[i] = (uint8_t)(max_w - lw[i]);
    }
    BitBuf128 b;
    b.write(0, 11, mode);
    b.write(11, 2, 0u); // 1 partition
    b.write(13, 4, 8u); // CEM 8
    int p = 17;
    b.write(p, 8, c0[0]); p += 8;
    b.write(p, 8, c1[0]); p += 8;
    b.write(p, 8, c0[1]); p += 8;
    b.write(p, 8, c1[1]); p += 8;
    b.write(p, 8, c0[2]); p += 8;
    b.write(p, 8, c1[2]);
    uint64_t ws = 0;
    if (use_trits) {
        ws = pack_trits_u64(lw, 16);
    } else {
        for (int i = 0; i < 16; i++) ws |= (uint64_t)lw[i] << (i * wb_bits_per_texel);
    }
    b.finish_weights(ws);
    b.store(out);
}

// Single-plane 1-partition 8-bit CEM 12 (RGBA, 2-bit weights = 32 bits, mode 0x042).
static inline void emit_1p_cem12_2b(uint8_t out[16], const uint8_t e0[4], const uint8_t e1[4], const uint8_t w[16]) {
    uint8_t c0[4] = {e0[0], e0[1], e0[2], e0[3]};
    uint8_t c1[4] = {e1[0], e1[1], e1[2], e1[3]};
    uint8_t lw[16];
    std::memcpy(lw, w, 16);
    if ((int)c1[0] + c1[1] + c1[2] < (int)c0[0] + c0[1] + c0[2]) {
        for (int c = 0; c < 4; c++) std::swap(c0[c], c1[c]);
        for (int i = 0; i < 16; i++) lw[i] = (uint8_t)(3u - lw[i]);
    }
    BitBuf128 b;
    b.write(0, 11, 0x042u);
    b.write(11, 2, 0u);  // 1 partition
    b.write(13, 4, 12u); // CEM 12
    int p = 17;
    b.write(p, 8, c0[0]); p += 8;
    b.write(p, 8, c1[0]); p += 8;
    b.write(p, 8, c0[1]); p += 8;
    b.write(p, 8, c1[1]); p += 8;
    b.write(p, 8, c0[2]); p += 8;
    b.write(p, 8, c1[2]); p += 8;
    b.write(p, 8, c0[3]); p += 8;
    b.write(p, 8, c1[3]);
    uint64_t ws = 0;
    for (int i = 0; i < 16; i++) ws |= (uint64_t)lw[i] << (i * 2);
    b.finish_weights(ws);
    b.store(out);
}

// Dual-plane 1-partition mode 0x442 (CCS=0..3, CEM 12, range 14 TRIT+4b = 45 bits, 64 weight bits).
// Prevents Blue-Contraction on the quantized unq RGB values; swapping endpoints flips the affected plane weights.
static inline void emit_2p_cem12_r14_ccs(uint8_t out[16], int ccs, const uint8_t e0[4], const uint8_t e1[4],
                                         const uint8_t w_p0[16], const uint8_t w_p1[16]) {
    QEnt q0[4] = {g_q48[e0[0]], g_q48[e0[1]], g_q48[e0[2]], g_q48[e0[3]]};
    QEnt q1[4] = {g_q48[e1[0]], g_q48[e1[1]], g_q48[e1[2]], g_q48[e1[3]]};
    bool swap_bc = ((int)q1[0].unq + q1[1].unq + q1[2].unq) < ((int)q0[0].unq + q0[1].unq + q0[2].unq);
    if (swap_bc) {
        for (int c = 0; c < 4; c++) std::swap(q0[c], q1[c]);
    }

    uint8_t trits[8] = {q0[0].trit, q1[0].trit, q0[1].trit, q1[1].trit,
                        q0[2].trit, q1[2].trit, q0[3].trit, q1[3].trit};
    uint8_t ms[8] = {q0[0].m, q1[0].m, q0[1].m, q1[1].m,
                     q0[2].m, q1[2].m, q0[3].m, q1[3].m};

    BitBuf128 b;
    b.write(0, 11, 0x442u);
    b.write(11, 2, 0u);  // 1 partition
    b.write(13, 4, 12u); // CEM 12
    int p = 17;
    write_trits_128(b, p, trits, ms, 8, 4); // fills bits 17..61 (45 bits)
    b.write(62, 2, (uint32_t)ccs);          // CCS (0=R, 1=G, 2=B, 3=A)

    uint64_t ws = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t wr = swap_bc ? (3u - w_p0[i]) : w_p0[i];
        uint64_t wa = swap_bc ? (3u - w_p1[i]) : w_p1[i];
        ws |= (wr | (wa << 2)) << (i * 4);
    }
    b.finish_weights(ws);
    b.store(out);
}

static inline void emit_2p_cem12_r14(uint8_t out[16], const uint8_t rgb0[3], const uint8_t rgb1[3],
                                     uint8_t a0, uint8_t a1, const uint8_t w_rgb[16], const uint8_t w_a[16]) {
    uint8_t e0[4] = {rgb0[0], rgb0[1], rgb0[2], a0};
    uint8_t e1[4] = {rgb1[0], rgb1[1], rgb1[2], a1};
    // Keep alpha unflipped if RGB swaps for Blue-Contraction by storing original w_a when swap occurs:
    QEnt q0[3] = {g_q48[rgb0[0]], g_q48[rgb0[1]], g_q48[rgb0[2]]};
    QEnt q1[3] = {g_q48[rgb1[0]], g_q48[rgb1[1]], g_q48[rgb1[2]]};
    bool swap_rgb = ((int)q1[0].unq + q1[1].unq + q1[2].unq) < ((int)q0[0].unq + q0[1].unq + q0[2].unq);
    if (swap_rgb) {
        std::swap(e0[0], e1[0]); std::swap(e0[1], e1[1]); std::swap(e0[2], e1[2]);
        // Now (e0..e1) won't swap in emit_2p_cem12_r14_ccs, so invert w_rgb explicitly:
        uint8_t inv_rgb[16];
        for (int i = 0; i < 16; i++) inv_rgb[i] = (uint8_t)(3u - w_rgb[i]);
        emit_2p_cem12_r14_ccs(out, 3, e0, e1, inv_rgb, w_a);
    } else {
        emit_2p_cem12_r14_ccs(out, 3, e0, e1, w_rgb, w_a);
    }
}

// Single-plane 1-partition mode 0x053 (3-bit weights, 48 bits), CEM 12, range 20 (TRIT+6b = 61 bits).
static inline void emit_1p_cem12_3b_r20(uint8_t out[16], const uint8_t e0[4], const uint8_t e1[4], const uint8_t w[16]) {
    QEnt q0[4] = {g_q192[e0[0]], g_q192[e0[1]], g_q192[e0[2]], g_q192[e0[3]]};
    QEnt q1[4] = {g_q192[e1[0]], g_q192[e1[1]], g_q192[e1[2]], g_q192[e1[3]]};
    uint8_t lw[16];
    std::memcpy(lw, w, 16);
    if (((int)q1[0].unq + q1[1].unq + q1[2].unq) < ((int)q0[0].unq + q0[1].unq + q0[2].unq)) {
        for (int c = 0; c < 4; c++) std::swap(q0[c], q1[c]);
        for (int i = 0; i < 16; i++) lw[i] = (uint8_t)(7u - lw[i]);
    }

    uint8_t trits[8] = {q0[0].trit, q1[0].trit, q0[1].trit, q1[1].trit,
                        q0[2].trit, q1[2].trit, q0[3].trit, q1[3].trit};
    uint8_t ms[8] = {q0[0].m, q1[0].m, q0[1].m, q1[1].m,
                     q0[2].m, q1[2].m, q0[3].m, q1[3].m};

    BitBuf128 b;
    b.write(0, 11, 0x053u);
    b.write(11, 2, 0u);  // 1 partition
    b.write(13, 4, 12u); // CEM 12
    int p = 17;
    write_trits_128(b, p, trits, ms, 8, 6); // bits 17..77 (61 bits)
    uint64_t ws = 0;
    for (int i = 0; i < 16; i++) ws |= (uint64_t)lw[i] << (i * 3);
    b.finish_weights(ws);
    b.store(out);
}

// Least-squares 3-bit weight (0..7) fitter for mode 0x053 (single-plane, 1 partition).
static void fit_1p_3b_weights(const uint8_t pix[16][4], bool has_alpha,
                              uint8_t out_e0[4], uint8_t out_e1[4], uint8_t out_w[16], float *out_sse) {
    static constexpr int kW3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
    float mean[4] = {0, 0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 4; c++) mean[c] += (float)pix[i][c];
    for (int c = 0; c < 4; c++) mean[c] *= (1.0f / 16.0f);

    // Covariance power iteration for dominant axis
    float cov[4][4] = {};
    int nd = has_alpha ? 4 : 3;
    for (int i = 0; i < 16; i++) {
        float d[4];
        for (int c = 0; c < nd; c++) d[c] = (float)pix[i][c] - mean[c];
        for (int r = 0; r < nd; r++)
            for (int c = r; c < nd; c++) cov[r][c] += d[r] * d[c];
    }
    for (int r = 0; r < nd; r++)
        for (int c = 0; c < r; c++) cov[r][c] = cov[c][r];

    float axis[4] = {1.0f, 1.0f, 1.0f, has_alpha ? 1.0f : 0.0f};
    // Seed with furthest pixel from mean so degenerate axes converge immediately
    float best_d2 = -1.0f;
    for (int i = 0; i < 16; i++) {
        float d2 = 0;
        for (int c = 0; c < nd; c++) {
            float diff = (float)pix[i][c] - mean[c];
            d2 += diff * diff;
        }
        if (d2 > best_d2) {
            best_d2 = d2;
            for (int c = 0; c < nd; c++) axis[c] = (float)pix[i][c] - mean[c];
        }
    }
    for (int it = 0; it < 3; it++) {
        float nxt[4] = {};
        for (int r = 0; r < nd; r++)
            for (int c = 0; c < nd; c++) nxt[r] += cov[r][c] * axis[c];
        float norm2 = 0;
        for (int c = 0; c < nd; c++) norm2 += nxt[c] * nxt[c];
        if (norm2 < 1e-6f) break;
        float inv = 1.0f / std::sqrt(norm2);
        for (int c = 0; c < nd; c++) axis[c] = nxt[c] * inv;
    }

    float tmin = 1e30f, tmax = -1e30f;
    float tval[16];
    for (int i = 0; i < 16; i++) {
        float t = 0;
        for (int c = 0; c < nd; c++) t += ((float)pix[i][c] - mean[c]) * axis[c];
        tval[i] = t;
        if (t < tmin) tmin = t;
        if (t > tmax) tmax = t;
    }

    float e0[4] = {mean[0], mean[1], mean[2], has_alpha ? mean[3] : 255.0f};
    float e1[4] = {e0[0], e0[1], e0[2], e0[3]};
    if (tmax - tmin > 1e-4f) {
        for (int c = 0; c < nd; c++) {
            e0[c] = std::clamp(mean[c] + tmin * axis[c], 0.0f, 255.0f);
            e1[c] = std::clamp(mean[c] + tmax * axis[c], 0.0f, 255.0f);
        }
        float inv_span = 1.0f / (tmax - tmin);
        for (int i = 0; i < 16; i++) {
            int q = (int)std::lround((tval[i] - tmin) * inv_span * 7.0f);
            out_w[i] = (uint8_t)std::clamp(q, 0, 7);
        }
        // 2 passes of alternating least squares + weight reassignment
        for (int pass = 0; pass < 2; pass++) {
            float sw0 = 0, sw1 = 0, sww = 0;
            float b0[4] = {}, b1[4] = {};
            for (int i = 0; i < 16; i++) {
                float w = kW3[out_w[i]] * (1.0f / 64.0f);
                float omw = 1.0f - w;
                sw0 += omw * omw;
                sw1 += w * w;
                sww += w * omw;
                for (int c = 0; c < nd; c++) {
                    b0[c] += omw * (float)pix[i][c];
                    b1[c] += w * (float)pix[i][c];
                }
            }
            float det = sw0 * sw1 - sww * sww;
            if (det > 1e-4f) {
                float idet = 1.0f / det;
                for (int c = 0; c < nd; c++) {
                    e0[c] = std::clamp((sw1 * b0[c] - sww * b1[c]) * idet, 0.0f, 255.0f);
                    e1[c] = std::clamp((sw0 * b1[c] - sww * b0[c]) * idet, 0.0f, 255.0f);
                }
            }
            for (int i = 0; i < 16; i++) {
                int best_q = 0;
                float best_err = 1e30f;
                for (int q = 0; q < 8; q++) {
                    float w = kW3[q] * (1.0f / 64.0f);
                    float err = 0;
                    for (int c = 0; c < nd; c++) {
                        float pred = e0[c] + (e1[c] - e0[c]) * w;
                        float d = (float)pix[i][c] - pred;
                        err += d * d;
                    }
                    if (err < best_err) { best_err = err; best_q = q; }
                }
                out_w[i] = (uint8_t)best_q;
            }
        }
    } else {
        std::memset(out_w, 0, 16);
    }

    for (int c = 0; c < 4; c++) {
        out_e0[c] = (uint8_t)std::clamp((int)std::lround(e0[c]), 0, 255);
        out_e1[c] = (uint8_t)std::clamp((int)std::lround(e1[c]), 0, 255);
    }
    if (out_sse) {
        float sse = 0;
        for (int i = 0; i < 16; i++) {
            int w64 = kW3[out_w[i]];
            for (int c = 0; c < 4; c++) {
                uint8_t a = has_alpha ? g_q192[out_e0[c]].unq : out_e0[c];
                uint8_t b = has_alpha ? g_q192[out_e1[c]].unq : out_e1[c];
                int pred = ((int)a * (64 - w64) + (int)b * w64 + 32) >> 6;
                float d = (float)pix[i][c] - (float)pred;
                sse += d * d;
            }
        }
        *out_sse = sse;
    }
}

// Least-squares 2-bit RGB fitter (used for BC7 alpha-varying dual-plane candidate).
static void fit_rgb_2b(const uint8_t pix[16][4], uint8_t out_e0[3], uint8_t out_e1[3], uint8_t out_w[16], float *out_sse) {
    static constexpr int kW2[4] = {0, 21, 43, 64};
    float mean[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) mean[c] += (float)pix[i][c];
    for (int c = 0; c < 3; c++) mean[c] *= (1.0f / 16.0f);

    float cov[3][3] = {};
    for (int i = 0; i < 16; i++) {
        float d[3] = {(float)pix[i][0] - mean[0], (float)pix[i][1] - mean[1], (float)pix[i][2] - mean[2]};
        for (int r = 0; r < 3; r++)
            for (int c = r; c < 3; c++) cov[r][c] += d[r] * d[c];
    }
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < r; c++) cov[r][c] = cov[c][r];

    float axis[3] = {1.0f, 1.0f, 1.0f}, best_d2 = -1.0f;
    for (int i = 0; i < 16; i++) {
        float d2 = 0;
        for (int c = 0; c < 3; c++) { float df = (float)pix[i][c] - mean[c]; d2 += df * df; }
        if (d2 > best_d2) { best_d2 = d2; for (int c = 0; c < 3; c++) axis[c] = (float)pix[i][c] - mean[c]; }
    }
    for (int it = 0; it < 3; it++) {
        float nxt[3] = {};
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) nxt[r] += cov[r][c] * axis[c];
        float norm2 = nxt[0] * nxt[0] + nxt[1] * nxt[1] + nxt[2] * nxt[2];
        if (norm2 < 1e-6f) break;
        float inv = 1.0f / std::sqrt(norm2);
        for (int c = 0; c < 3; c++) axis[c] = nxt[c] * inv;
    }

    float tmin = 1e30f, tmax = -1e30f, tval[16];
    for (int i = 0; i < 16; i++) {
        float t = ((float)pix[i][0] - mean[0]) * axis[0] + ((float)pix[i][1] - mean[1]) * axis[1] + ((float)pix[i][2] - mean[2]) * axis[2];
        tval[i] = t;
        if (t < tmin) tmin = t;
        if (t > tmax) tmax = t;
    }

    float e0[3] = {mean[0], mean[1], mean[2]}, e1[3] = {mean[0], mean[1], mean[2]};
    if (tmax - tmin > 1e-4f) {
        for (int c = 0; c < 3; c++) {
            e0[c] = std::clamp(mean[c] + tmin * axis[c], 0.0f, 255.0f);
            e1[c] = std::clamp(mean[c] + tmax * axis[c], 0.0f, 255.0f);
        }
        float inv_span = 1.0f / (tmax - tmin);
        for (int i = 0; i < 16; i++)
            out_w[i] = (uint8_t)std::clamp((int)std::lround((tval[i] - tmin) * inv_span * 3.0f), 0, 3);
        for (int pass = 0; pass < 2; pass++) {
            float sw0 = 0, sw1 = 0, sww = 0, b0[3] = {}, b1[3] = {};
            for (int i = 0; i < 16; i++) {
                float w = kW2[out_w[i]] * (1.0f / 64.0f), omw = 1.0f - w;
                sw0 += omw * omw; sw1 += w * w; sww += w * omw;
                for (int c = 0; c < 3; c++) { b0[c] += omw * pix[i][c]; b1[c] += w * pix[i][c]; }
            }
            float det = sw0 * sw1 - sww * sww;
            if (det > 1e-4f) {
                float idet = 1.0f / det;
                for (int c = 0; c < 3; c++) {
                    e0[c] = std::clamp((sw1 * b0[c] - sww * b1[c]) * idet, 0.0f, 255.0f);
                    e1[c] = std::clamp((sw0 * b1[c] - sww * b0[c]) * idet, 0.0f, 255.0f);
                }
            }
            for (int i = 0; i < 16; i++) {
                int best_q = 0; float best_err = 1e30f;
                for (int q = 0; q < 4; q++) {
                    float w = kW2[q] * (1.0f / 64.0f), err = 0;
                    for (int c = 0; c < 3; c++) {
                        float d = (float)pix[i][c] - (e0[c] + (e1[c] - e0[c]) * w);
                        err += d * d;
                    }
                    if (err < best_err) { best_err = err; best_q = q; }
                }
                out_w[i] = (uint8_t)best_q;
            }
        }
    } else {
        std::memset(out_w, 0, 16);
    }
    for (int c = 0; c < 3; c++) {
        out_e0[c] = (uint8_t)std::clamp((int)std::lround(e0[c]), 0, 255);
        out_e1[c] = (uint8_t)std::clamp((int)std::lround(e1[c]), 0, 255);
    }
    if (out_sse) {
        float sse = 0;
        for (int i = 0; i < 16; i++) {
            int w64 = kW2[out_w[i]];
            for (int c = 0; c < 3; c++) {
                int pred = ((int)g_q48[out_e0[c]].unq * (64 - w64) + (int)g_q48[out_e1[c]].unq * w64 + 32) >> 6;
                float d = (float)pix[i][c] - (float)pred;
                sse += d * d;
            }
        }
        *out_sse = sse;
    }
}

// ---------- Format transcoders ----------

static void transcode_bc1_block(const uint8_t *blk, uint8_t out[16], bool opaque) {
    uint16_t c0 = (uint16_t)blk[0] | ((uint16_t)blk[1] << 8);
    uint16_t c1 = (uint16_t)blk[2] | ((uint16_t)blk[3] << 8);
    uint32_t idx = (uint32_t)blk[4] | ((uint32_t)blk[5] << 8) | ((uint32_t)blk[6] << 16) | ((uint32_t)blk[7] << 24);
    uint8_t rgb0[3], rgb1[3];
    unpack_565(c0, rgb0);
    unpack_565(c1, rgb1);

    if (c0 > c1) {
        static constexpr uint8_t kMap4[4] = {0, 3, 1, 2};
        uint8_t w[16];
        uint32_t first = idx & 3u;
        bool same = true;
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            if (code != first) same = false;
            w[i] = kMap4[code];
        }
        if (same || c0 == c1) {
            if (c0 == c1 || first == 0u) pack_void_extent(out, rgb0[0], rgb0[1], rgb0[2], 255u);
            else if (first == 1u) pack_void_extent(out, rgb1[0], rgb1[1], rgb1[2], 255u);
            else if (first == 2u) pack_void_extent(out, (uint8_t)((2u * rgb0[0] + rgb1[0]) / 3u),
                                                   (uint8_t)((2u * rgb0[1] + rgb1[1]) / 3u),
                                                   (uint8_t)((2u * rgb0[2] + rgb1[2]) / 3u), 255u);
            else pack_void_extent(out, (uint8_t)((rgb0[0] + 2u * rgb1[0]) / 3u),
                                  (uint8_t)((rgb0[1] + 2u * rgb1[1]) / 3u),
                                  (uint8_t)((rgb0[2] + 2u * rgb1[2]) / 3u), 255u);
            return;
        }
        emit_1p_cem8(out, 0x042u, 2, false, rgb0, rgb1, w);
        return;
    }

    // 3-color mode (c0 <= c1): code 3 is (0,0,0,opaque ? 255 : 0)
    uint16_t m3 = 0;
    for (int i = 0; i < 16; i++) {
        if (((idx >> (i * 2)) & 3u) == 3u) m3 |= (uint16_t)(1u << i);
    }
    if (m3 == 0xFFFFu) {
        pack_void_extent(out, 0u, 0u, 0u, opaque ? 255u : 0u);
        return;
    }
    if (m3 == 0u) {
        static constexpr uint8_t kMap3[4] = {0, 2, 1, 0};
        uint8_t w[16];
        uint32_t first = idx & 3u;
        bool same = true;
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            if (code != first) same = false;
            w[i] = kMap3[code];
        }
        if (same || c0 == c1) {
            if (c0 == c1 || first == 0u) pack_void_extent(out, rgb0[0], rgb0[1], rgb0[2], 255u);
            else if (first == 1u) pack_void_extent(out, rgb1[0], rgb1[1], rgb1[2], 255u);
            else pack_void_extent(out, (uint8_t)((rgb0[0] + rgb1[0]) >> 1),
                                  (uint8_t)((rgb0[1] + rgb1[1]) >> 1),
                                  (uint8_t)((rgb0[2] + rgb1[2]) >> 1), 255u);
            return;
        }
        emit_1p_cem8(out, 0x051u, 0, true, rgb0, rgb1, w);
        return;
    }

    // Has some code==3 pixels and some color pixels
    uint16_t pinfo = g_mask_to_part2[m3];
    if (pinfo != 0xFFFFu) {
        // 2-partition mode 0x051 (16 trits = 26b): color_data = 71b (10 values x 7-bit pure = 70b).
        // If inv == false: part 0 is color (CEM 8), part 1 is code==3 (CEM 4: L=0, A=opaque?127:0).
        // If inv == true:  part 0 is code==3 (CEM 4), part 1 is color (CEM 8).
        uint32_t seed = pinfo & 0x3FFu;
        bool inv = (pinfo & 0x8000u) != 0;
        uint8_t e0[3] = {(uint8_t)(rgb0[0] >> 1), (uint8_t)(rgb0[1] >> 1), (uint8_t)(rgb0[2] >> 1)};
        uint8_t e1[3] = {(uint8_t)(rgb1[0] >> 1), (uint8_t)(rgb1[1] >> 1), (uint8_t)(rgb1[2] >> 1)};
        auto unq7 = [](uint8_t v) -> int { return (v << 1) | (v >> 6); };
        bool swap_col = (unq7(e1[0]) + unq7(e1[1]) + unq7(e1[2])) < (unq7(e0[0]) + unq7(e0[1]) + unq7(e0[2]));
        if (swap_col) {
            for (int c = 0; c < 3; c++) std::swap(e0[c], e1[c]);
        }
        static constexpr uint8_t kMap3[4] = {0, 2, 1, 0};
        uint8_t w[16];
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            if (code == 3u) w[i] = 0u;
            else {
                uint8_t wt = kMap3[code];
                w[i] = swap_col ? (uint8_t)(2u - wt) : wt;
            }
        }
        uint32_t base_cem = inv ? 0x0Au : 0x06u; // base_mode=2, (C0,C1)=(0,1) vs (1,0), M0=0
        uint8_t a7 = opaque ? 127u : 0u;

        BitBuf128 b;
        b.write(0, 11, 0x051u);
        b.write(11, 2, 1u);       // 2 partitions
        b.write(13, 10, seed);    // partition_index
        b.write(23, 6, base_cem); // base_cem
        int p = 29;
        if (!inv) {
            b.write(p, 7, e0[0]); p += 7; b.write(p, 7, e1[0]); p += 7;
            b.write(p, 7, e0[1]); p += 7; b.write(p, 7, e1[1]); p += 7;
            b.write(p, 7, e0[2]); p += 7; b.write(p, 7, e1[2]); p += 7;
            b.write(p, 7, 0u);    p += 7; b.write(p, 7, 0u);    p += 7;
            b.write(p, 7, a7);    p += 7; b.write(p, 7, a7);
        } else {
            b.write(p, 7, 0u);    p += 7; b.write(p, 7, 0u);    p += 7;
            b.write(p, 7, a7);    p += 7; b.write(p, 7, a7);    p += 7;
            b.write(p, 7, e0[0]); p += 7; b.write(p, 7, e1[0]); p += 7;
            b.write(p, 7, e0[1]); p += 7; b.write(p, 7, e1[1]); p += 7;
            b.write(p, 7, e0[2]); p += 7; b.write(p, 7, e1[2]);
        }
        // extra_cem = 0 (already 0 at bits 100..101)
        b.finish_weights(pack_trits_u64(w, 16));
        b.store(out);
        return;
    }

    // Irregular mask not in the 888 2-partition table:
    if (!opaque) {
        uint32_t seen_mask = 0;
        for (int i = 0; i < 16; i++) seen_mask |= 1u << ((idx >> (i * 2)) & 3u);
        uint32_t col_mask = seen_mask & 7u;
        if (col_mask == 1u || col_mask == 2u || col_mask == 4u) {
            // Only one RGB color plus transparent code==3: exact (0,0,0,0) and (col,255) for any mask!
            uint8_t col[3];
            if (col_mask == 1u) std::memcpy(col, rgb0, 3);
            else if (col_mask == 2u) std::memcpy(col, rgb1, 3);
            else {
                col[0] = (uint8_t)((rgb0[0] + rgb1[0]) >> 1);
                col[1] = (uint8_t)((rgb0[1] + rgb1[1]) >> 1);
                col[2] = (uint8_t)((rgb0[2] + rgb1[2]) >> 1);
            }
            uint8_t e0[4] = {0u, 0u, 0u, 0u};
            uint8_t e1[4] = {col[0], col[1], col[2], 255u};
            uint8_t w[16];
            for (int i = 0; i < 16; i++) {
                w[i] = (((idx >> (i * 2)) & 3u) == 3u) ? 0u : 3u;
            }
            emit_1p_cem12_2b(out, e0, e1, w);
            return;
        }
        // BC1_RGBA: dual-plane mode 0x442 (exact 0/255 alpha).
        uint8_t w_rgb[16], w_a[16];
        uint8_t w_black = ((int)rgb0[0] + rgb0[1] + rgb0[2]) <= ((int)rgb1[0] + rgb1[1] + rgb1[2]) ? 0u : 3u;
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            if (code == 3u) {
                w_rgb[i] = w_black;
                w_a[i] = 0u;
            } else {
                w_a[i] = 3u;
                w_rgb[i] = (code == 0u) ? 0u : (code == 1u) ? 3u : 1u;
            }
        }
        emit_2p_cem12_r14(out, rgb0, rgb1, 0u, 255u, w_rgb, w_a);
    } else {
        // BC1_RGB: decode 16 RGB pixels and fit 1-plane 3-bit weights (mode 0x053, CEM 8).
        uint8_t pix[16][4];
        uint8_t mid[3] = {(uint8_t)((rgb0[0] + rgb1[0]) >> 1), (uint8_t)((rgb0[1] + rgb1[1]) >> 1), (uint8_t)((rgb0[2] + rgb1[2]) >> 1)};
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            const uint8_t *src_c = (code == 0u) ? rgb0 : (code == 1u) ? rgb1 : (code == 2u) ? mid : nullptr;
            pix[i][0] = src_c ? src_c[0] : 0u;
            pix[i][1] = src_c ? src_c[1] : 0u;
            pix[i][2] = src_c ? src_c[2] : 0u;
            pix[i][3] = 255u;
        }
        uint8_t e0[4], e1[4], w[16];
        fit_1p_3b_weights(pix, false, e0, e1, w, nullptr);
        emit_1p_cem8(out, 0x053u, 3, false, e0, e1, w);
    }
}

static inline void transcode_color_with_alpha(const uint8_t *cblk, const uint8_t alpha[16], uint8_t out[16]) {
    uint16_t c0 = (uint16_t)cblk[0] | ((uint16_t)cblk[1] << 8);
    uint16_t c1 = (uint16_t)cblk[2] | ((uint16_t)cblk[3] << 8);
    uint32_t idx = (uint32_t)cblk[4] | ((uint32_t)cblk[5] << 8) | ((uint32_t)cblk[6] << 16) | ((uint32_t)cblk[7] << 24);
    uint8_t rgb0[3], rgb1[3];
    unpack_565(c0, rgb0);
    unpack_565(c1, rgb1);

    static constexpr uint8_t kMap4[4] = {0, 3, 1, 2};
    uint8_t w_rgb[16];
    uint32_t first_c = idx & 3u;
    bool same_c = true;
    for (int i = 0; i < 16; i++) {
        uint32_t code = (idx >> (i * 2)) & 3u;
        if (code != first_c) same_c = false;
        w_rgb[i] = kMap4[code];
    }

    uint8_t min_a = alpha[0], max_a = alpha[0];
    for (int i = 1; i < 16; i++) {
        if (alpha[i] < min_a) min_a = alpha[i];
        if (alpha[i] > max_a) max_a = alpha[i];
    }

    if (min_a == max_a) {
        if (same_c || c0 == c1) {
            uint8_t r, g, b;
            if (c0 == c1 || first_c == 0u) { r = rgb0[0]; g = rgb0[1]; b = rgb0[2]; }
            else if (first_c == 1u) { r = rgb1[0]; g = rgb1[1]; b = rgb1[2]; }
            else if (first_c == 2u) { r = (uint8_t)((2u * rgb0[0] + rgb1[0]) / 3u); g = (uint8_t)((2u * rgb0[1] + rgb1[1]) / 3u); b = (uint8_t)((2u * rgb0[2] + rgb1[2]) / 3u); }
            else { r = (uint8_t)((rgb0[0] + 2u * rgb1[0]) / 3u); g = (uint8_t)((rgb0[1] + 2u * rgb1[1]) / 3u); b = (uint8_t)((rgb0[2] + 2u * rgb1[2]) / 3u); }
            pack_void_extent(out, r, g, b, min_a);
            return;
        }
        uint8_t e0[4] = {rgb0[0], rgb0[1], rgb0[2], min_a};
        uint8_t e1[4] = {rgb1[0], rgb1[1], rgb1[2], min_a};
        emit_1p_cem12_2b(out, e0, e1, w_rgb);
        return;
    }

    if (same_c || c0 == c1) {
        // Constant RGB, varying alpha: 1-plane 3-bit weights (mode 0x053 CEM 12 range 20) yields 8 alpha levels.
        uint8_t r, g, b;
        if (c0 == c1 || first_c == 0u) { r = rgb0[0]; g = rgb0[1]; b = rgb0[2]; }
        else if (first_c == 1u) { r = rgb1[0]; g = rgb1[1]; b = rgb1[2]; }
        else if (first_c == 2u) { r = (uint8_t)((2u * rgb0[0] + rgb1[0]) / 3u); g = (uint8_t)((2u * rgb0[1] + rgb1[1]) / 3u); b = (uint8_t)((2u * rgb0[2] + rgb1[2]) / 3u); }
        else { r = (uint8_t)((rgb0[0] + 2u * rgb1[0]) / 3u); g = (uint8_t)((rgb0[1] + 2u * rgb1[1]) / 3u); b = (uint8_t)((rgb0[2] + 2u * rgb1[2]) / 3u); }
        uint8_t e0[4] = {r, g, b, min_a};
        uint8_t e1[4] = {r, g, b, max_a};
        uint8_t w3[16];
        uint32_t span = (uint32_t)(max_a - min_a);
        for (int i = 0; i < 16; i++) {
            w3[i] = (uint8_t)(((uint32_t)(alpha[i] - min_a) * 7u + (span >> 1)) / span);
        }
        emit_1p_cem12_3b_r20(out, e0, e1, w3);
        return;
    }

    uint8_t w_a[16];
    uint32_t span = (uint32_t)(max_a - min_a);
    for (int i = 0; i < 16; i++) {
        uint32_t d = (uint32_t)(alpha[i] - min_a);
        w_a[i] = (uint8_t)((d * 3u + (span >> 1)) / span);
    }

    int rgb_span = std::abs((int)rgb1[0] - (int)rgb0[0]) +
                   std::abs((int)rgb1[1] - (int)rgb0[1]) +
                   std::abs((int)rgb1[2] - (int)rgb0[2]);
    if (rgb_span <= 48 && (int)span >= 64) {
        uint8_t pix[16][4];
        uint8_t pal_rgb[4][3] = {
            {rgb0[0], rgb0[1], rgb0[2]},
            {rgb1[0], rgb1[1], rgb1[2]},
            {(uint8_t)((2u * rgb0[0] + rgb1[0]) / 3u), (uint8_t)((2u * rgb0[1] + rgb1[1]) / 3u), (uint8_t)((2u * rgb0[2] + rgb1[2]) / 3u)},
            {(uint8_t)((rgb0[0] + 2u * rgb1[0]) / 3u), (uint8_t)((rgb0[1] + 2u * rgb1[1]) / 3u), (uint8_t)((rgb0[2] + 2u * rgb1[2]) / 3u)},
        };
        for (int i = 0; i < 16; i++) {
            uint32_t code = (idx >> (i * 2)) & 3u;
            pix[i][0] = pal_rgb[code][0];
            pix[i][1] = pal_rgb[code][1];
            pix[i][2] = pal_rgb[code][2];
            pix[i][3] = alpha[i];
        }
        uint8_t e0_1p[4], e1_1p[4], w_1p[16];
        float sse_1p = 0.0f;
        fit_1p_3b_weights(pix, true, e0_1p, e1_1p, w_1p, &sse_1p);

        static constexpr int kW2[4] = {0, 21, 43, 64};
        uint8_t qrgb0[3] = {g_q48[rgb0[0]].unq, g_q48[rgb0[1]].unq, g_q48[rgb0[2]].unq};
        uint8_t qrgb1[3] = {g_q48[rgb1[0]].unq, g_q48[rgb1[1]].unq, g_q48[rgb1[2]].unq};
        uint8_t qa0 = g_q48[min_a].unq, qa1 = g_q48[max_a].unq;
        float sse_2p = 0.0f;
        for (int i = 0; i < 16; i++) {
            int wr = kW2[w_rgb[i]], wa = kW2[w_a[i]];
            for (int c = 0; c < 3; c++) {
                int pred = ((int)qrgb0[c] * (64 - wr) + (int)qrgb1[c] * wr + 32) >> 6;
                float d = (float)pix[i][c] - (float)pred;
                sse_2p += d * d;
            }
            int preda = ((int)qa0 * (64 - wa) + (int)qa1 * wa + 32) >> 6;
            float da = (float)pix[i][3] - (float)preda;
            sse_2p += da * da;
        }
        if (sse_1p < sse_2p) {
            emit_1p_cem12_3b_r20(out, e0_1p, e1_1p, w_1p);
            return;
        }
    }

    emit_2p_cem12_r14(out, rgb0, rgb1, min_a, max_a, w_rgb, w_a);
}

static void transcode_bc2_block(const uint8_t *blk, uint8_t out[16]) {
    uint8_t alpha[16];
    for (int i = 0; i < 8; i++) {
        uint8_t b = blk[i];
        uint8_t a0 = b & 0xFu;
        uint8_t a1 = b >> 4;
        alpha[i * 2] = (uint8_t)((a0 << 4) | a0);
        alpha[i * 2 + 1] = (uint8_t)((a1 << 4) | a1);
    }
    transcode_color_with_alpha(blk + 8, alpha, out);
}

static void transcode_bc3_block(const uint8_t *blk, uint8_t out[16]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)blk[2 + i] << (i * 8);

    uint8_t alpha[16];
    uint8_t pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) {
        for (int i = 2; i < 8; i++) pal[i] = (uint8_t)(((8 - i) * (int)a0 + (i - 1) * (int)a1) / 7);
    } else {
        for (int i = 2; i < 6; i++) pal[i] = (uint8_t)(((6 - i) * (int)a0 + (i - 1) * (int)a1) / 5);
        pal[6] = 0u;
        pal[7] = 255u;
    }
    for (int i = 0; i < 16; i++) {
        uint8_t c = (uint8_t)((bits >> (i * 3)) & 7u);
        alpha[i] = pal[c];
    }
    transcode_color_with_alpha(blk + 8, alpha, out);
}

static void transcode_bc7_block(const uint8_t *blk, uint8_t out[16]) {
    uint8_t pix[16][4];
    bcn::DecodeBc7(blk, &pix[0][0], 0, 0, 4, 4);

    bool same = true;
    uint8_t min_a = pix[0][3], max_a = pix[0][3];
    for (int i = 1; i < 16; i++) {
        if (std::memcmp(pix[i], pix[0], 4) != 0) same = false;
        if (pix[i][3] < min_a) min_a = pix[i][3];
        if (pix[i][3] > max_a) max_a = pix[i][3];
    }
    if (same) {
        pack_void_extent(out, pix[0][0], pix[0][1], pix[0][2], pix[0][3]);
        return;
    }

    if (min_a == max_a) {
        uint8_t e0[4], e1[4], w[16];
        fit_1p_3b_weights(pix, false, e0, e1, w, nullptr);
        if (min_a == 255u) {
            emit_1p_cem8(out, 0x053u, 3, false, e0, e1, w);
        } else {
            // Convert 3-bit weights -> 2-bit or use mode 0x053 CEM 12 range 20 (exact alpha=min_a)
            e0[3] = min_a;
            e1[3] = min_a;
            emit_1p_cem12_3b_r20(out, e0, e1, w);
        }
        return;
    }

    // Alpha varies: compare 1-plane 3-bit CEM 12 (range 20) vs 2-plane 2-bit CEM 12 (range 14)
    uint8_t e0_1p[4], e1_1p[4], w_1p[16];
    float sse_1p = 0;
    fit_1p_3b_weights(pix, true, e0_1p, e1_1p, w_1p, &sse_1p);

    uint8_t e0_rgb[3], e1_rgb[3], w_rgb[16], w_a[16];
    float sse_rgb = 0, sse_a = 0;
    fit_rgb_2b(pix, e0_rgb, e1_rgb, w_rgb, &sse_rgb);
    uint8_t qa0 = g_q48[min_a].unq, qa1 = g_q48[max_a].unq;
    uint32_t span = (uint32_t)(max_a - min_a);
    static constexpr int kW2[4] = {0, 21, 43, 64};
    for (int i = 0; i < 16; i++) {
        uint8_t q = (uint8_t)(((uint32_t)(pix[i][3] - min_a) * 3u + (span >> 1)) / span);
        w_a[i] = q;
        int pred = ((int)qa0 * (64 - kW2[q]) + (int)qa1 * kW2[q] + 32) >> 6;
        float d = (float)pix[i][3] - (float)pred;
        sse_a += d * d;
    }

    if (sse_1p <= sse_rgb + sse_a) {
        emit_1p_cem12_3b_r20(out, e0_1p, e1_1p, w_1p);
    } else {
        emit_2p_cem12_r14(out, e0_rgb, e1_rgb, min_a, max_a, w_rgb, w_a);
    }
}

} // namespace

extern "C" void vka_bc_transcode_astc_rows(uint8_t bc_dec, const uint8_t *src, size_t src_pitch, uint8_t *dst,
                                           uint32_t width, uint32_t height, uint32_t y0_blk, uint32_t y1_blk) {
    if (!src || !dst || !width || !height || y0_blk >= y1_blk) return;
    ensure_tables();
    uint32_t bx = (width + 3u) / 4u;
    uint32_t by_max = (height + 3u) / 4u;
    if (y1_blk > by_max) y1_blk = by_max;
    size_t src_bpb = (bc_dec == VKA_BC1_RGB || bc_dec == VKA_BC1_RGBA) ? 8u : 16u;
    size_t dst_pitch = (size_t)bx * 16u;

    for (uint32_t by = y0_blk; by < y1_blk; by++) {
        const uint8_t *srow = src + (size_t)(by - y0_blk) * src_pitch;
        uint8_t *drow = dst + (size_t)(by - y0_blk) * dst_pitch;
        for (uint32_t x = 0; x < bx; x++) {
            const uint8_t *sblk = srow + (size_t)x * src_bpb;
            uint8_t *dblk = drow + (size_t)x * 16u;
            switch (bc_dec) {
            case VKA_BC1_RGB:
                transcode_bc1_block(sblk, dblk, true);
                break;
            case VKA_BC1_RGBA:
                transcode_bc1_block(sblk, dblk, false);
                break;
            case VKA_BC2:
                transcode_bc2_block(sblk, dblk);
                break;
            case VKA_BC3:
                transcode_bc3_block(sblk, dblk);
                break;
            case VKA_BC7:
                transcode_bc7_block(sblk, dblk);
                break;
            default:
                pack_void_extent(dblk, 0u, 0u, 0u, 0u);
                break;
            }
        }
    }
}
