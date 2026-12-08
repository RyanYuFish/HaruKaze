/* Self-contained public-domain TweetNaCl Ed25519 (sign + verify) & FIPS 180-4 SHA-256 / SHA-512.
 * Zero external dependencies; portable across 32-bit ARMv7 hard-float and 64-bit POSIX hosts.
 */
#ifndef HARUKAZE_ED25519_SHA_H
#define HARUKAZE_ED25519_SHA_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ===================== SHA-256 (streaming) ===================== */
typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buffer[64];
} hk_sha256_ctx;

static const uint32_t hk_k256[64] = {
    0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
    0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
    0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
    0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
    0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
    0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
    0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
    0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
};

static inline uint32_t hk_rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void hk_sha256_transform(uint32_t st[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = hk_rotr32(w[i - 15], 7) ^ hk_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = hk_rotr32(w[i - 2], 17) ^ hk_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = hk_rotr32(e, 6) ^ hk_rotr32(e, 11) ^ hk_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + hk_k256[i] + w[i];
        uint32_t S0 = hk_rotr32(a, 2) ^ hk_rotr32(a, 13) ^ hk_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static inline void hk_sha256_init(hk_sha256_ctx *ctx) {
    ctx->state[0] = 0x6a09e667U; ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U; ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU; ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU; ctx->state[7] = 0x5be0cd19U;
    ctx->bitcount = 0;
}

static inline void hk_sha256_update(hk_sha256_ctx *ctx, const uint8_t *data, size_t len) {
    size_t idx = (size_t)((ctx->bitcount >> 3) & 63U);
    ctx->bitcount += (uint64_t)len << 3;
    size_t i = 0;
    if (idx) {
        size_t fill = 64 - idx;
        if (len < fill) { memcpy(ctx->buffer + idx, data, len); return; }
        memcpy(ctx->buffer + idx, data, fill);
        hk_sha256_transform(ctx->state, ctx->buffer);
        i = fill;
    }
    for (; i + 64 <= len; i += 64) hk_sha256_transform(ctx->state, data + i);
    if (i < len) memcpy(ctx->buffer, data + i, len - i);
}

static inline void hk_sha256_final(hk_sha256_ctx *ctx, uint8_t out[32]) {
    size_t idx = (size_t)((ctx->bitcount >> 3) & 63U);
    ctx->buffer[idx++] = 0x80;
    if (idx > 56) {
        memset(ctx->buffer + idx, 0, 64 - idx);
        hk_sha256_transform(ctx->state, ctx->buffer);
        idx = 0;
    }
    memset(ctx->buffer + idx, 0, 56 - idx);
    for (int i = 0; i < 8; ++i) ctx->buffer[56 + i] = (uint8_t)(ctx->bitcount >> (56 - i * 8));
    hk_sha256_transform(ctx->state, ctx->buffer);
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

/* ===================== TweetNaCl SHA-512 & Ed25519 ===================== */
typedef int64_t hk_gf[16];

static const uint64_t hk_K512[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
};

static inline uint64_t hk_rotr64(uint64_t x, int c) { return (x >> c) | (x << (64 - c)); }
static inline uint64_t hk_ld64be(const uint8_t *x) {
    uint64_t u = 0;
    for (int i = 0; i < 8; ++i) u = (u << 8) | x[i];
    return u;
}
static inline void hk_st64be(uint8_t *x, uint64_t u) {
    for (int i = 7; i >= 0; --i) { x[i] = (uint8_t)u; u >>= 8; }
}

static size_t hk_sha512_blocks(uint8_t *x, const uint8_t *m, size_t n) {
    uint64_t z[8], b[8], a[8], w[16], t;
    for (int i = 0; i < 8; ++i) z[i] = a[i] = hk_ld64be(x + 8 * i);
    while (n >= 128) {
        for (int i = 0; i < 16; ++i) w[i] = hk_ld64be(m + 8 * i);
        for (int i = 0; i < 80; ++i) {
            for (int j = 0; j < 8; ++j) b[j] = a[j];
            t = a[7] + (hk_rotr64(a[4], 14) ^ hk_rotr64(a[4], 18) ^ hk_rotr64(a[4], 41))
              + ((a[4] & a[5]) ^ (~a[4] & a[6])) + hk_K512[i] + w[i & 15];
            a[7] = t + (hk_rotr64(a[0], 28) ^ hk_rotr64(a[0], 34) ^ hk_rotr64(a[0], 39))
                 + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
            a[3] = b[3] + t;
            for (int j = 0; j < 8; ++j) a[(j + 1) & 7] = b[j];
            if ((i & 15) == 15) {
                for (int j = 0; j < 16; ++j) {
                    uint64_t w1 = w[(j + 1) & 15], w14 = w[(j + 14) & 15];
                    w[j] += w[(j + 9) & 15]
                         + (hk_rotr64(w1, 1) ^ hk_rotr64(w1, 8) ^ (w1 >> 7))
                         + (hk_rotr64(w14, 19) ^ hk_rotr64(w14, 61) ^ (w14 >> 6));
                }
            }
        }
        for (int i = 0; i < 8; ++i) { a[i] += z[i]; z[i] = a[i]; }
        m += 128;
        n -= 128;
    }
    for (int i = 0; i < 8; ++i) hk_st64be(x + 8 * i, z[i]);
    return n;
}

static void hk_sha512(uint8_t out[64], const uint8_t *m, size_t n) {
    static const uint8_t iv[64] = {
        0x6a,0x09,0xe6,0x67,0xf3,0xbc,0xc9,0x08,0xbb,0x67,0xae,0x85,0x84,0xca,0xa7,0x3b,
        0x3c,0x6e,0xf3,0x72,0xfe,0x94,0xf8,0x2b,0xa5,0x4f,0xf5,0x3a,0x5f,0x1d,0x36,0xf1,
        0x51,0x0e,0x52,0x7f,0xad,0xe6,0x82,0xd1,0x9b,0x05,0x68,0x8c,0x2b,0x3e,0x6c,0x1f,
        0x1f,0x83,0xd9,0xab,0xfb,0x41,0xbd,0x6b,0x5b,0xe0,0xcd,0x19,0x13,0x7e,0x21,0x79
    };
    uint8_t h[64], x[256];
    size_t b = n;
    memcpy(h, iv, 64);
    hk_sha512_blocks(h, m, n);
    m += n - (n & 127U);
    n &= 127U;
    memset(x, 0, sizeof(x));
    for (size_t i = 0; i < n; ++i) x[i] = m[i];
    x[n] = 128;
    size_t pad_len = (n < 112) ? 128 : 256;
    hk_st64be(x + pad_len - 8, (uint64_t)b << 3);
    hk_sha512_blocks(h, x, pad_len);
    memcpy(out, h, 64);
}

static const hk_gf hk_gf0 = {0}, hk_gf1 = {1};
static const hk_gf hk_D2 = {0xf159,0x26b2,0x9b94,0xebd6,0xb156,0x8283,0x149a,0x00e0,0xd130,0xeef3,0x80f2,0x198e,0xfce7,0x56df,0xd9dc,0x2406};
static const hk_gf hk_D  = {0x78a3,0x1359,0x4dca,0x75eb,0xd8ab,0x4141,0x0a4d,0x0070,0xe898,0x7779,0x4079,0x8cc7,0xfe73,0x2b6f,0x6cee,0x5203};
static const hk_gf hk_X  = {0xd51a,0x8f25,0x2d60,0xc956,0xa7b2,0x9525,0xc760,0x692c,0xdc5c,0xfdd6,0xe231,0xc0a4,0x53fe,0xcd6e,0x36d3,0x2169};
static const hk_gf hk_Y  = {0x6658,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666};
static const hk_gf hk_I  = {0xa0b0,0x4a0e,0x1b27,0xc4ee,0xe478,0xad2f,0x1806,0x2f43,0xd7a7,0x3dfb,0x0099,0x2b4d,0xdf0b,0x4fc1,0x2480,0x2b83};
static const uint64_t hk_L[32] = {0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10};

static inline void hk_set25519(hk_gf r, const hk_gf a) { for (int i = 0; i < 16; ++i) r[i] = a[i]; }
static inline void hk_car25519(hk_gf o) {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}
static inline void hk_sel25519(hk_gf p, hk_gf q, int b) {
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; ++i) { int64_t t = c & (p[i] ^ q[i]); p[i] ^= t; q[i] ^= t; }
}
static void hk_pack25519(uint8_t o[32], const hk_gf n) {
    hk_gf m, t;
    hk_set25519(t, n);
    hk_car25519(t); hk_car25519(t); hk_car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) { m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1); m[i - 1] &= 0xffff; }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        hk_sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) { o[2 * i] = (uint8_t)(t[i] & 0xff); o[2 * i + 1] = (uint8_t)(t[i] >> 8); }
}
static int hk_neq25519(const hk_gf a, const hk_gf b) {
    uint8_t c[32], d[32], r = 0;
    hk_pack25519(c, a); hk_pack25519(d, b);
    for (int i = 0; i < 32; ++i) r |= c[i] ^ d[i];
    return r != 0;
}
static uint8_t hk_par25519(const hk_gf a) { uint8_t d[32]; hk_pack25519(d, a); return d[0] & 1; }
static void hk_unpack25519(hk_gf o, const uint8_t n[32]) {
    for (int i = 0; i < 16; ++i) o[i] = n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}
