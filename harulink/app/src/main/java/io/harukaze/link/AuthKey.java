package io.harukaze.link;

import android.util.Base64;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * Minimal OpenSSH Ed25519 private-key reader for HKTP/1 AUTH.
 *
 * <p>No remote-shell library and no third-party crypto provider is used. Only unencrypted
 * {@code openssh-key-v1} Ed25519 keys are accepted. The 32-byte seed stays in process memory
 * for signing and is wiped when the key is released.</p>
 */
final class AuthKey {
    /** Public key embedded in the public v1.0 HaruKaze hkd build. */
    static final String DEFAULT_PUBLIC_B64 =
            "AAAAC3NzaC1lZDI1NTE5AAAAIPOrzBDX/N9B8inWdtYHPNM6+x39/Ak6ZxSg384cETz3";

    /** Matching 32-byte Ed25519 seed for the public v1.0 out-of-the-box key pair. */
    private static final byte[] DEFAULT_PUBLIC_SEED = {
            (byte) 0xff, (byte) 0xf7, (byte) 0x96, (byte) 0xc0, (byte) 0xb4, (byte) 0xbd, (byte) 0xae, (byte) 0xec,
            (byte) 0x30, (byte) 0x07, (byte) 0xe7, (byte) 0x9c, (byte) 0xbb, (byte) 0xb9, (byte) 0x13, (byte) 0x57,
            (byte) 0x44, (byte) 0xb3, (byte) 0x68, (byte) 0x6d, (byte) 0xcb, (byte) 0x20, (byte) 0x09, (byte) 0x42,
            (byte) 0xab, (byte) 0x3d, (byte) 0x2c, (byte) 0x05, (byte) 0x04, (byte) 0xda, (byte) 0x1e, (byte) 0x89
    };

    static Key defaultPublicKey() throws IOException {
        return new Key(Arrays.copyOf(DEFAULT_PUBLIC_SEED, DEFAULT_PUBLIC_SEED.length),
                parseVerifierPublic(DEFAULT_PUBLIC_B64));
    }

    private static final byte[] MAGIC = "openssh-key-v1\0".getBytes(StandardCharsets.US_ASCII);
    private static final String PEM_BEGIN = "-----BEGIN OPENSSH PRIVATE KEY-----";
    private static final String PEM_END = "-----END OPENSSH PRIVATE KEY-----";

    static final class Key {
        private final byte[] seed;
        private final byte[] publicKey;

        Key(byte[] seed, byte[] publicKey) {
            this.seed = seed;
            this.publicKey = publicKey;
        }

        byte[] seed() { return seed; }
        byte[] publicKey() { return publicKey; }

        void destroy() {
            Arrays.fill(seed, (byte) 0);
        }
    }

    private AuthKey() { }

