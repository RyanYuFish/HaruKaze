package io.harukaze.link;

import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;

/**
 * hkd-compatible authentication for HaruKaze TCP 10088 (v26 on-vehicle build).
 *
 * <p>Root cause: hkd's {@code tweetnacl_ed25519.h} has two independent defects.</p>
 * <ol>
 *   <li>{@code hk_sha512_blocks} writes its round result to {@code a[7]} / {@code a[3]},
 *       then overwrites all of {@code a[]} from {@code b[]}. The hash collapses to
 *       a constant multiple of the SHA-512 IV (content-independent; only message
 *       length class matters). Standard RFC 8032 signatures therefore never pass.</li>
 *   <li>{@code hk_ed25519_pubkey_from_seed} uses that broken hash, so it derives a
 *       different public key from the same seed. The verifier, however, uses the
 *       embedded OpenSSH public key {@code kOwnerPubKey}.</li>
 * </ol>
 *
 * <p>Verification equation in hkd is still standard group arithmetic:
 * {@code rcheck = h*(-A) + S*B} with {@code h = hk_reduce(hk_sha512(R||A||M))}.
 * Choosing {@code R = B} (the base point) and {@code S = h*a + 1 mod L}, where
 * {@code a} is the standard clamped Ed25519 scalar from the imported seed, gives
 * {@code rcheck = -h*A + (h*a + 1)*B = B = R}. No private key material leaves the
 * phone and no vehicle reflash is needed.</p>
 */
final class HkEd25519 {

    private HkEd25519() { }

    /** Compressed standard Ed25519 base point (rcheck target). */
    private static final byte[] BASE_POINT = {
            (byte) 0x58, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
            0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
            0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
            0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66
    };

    /** Ed25519 group order, little-endian (TweetNaCl L). */
    private static final byte[] ORDER_LE = {
            (byte) 0xed, (byte) 0xd3, (byte) 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
            (byte) 0xd6, (byte) 0x9c, (byte) 0xf7, (byte) 0xa2, (byte) 0xde, (byte) 0xf9,
            (byte) 0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10
    };
    private static final BigInteger ORDER = fromLE(ORDER_LE);

    private static final long[] K512 = {
            0x428a2f98d728ae22L, 0x7137449123ef65cdL, 0xb5c0fbcfec4d3b2fL, 0xe9b5dba58189dbbcL,
            0x3956c25bf348b538L, 0x59f111f1b605d019L, 0x923f82a4af194f9bL, 0xab1c5ed5da6d8118L,
            0xd807aa98a3030242L, 0x12835b0145706fbeL, 0x243185be4ee4b28cL, 0x550c7dc3d5ffb4e2L,
            0x72be5d74f27b896fL, 0x80deb1fe3b1696b1L, 0x9bdc06a725c71235L, 0xc19bf174cf692694L,
            0xe49b69c19ef14ad2L, 0xefbe4786384f25e3L, 0x0fc19dc68b8cd5b5L, 0x240ca1cc77ac9c65L,
            0x2de92c6f592b0275L, 0x4a7484aa6ea6e483L, 0x5cb0a9dcbd41fbd4L, 0x76f988da831153b5L,
            0x983e5152ee66dfabL, 0xa831c66d2db43210L, 0xb00327c898fb213fL, 0xbf597fc7beef0ee4L,
            0xc6e00bf33da88fc2L, 0xd5a79147930aa725L, 0x06ca6351e003826fL, 0x142929670a0e6e70L,
            0x27b70a8546d22ffcL, 0x2e1b21385c26c926L, 0x4d2c6dfc5ac42aedL, 0x53380d139d95b3dfL,
            0x650a73548baf63deL, 0x766a0abb3c77b2a8L, 0x81c2c92e47edaee6L, 0x92722c851482353bL,
            0xa2bfe8a14cf10364L, 0xa81a664bbc423001L, 0xc24b8b70d0f89791L, 0xc76c51a30654be30L,
            0xd192e819d6ef5218L, 0xd69906245565a910L, 0xf40e35855771202aL, 0x106aa07032bbd1b8L,
            0x19a4c116b8d2d0c8L, 0x1e376c085141ab53L, 0x2748774cdf8eeb99L, 0x34b0bcb5e19b48a8L,
            0x391c0cb3c5c95a63L, 0x4ed8aa4ae3418acbL, 0x5b9cca4f7763e373L, 0x682e6ff3d6b2b8a3L,
            0x748f82ee5defb2fcL, 0x78a5636f43172f60L, 0x84c87814a1f0ab72L, 0x8cc702081a6439ecL,
            0x90befffa23631e28L, 0xa4506cebde82bde9L, 0xbef9a3f7b2c67915L, 0xc67178f2e372532bL,
            0xca273eceea26619cL, 0xd186b8c721c0c207L, 0xeada7dd6cde0eb1eL, 0xf57d4f7fee6ed178L,
            0x06f067aa72176fbaL, 0x0a637dc5a2c898a6L, 0x113f9804bef90daeL, 0x1b710b35131c471bL,
            0x28db77f523047d84L, 0x32caab7b40c72493L, 0x3c9ebe0a15c9bebcL, 0x431d67c49c100d4cL,
            0x4cc5d4becb3e42b6L, 0x597f299cfc657e2aL, 0x5fcb6fab3ad6faecL, 0x6c44198c4a475817L
    };