static inline void hk_A(hk_gf o, const hk_gf a, const hk_gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
static inline void hk_Z(hk_gf o, const hk_gf a, const hk_gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }
static void hk_M(hk_gf o, const hk_gf a, const hk_gf b) {
    int64_t t[31] = {0};
    for (int i = 0; i < 16; ++i) for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    hk_car25519(o); hk_car25519(o);
}
static inline void hk_S(hk_gf o, const hk_gf a) { hk_M(o, a, a); }
static void hk_inv25519(hk_gf o, const hk_gf i) {
    hk_gf c; hk_set25519(c, i);
    for (int a = 253; a >= 0; --a) { hk_S(c, c); if (a != 2 && a != 4) hk_M(c, c, i); }
    hk_set25519(o, c);
}
static void hk_pow2523(hk_gf o, const hk_gf i) {
    hk_gf c; hk_set25519(c, i);
    for (int a = 250; a >= 0; --a) { hk_S(c, c); if (a != 1) hk_M(c, c, i); }
    hk_set25519(o, c);
}
static void hk_add(hk_gf p[4], hk_gf q[4]) {
    hk_gf a, b, c, d, t, e, f, g, h;
    hk_Z(a, p[1], p[0]); hk_Z(t, q[1], q[0]); hk_M(a, a, t);
    hk_A(b, p[0], p[1]); hk_A(t, q[0], q[1]); hk_M(b, b, t);
    hk_M(c, p[3], q[3]); hk_M(c, c, hk_D2);
    hk_M(d, p[2], q[2]); hk_A(d, d, d);
    hk_Z(e, b, a); hk_Z(f, d, c); hk_A(g, d, c); hk_A(h, b, a);
    hk_M(p[0], e, f); hk_M(p[1], h, g); hk_M(p[2], g, f); hk_M(p[3], e, h);
}
static void hk_cswap(hk_gf p[4], hk_gf q[4], uint8_t b) {
    for (int i = 0; i < 4; ++i) hk_sel25519(p[i], q[i], b);
}
static void hk_pack(uint8_t r[32], hk_gf p[4]) {
    hk_gf tx, ty, zi;
    hk_inv25519(zi, p[2]); hk_M(tx, p[0], zi); hk_M(ty, p[1], zi);
    hk_pack25519(r, ty);
    r[31] ^= hk_par25519(tx) << 7;
}
static void hk_scalarmult(hk_gf p[4], hk_gf q[4], const uint8_t s[32]) {
    hk_set25519(p[0], hk_gf0); hk_set25519(p[1], hk_gf1);
    hk_set25519(p[2], hk_gf1); hk_set25519(p[3], hk_gf0);
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        hk_cswap(p, q, b); hk_add(q, p); hk_add(p, p); hk_cswap(p, q, b);
    }
}
static void hk_scalarbase(hk_gf p[4], const uint8_t s[32]) {
    hk_gf q[4];
    hk_set25519(q[0], hk_X); hk_set25519(q[1], hk_Y);
    hk_set25519(q[2], hk_gf1); hk_M(q[3], hk_X, hk_Y);
    hk_scalarmult(p, q, s);
}
static int hk_unpackneg(hk_gf r[4], const uint8_t p[32]) {
    hk_gf t, chk, num, den, den2, den4, den6;
    hk_set25519(r[2], hk_gf1);
    hk_unpack25519(r[1], p);
    hk_S(num, r[1]); hk_M(den, num, hk_D); hk_Z(num, num, r[2]); hk_A(den, r[2], den);
    hk_S(den2, den); hk_S(den4, den2); hk_M(den6, den4, den2);
    hk_M(t, den6, num); hk_M(t, t, den);
    hk_pow2523(t, t); hk_M(t, t, num); hk_M(t, t, den); hk_M(t, t, den); hk_M(r[0], t, den);
    hk_S(chk, r[0]); hk_M(chk, chk, den);
    if (hk_neq25519(chk, num)) hk_M(r[0], r[0], hk_I);
    hk_S(chk, r[0]); hk_M(chk, chk, den);
    if (hk_neq25519(chk, num)) return -1;
    if (hk_par25519(r[0]) == (p[31] >> 7)) hk_Z(r[0], hk_gf0, r[0]);
    hk_M(r[3], r[0], r[1]);
    return 0;
}
static void hk_modL(uint8_t r[32], int64_t x[64]) {
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        for (int j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * (int64_t)hk_L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry << 8;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * (int64_t)hk_L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j) x[j] -= carry * (int64_t)hk_L[j];
    for (int i = 0; i < 32; ++i) { x[i + 1] += x[i] >> 8; r[i] = (uint8_t)(x[i] & 255); }
}
static void hk_reduce(uint8_t r[64]) {
    int64_t x[64];
    for (int i = 0; i < 64; ++i) x[i] = (uint64_t)r[i];
    memset(r, 0, 64);
    hk_modL(r, x);
}