    static Key parsePrivateKey(byte[] pem) throws IOException {
        if (pem == null || pem.length == 0) throw new IOException("私钥为空");
        String text = new String(pem, StandardCharsets.US_ASCII);
        int begin = text.indexOf(PEM_BEGIN);
        int end = text.indexOf(PEM_END);
        if (begin < 0 || end <= begin) throw new IOException("需要无口令 OpenSSH Ed25519 私钥");
        String body = text.substring(begin + PEM_BEGIN.length(), end)
                .replaceAll("\\s", "");
        byte[] blob;
        try {
            blob = Base64.decode(body, Base64.DEFAULT);
        } catch (IllegalArgumentException e) {
            throw new IOException("OpenSSH 私钥 base64 损坏", e);
        }
        if (blob.length <= MAGIC.length) throw new IOException("OpenSSH 私钥容器过短");
        for (int i = 0; i < MAGIC.length; i++) {
            if (blob[i] != MAGIC[i]) throw new IOException("不是 openssh-key-v1 私钥");
        }

        Reader r = new Reader(blob, MAGIC.length);
        byte[] cipher = r.str();
        byte[] kdf = r.str();
        r.skip(); // kdf options
        if (!"none".equals(new String(cipher, StandardCharsets.US_ASCII))
                || !"none".equals(new String(kdf, StandardCharsets.US_ASCII))) {
            throw new IOException("私钥必须无口令（cipher/kdf=none）");
        }
        if (r.u32() < 1) throw new IOException("私钥不含密钥");
        byte[] publicBlob = r.str();
        byte[] privateSection = r.str();
        Arrays.fill(blob, (byte) 0);

        Reader p = new Reader(privateSection, 0);
        int check1 = p.u32();
        int check2 = p.u32();
        if (check1 != check2) throw new IOException("OpenSSH 私钥校验失败");
        byte[] type = p.str();
        if (!"ssh-ed25519".equals(new String(type, StandardCharsets.US_ASCII))) {
            throw new IOException("只接受 ssh-ed25519 私钥");
        }
        byte[] pub = p.str();
        byte[] secret = p.str();
        Arrays.fill(privateSection, (byte) 0);
        if (pub.length != 32 || secret.length < 32) throw new IOException("Ed25519 私钥长度异常");
        byte[] seed = Arrays.copyOf(secret, 32);
        byte[] publicKey = Arrays.copyOf(pub, 32);
        Arrays.fill(secret, (byte) 0);
        if (publicBlob.length < 32
                || !Arrays.equals(publicKey, Arrays.copyOfRange(publicBlob, publicBlob.length - 32, publicBlob.length))) {
            Arrays.fill(seed, (byte) 0);
            throw new IOException("私钥公钥体不一致");
        }
        return new Key(seed, publicKey);
    }

    /** Accepts a 64-hex key, a 32-byte base64 key, or an "ssh-ed25519 AAAA..." public line. */
    static byte[] parseVerifierPublic(String text) throws IOException {
        if (text == null) throw new IOException("缺少车机公钥");
        String s = text.trim();
        if (s.startsWith("ssh-ed25519") && s.contains(" ")) {
            String[] parts = s.split("\\s+");
            if (parts.length < 2) throw new IOException("ssh-ed25519 公钥行不完整");
            s = parts[1];
        } else {
            s = s.replaceAll("\\s", "");
        }
        if (s.matches("[0-9a-fA-F]{64}")) return decodeHex(s);
        byte[] blob;
        try {
            blob = Base64.decode(s, Base64.DEFAULT);
        } catch (IllegalArgumentException e) {
            throw new IOException("车机公钥既不是 64 位 hex 也不是合法 base64", e);
        }
        if (blob.length < 32) throw new IOException("车机公钥长度不足 32 字节");
        return Arrays.copyOfRange(blob, blob.length - 32, blob.length);
    }

    private static byte[] decodeHex(String s) throws IOException {
        byte[] out = new byte[32];
        for (int i = 0; i < 32; i++) {
            int hi = Character.digit(s.charAt(i * 2), 16);
            int lo = Character.digit(s.charAt(i * 2 + 1), 16);
            if (hi < 0 || lo < 0) throw new IOException("车机公钥 hex 损坏");
            out[i] = (byte) ((hi << 4) | lo);
        }
        return out;
    }

    private static final class Reader {
        private final byte[] b;
        private int p;

        Reader(byte[] b, int p) { this.b = b; this.p = p; }

        int u32() throws IOException {
            if (p + 4 > b.length) throw new IOException("私钥容器截断");
            int v = ((b[p] & 0xff) << 24) | ((b[p + 1] & 0xff) << 16)
                    | ((b[p + 2] & 0xff) << 8) | (b[p + 3] & 0xff);
            p += 4;
            return v;
        }

        byte[] str() throws IOException {
            int len = u32();
            if (len < 0 || p + len > b.length) throw new IOException("私钥字段长度异常");
            byte[] out = Arrays.copyOfRange(b, p, p + len);
            p += len;
            return out;
        }

        void skip() throws IOException {
            int len = u32();
            if (len < 0 || p + len > b.length) throw new IOException("私钥字段长度异常");
            p += len;
        }
    }
}
