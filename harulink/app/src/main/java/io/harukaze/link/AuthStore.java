package io.harukaze.link;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Arrays;

/** Local-only AUTH material. The dashboard public key is fixed by hkd and never shown in UI. */
final class AuthStore {
    private static final String PREFS = "harulink";
    private static final String KEY_URI = "keyUri";
    private static final int MAX_KEY_BYTES = 32 * 1024;

    private AuthStore() { }

    static void saveKeyUri(Context context, Uri uri) {
        SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        prefs.edit().putString(KEY_URI, uri.toString()).apply();
    }

    static AuthKey.Key load(Context context) throws IOException {
        SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        String value = prefs.getString(KEY_URI, null);
        if (value == null || value.isEmpty()) {
            throw new IOException("请先导入车主授权的无口令 OpenSSH Ed25519 私钥");
        }
        byte[] pem = readUri(context, Uri.parse(value), MAX_KEY_BYTES);
        try {
            return AuthKey.parsePrivateKey(pem);
        } finally {
            Arrays.fill(pem, (byte) 0);
        }
    }

    static HaruKazeClient.Signer signer(AuthKey.Key key) throws IOException {
        byte[] verifier = AuthKey.parseVerifierPublic(AuthKey.DEFAULT_PUBLIC_B64);
        if (!Arrays.equals(verifier, key.publicKey())) {
            throw new IOException("导入的私钥与 hkd 内置授权公钥不匹配");
        }
        return message -> HkEd25519.signHkd(message, key.seed(), verifier);
    }

    private static byte[] readUri(Context context, Uri uri, int max) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        try (InputStream in = context.getContentResolver().openInputStream(uri)) {
            if (in == null) throw new IOException("无法读取选定的私钥文件");
            int n;
            while ((n = in.read(buf)) > 0) {
                if (out.size() + n > max) throw new IOException("私钥文件超过 " + max + " B");
                out.write(buf, 0, n);
            }
        }
        return out.toByteArray();
    }
}