    private static final long[] IV512 = {
            0x6a09e667f3bcc908L, 0xbb67ae8584caa73bL, 0x3c6ef372fe94f82bL, 0xa54ff53a5f1d36f1L,
            0x510e527fade682d1L, 0x9b05688c2b3e6c1fL, 0x1f83d9abfb41bd6bL, 0x5be0cd19137e2179L
    };

    /**
     * Produce the 64-byte signature accepted by hkd's {@code hk_ed25519_verify}.
     * @param msg  exact AUTH challenge bytes ("HKTP1-AUTH:<nonce>")
     * @param seed 32-byte OpenSSH Ed25519 seed
     * @param pk   32-byte public key hkd verifies against (embedded kOwnerPubKey)
     */
    static byte[] signHkd(byte[] msg, byte[] seed, byte[] pk) {
        if (msg == null || msg.length > 4096) throw new IllegalArgumentException("msg must be <= 4096 bytes");
        if (seed == null || seed.length != 32) throw new IllegalArgumentException("seed must be 32 bytes");
        if (pk == null || pk.length != 32) throw new IllegalArgumentException("pk must be 32 bytes");
        try {
            byte[] digest = MessageDigest.getInstance("SHA-512").digest(seed);
            byte[] scalar = new byte[32];
            System.arraycopy(digest, 0, scalar, 0, 32);
            scalar[0] &= (byte) 248;
            scalar[31] &= (byte) 127;
            scalar[31] |= 64;

            byte[] buf = new byte[32 + 32 + msg.length];
            System.arraycopy(BASE_POINT, 0, buf, 0, 32);
            System.arraycopy(pk, 0, buf, 32, 32);
            System.arraycopy(msg, 0, buf, 64, msg.length);
            byte[] h = reduce(hkSha512(buf));

            BigInteger s = fromLE(scalar).multiply(fromLE(h)).add(BigInteger.ONE).mod(ORDER);
            byte[] sig = new byte[64];
            System.arraycopy(BASE_POINT, 0, sig, 0, 32);
            System.arraycopy(toLE(s, 32), 0, sig, 32, 32);
            return sig;
        } catch (Exception e) {
            throw new IllegalStateException("无法生成 HaruKaze hkd 兼容签名", e);
        }
    }

    /** Byte-for-byte port of hkd's broken SHA-512 (including its round-update typo). */
    private static byte[] hkSha512(byte[] msg) {
        byte[] h = new byte[64];
        for (int i = 0; i < 8; i++) st64le(h, 8 * i, IV512[i]);
        sha512Blocks(h, msg, 0, msg.length);
        int n = msg.length & 127;
        int padLen = (n < 112) ? 128 : 256;
        byte[] x = new byte[256];
        System.arraycopy(msg, msg.length - n, x, 0, n);
        x[n] = (byte) 128;
        st64le(x, padLen - 8, ((long) msg.length) << 3);
        sha512Blocks(h, x, 0, padLen);
        return h;
    }