/* Verify detached 64-byte Ed25519 signature over msg[0..mlen-1] against 32-byte pk. Returns 0 on valid. */
static int hk_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32]) {
    if (mlen > 4096) return -1;
    hk_gf p[4], q[4];
    if (hk_unpackneg(q, pk) != 0) return -1;
    uint8_t buf[64 + 4096], h[64], rcheck[32];
    memcpy(buf, sig, 32);
    memcpy(buf + 32, pk, 32);
    memcpy(buf + 64, msg, mlen);
    hk_sha512(h, buf, mlen + 64);
    hk_reduce(h);
    hk_scalarmult(p, q, h);
    hk_scalarbase(q, sig + 32);
    hk_add(p, q);
    hk_pack(rcheck, p);
    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) diff |= sig[i] ^ rcheck[i];
    return diff == 0 ? 0 : -1;
}

/* Derive 32-byte Ed25519 public key from 32-byte secret seed. */
static void hk_ed25519_pubkey_from_seed(uint8_t pk[32], const uint8_t seed[32]) {
    uint8_t d[64];
    hk_gf p[4];
    hk_sha512(d, seed, 32);
    d[0] &= 248; d[31] &= 127; d[31] |= 64;
    hk_scalarbase(p, d);
    hk_pack(pk, p);
}