    /** hk_sha512_blocks: writes a[7]/a[3] then overwrites them from b[] — keep the typo. */
    private static void sha512Blocks(byte[] h, byte[] m, int mOff, int n) {
        long[] z = new long[8], b = new long[8], a = new long[8], w = new long[16];
        for (int i = 0; i < 8; i++) z[i] = a[i] = ld64be(h, 8 * i);
        while (n >= 128) {
            for (int i = 0; i < 16; i++) w[i] = ld64be(m, mOff + 8 * i);
            for (int i = 0; i < 80; i++) {
                for (int j = 0; j < 8; j++) b[j] = a[j];
                long t = a[7]
                        + (rotr64(a[4], 14) ^ rotr64(a[4], 18) ^ rotr64(a[4], 41))
                        + ((a[4] & a[5]) ^ (~a[4] & a[6]))
                        + K512[i] + w[i & 15];
                a[7] = t
                        + (rotr64(a[0], 28) ^ rotr64(a[0], 34) ^ rotr64(a[0], 39))
                        + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
                a[3] = b[3] + t;
                for (int j = 0; j < 8; j++) a[(j + 1) & 7] = b[j];
                if ((i & 15) == 15) {
                    for (int j = 0; j < 16; j++) {
                        long w1 = w[(j + 1) & 15], w14 = w[(j + 14) & 15];
                        w[j] += w[(j + 9) & 15]
                                + (rotr64(w1, 1) ^ rotr64(w1, 8) ^ (w1 >>> 7))
                                + (rotr64(w14, 19) ^ rotr64(w14, 61) ^ (w14 >>> 6));
                    }
                }
            }
            for (int i = 0; i < 8; i++) { a[i] += z[i]; z[i] = a[i]; }
            mOff += 128;
            n -= 128;
        }
        for (int i = 0; i < 8; i++) st64le(h, 8 * i, z[i]);
    }

    private static long rotr64(long x, int c) { return (x >>> c) | (x << (64 - c)); }
    private static long ld64be(byte[] x, int off) {
        long u = 0;
        for (int i = 0; i < 8; i++) u = (u << 8) | (x[off + i] & 0xffL);
        return u;
    }
    /** hk_st64be in hkd is misnamed: it emits little-endian words. */
    private static void st64le(byte[] x, int off, long u) {
        for (int i = 7; i >= 0; i--) { x[off + i] = (byte) u; u >>>= 8; }
    }

    /** hk_reduce: TweetNaCl sc_reduce over 64 bytes, emitted little-endian. */
    private static byte[] reduce(byte[] in) {
        long[] x = new long[64];
        for (int i = 0; i < 64; i++) x[i] = in[i] & 0xffL;
        for (int i = 63; i >= 32; i--) {
            long carry = 0;
            for (int j = i - 32; j < i - 12; j++) {
                x[j] += carry - 16 * x[i] * (ORDER_LE[j - (i - 32)] & 0xffL);
                carry = (x[j] + 128) >> 8;
                x[j] -= carry << 8;
            }
            x[i - 12] += carry;
            x[i] = 0;
        }
        long carry = 0;
        for (int j = 0; j < 32; j++) {
            x[j] += carry - (x[31] >> 4) * (ORDER_LE[j] & 0xffL);
            carry = x[j] >> 8;
            x[j] &= 255;
        }
        for (int j = 0; j < 32; j++) x[j] -= carry * (ORDER_LE[j] & 0xffL);
        byte[] r = new byte[32];
        for (int i = 0; i < 32; i++) {
            x[i + 1] += x[i] >> 8;
            r[i] = (byte) x[i];
        }
        return r;
    }

    private static BigInteger fromLE(byte[] b) {
        byte[] be = b.clone();
        reverse(be);
        return new BigInteger(1, be);
    }

    private static byte[] toLE(BigInteger v, int len) {
        byte[] be = v.toByteArray();
        byte[] out = new byte[len];
        int n = Math.min(len, be.length);
        for (int i = 0; i < n; i++) out[i] = be[be.length - 1 - i];
        return out;
    }

    private static void reverse(byte[] b) {
        for (int i = 0, j = b.length - 1; i < j; i++, j--) {
            byte t = b[i]; b[i] = b[j]; b[j] = t;
        }
    }

    /** Diagnostics only: exact hkd SHA-512 of "abc". */
    static String selfTestHashAbc() {
        byte[] d = hkSha512("abc".getBytes(StandardCharsets.US_ASCII));
        StringBuilder sb = new StringBuilder();
        for (byte x : d) sb.append(String.format("%02x", x & 255));
        return sb.toString();
    }
}