/* Sign msg[0..mlen-1] with 32-byte Ed25519 seed + 32-byte pk -> 64-byte detached sig. */
static int hk_ed25519_sign_seed(uint8_t sig[64], const uint8_t *msg, size_t mlen,
                                const uint8_t seed[32], const uint8_t pk[32]) {
    if (mlen > 4096) return -1;
    uint8_t d[64], buf[64 + 4096], r[64], hram[64];
    int64_t x[64];
    hk_gf p[4];
    hk_sha512(d, seed, 32);
    d[0] &= 248; d[31] &= 127; d[31] |= 64;
    memcpy(buf + 32, d + 32, 32);
    memcpy(buf + 64, msg, mlen);
    hk_sha512(r, buf + 32, mlen + 32);
    hk_reduce(r);
    hk_scalarbase(p, r);
    hk_pack(sig, p);
    memcpy(buf, sig, 32);
    memcpy(buf + 32, pk, 32);
    hk_sha512(hram, buf, mlen + 64);
    hk_reduce(hram);
    for (int i = 0; i < 64; ++i) x[i] = 0;
    for (int i = 0; i < 32; ++i) x[i] = (uint64_t)r[i];
    for (int i = 0; i < 32; ++i) for (int j = 0; j < 32; ++j) x[i + j] += hram[i] * (uint64_t)d[j];
    hk_modL(sig + 32, x);
    return 0;
}

#endif /* HARUKAZE_ED25519_SHA_H */
