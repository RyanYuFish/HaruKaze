package io.harukaze.link;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.GZIPInputStream;

/**
 * HaruKaze 专有端口互联与 .hkp 推包客户端（TCP 10088 · HKTP/1 车机二进制分帧协议）。
 *
 * <p>设计要点：</p>
 * <ul>
 *   <li><b>避开 SSH 22 端口</b>：使用专有 P2P 端口 {@code 10088}（紧邻车机 P2P 工具端口 10086，
 *       避开 22 SSH、5555 ADB、10086 固件刷写、10920-10922 投屏与 10950 OTA），无需开启 dropbear
 *       root shell；不建立 SSH 会话，仅用车主导入的 Ed25519 seed 在本地完成 hkd AUTH，私钥不上传、
 *       不落日志、不打包，车端零任意命令执行面。</li>
 *   <li><b>车机原生 10 字节分帧协议（HKTP/1）</b>：融合 10086 轻量直连与 AE5i/AE7 平台原生
 *       {@code socket_l} 10 字节头分帧模型（{@code [0x48 'H'][chan][cmd u32 BE][len u32 BE][payload]}），
 *       64 KiB 数据帧流式传输，彻底消除 10086 裸 {@code recv()} 粘包乱码与数秒硬延时，并具备逐阶段
 *       {@code code="1"} 门控 ACK 与整包 SHA-256 强校验。</li>
 *   <li><b>本地预检（Pre-flight）</b>：发包前在手机侧流式解压校验 {@code .hkp}（tar.gz）内的
 *       {@code manifest.json}（schema=1）、{@code files[]} 逐项 size/SHA-256 与进程/运行时 ELF 头，
 *       同时支持普通应用（{@code kind="process"}）与框架热更新（{@code kind="runtime"}），不合格不发一字节。</li>
 * </ul>
 */
public final class HaruKazeClient {

    /** HaruKaze 专有 P2P 传输端口（0x2768），与 SSH 22 / OTA 10086 / 10950 严格隔离。 */
    public static final int DEFAULT_PORT = 10088;

    /** 单帧最大载荷（64 KiB，与车机官方通道实证块长一致）。 */
    public static final int CHUNK_SIZE = 65536;

    /** 单个 .hkp 包体积上限（8 MiB，对齐车端 hk-install 与 HKP-SPEC）。 */
    public static final long MAX_HKP_BYTES = 8L * 1024L * 1024L;

    /** 10088 文件通道单文件上限（与车端 hkd 白名单一致）。 */
    public static final long MAX_FILE_BYTES = 8L * 1024L * 1024L;

    /** 图形化文件管理器的起始绝对路径；客户端会映射为车端白名单内的相对路径。 */
    public static final String HARUKAZE_ROOT_ABS = "/media/flash/userdata/harukaze/";

    /** 运行时热更新包的唯一 id（HKP-SPEC §5 / RUNTIME-UPDATE.md）。 */
    public static final String RUNTIME_ID = "harukaze-runtime";
    private static final String RUNTIME_LIB = "lib/libharukaze.so";
    private static final String RUNTIME_INSTALLER = "bin/hk-install";
    private static final String RUNTIME_HKD = "bin/hkd";
    private static final String RUNTIME_THEME = "bin/hk-theme";
    private static final String RUNTIME_ANIM = "bin/hk-anim-apply";
    private static final String RUNTIME_ICON = "res/icon.png";
    private static final String THEME_CONFIG_FILE = "theme.json";
    private static final int MAX_MANIFEST_BYTES = 64 * 1024;
    private static final int ELF_SAMPLE_BYTES = 64 * 1024;
    private static final String ARMHF_INTERPRETER = "/lib/ld-linux-armhf.so.3";

    private static final int HKTP_MAGIC = 0x48; // 'H'
    private static final int CHAN_DATA  = 0x00;
    private static final int CHAN_CTRL  = 0x01;
    private static final int CHAN_RSP   = 0x02;

    private static final int CMD_START     = 0x10000001;
    private static final int CMD_PREPARE   = 0x10000002;
    private static final int CMD_END       = 0x10000003;
    private static final int CMD_DATA      = 0x10000005;
    private static final int CMD_RESET     = 0x10000007;
    private static final int CMD_UNINSTALL = 0x10000008;
    private static final int CMD_STATUS    = 0x10000011;
    private static final int CMD_LOG       = 0x10000012;
    private static final int CMD_HELLO     = 0x10000020;
    private static final int CMD_AUTH      = 0x10000021;
    private static final int CMD_FILE_GET  = 0x10000030;
    private static final int CMD_FILE_PUT_START = 0x10000031;
    private static final int CMD_FILE_PUT_END   = 0x10000032;
    private static final int CMD_FILE_LIST      = 0x10000033;
    private static final int CMD_FILE_MKDIR     = 0x10000034;
    private static final int CMD_FILE_DELETE    = 0x10000035;
    private static final int RSP_MASK      = 0x80000000;

    private static final int CONNECT_TIMEOUT_MS = 5000;
    private static final int RESPONSE_TIMEOUT_MS = 25000;
    private static final int AUTH_TIMEOUT_MS = 10000;
    private static final int LOG_TIMEOUT_MS = 10000;
    private static final int MAX_CONTROL_JSON_BYTES = 1024;
    private static final int ED25519_SIGNATURE_BYTES = 64;

    public interface Signer {
        /** Signs the exact challenge bytes and returns a raw 64-byte Ed25519 signature. */
        byte[] sign(byte[] message) throws IOException;
    }

    public interface Log {
        void line(String msg);
    }

    public interface Progress {
        void onBytes(long sent, long total);
    }

    public static final class LogTail {
        public final byte[] bytes;
        public final long size;
        public final long offset;

        private LogTail(byte[] bytes, long size, long offset) {
            this.bytes = bytes;
            this.size = size;
            this.offset = offset;
        }
    }

    /** Result of the 10088 file GET/PUT channel; paths are always relative to HaruKaze root. */
    public static final class FileResult {
        public final String path;
        public final long size;
        public final long transferred;

        private FileResult(String path, long size, long transferred) {
            this.path = path;
            this.size = size;
            this.transferred = transferred;
        }
    }

    /** One entry returned by the 10088 directory listing command. */
    public static final class FileEntry {
        public final String name;
        public final boolean dir;
        public final long size;

        public FileEntry(String name, boolean dir, long size) {
            this.name = name;
            this.dir = dir;
            this.size = size;
        }

        @Override public String toString() {
            return (dir ? "[目录] " : "[文件] ") + name + (dir ? "" : "  " + size + " B");
        }
    }

    public static final class InstalledApp {
        public final String id;
        public final String name;
        public final String version;
        public final String category;

        public InstalledApp(String id, String name, String version, String category) {
            this.id = id;
            this.name = name;
            this.version = version;
            this.category = category;
        }
    }

    public static final class InstalledTheme {
        public final String id;
        public final String name;
        public final String version;
        public final String description;
        public final boolean hasHome;
        public final boolean hasWallpaper;
        public final boolean hasBootAnim;
        public final boolean hasShutdownAnim;

        public InstalledTheme(String id, String name, String version, String description,
                              boolean hasHome, boolean hasWallpaper,
                              boolean hasBootAnim, boolean hasShutdownAnim) {
            this.id = id;
            this.name = name;
            this.version = version;
            this.description = description == null ? "" : description;
            this.hasHome = hasHome;
            this.hasWallpaper = hasWallpaper;
            this.hasBootAnim = hasBootAnim;
            this.hasShutdownAnim = hasShutdownAnim;
        }
    }

    public static final class Status {
        public final String version;
        public final String runtimeVersion;
        public final int port;
        public final long totalBytes;
        public final long usedBytes;
        public final long availBytes;
        public final List<String> inboxFiles;
        public final List<InstalledApp> apps;
        public final String activeTheme;
        public final List<InstalledTheme> themes;

        public Status(String version, int port, long totalBytes, long usedBytes, long availBytes,
                      List<String> inboxFiles, List<InstalledApp> apps) {
            this(version, "", port, totalBytes, usedBytes, availBytes, inboxFiles, apps,
                    "stock", Collections.emptyList());
        }

        public Status(String version, String runtimeVersion, int port, long totalBytes, long usedBytes,
                      long availBytes, List<String> inboxFiles, List<InstalledApp> apps) {
            this(version, runtimeVersion, port, totalBytes, usedBytes, availBytes, inboxFiles, apps,
                    "stock", Collections.emptyList());
        }

        public Status(String version, String runtimeVersion, int port, long totalBytes, long usedBytes,
                      long availBytes, List<String> inboxFiles, List<InstalledApp> apps,
                      String activeTheme, List<InstalledTheme> themes) {
            this.version = version;
            this.runtimeVersion = runtimeVersion == null ? "" : runtimeVersion;
            this.port = port;
            this.totalBytes = totalBytes;
            this.usedBytes = usedBytes;
            this.availBytes = availBytes;
            this.inboxFiles = inboxFiles;
            this.apps = apps;
            this.activeTheme = (activeTheme == null || activeTheme.isEmpty()) ? "stock" : activeTheme;
            this.themes = themes == null ? Collections.emptyList() : themes;
        }
    }

    public static final class LocalHkpInfo {
        public final String id;
        public final String name;
        public final String version;
        public final String category;
        public final String kind;
        public final String exec;
        public final int fileCount;
        public final String remoteFileName;
        public final long fileSize;
        public final String sha256Hex;

        public LocalHkpInfo(String id, String name, String version, String category, String kind,
                            String exec, int fileCount, String remoteFileName, long fileSize, String sha256Hex) {
            this.id = id;
            this.name = name;
            this.version = version;
            this.category = category;
            this.kind = kind;
            this.exec = exec;
            this.fileCount = fileCount;
            this.remoteFileName = remoteFileName;
            this.fileSize = fileSize;
            this.sha256Hex = sha256Hex;
        }
    }

    public static final class InstallResult {
        public final boolean installed;
        public final String fileName;
        public final long fileSize;
        public final String detail;
        public final long availBytes;

        public InstallResult(boolean installed, String fileName, long fileSize,
                             String detail, long availBytes) {
            this.installed = installed;
            this.fileName = fileName;
            this.fileSize = fileSize;
            this.detail = detail;
            this.availBytes = availBytes;
        }
    }

    private HaruKazeClient() { }

    private static void guardPort(int port) throws IOException {
        if (port == 22 || port == 5555 || port == 10086 || port == 10950 || port <= 0 || port > 65535) {
            throw new IOException("禁止使用端口 " + port + "（HaruKaze 必须走专有端口 10088）");
        }
    }

    /** Client-side mirror of hkd's safe relative-path check. Server enforces the final decision. */
    private static void guardRemoteFilePath(String path, boolean forWrite) throws IOException {
        if (path == null || path.isEmpty() || path.length() >= 256) {
            throw new IOException("远端路径长度须为 1..255");
        }
        if (path.startsWith("/") || path.endsWith("/") || path.contains("..")
                || path.contains("\\") || path.contains(":") || path.contains("//")) {
            throw new IOException("远端路径必须为 HaruKaze 根目录下的安全相对路径");
        }
        for (int i = 0; i < path.length(); i++) {
            char c = path.charAt(i);
            if (c < 0x20 || c == 0x7f) throw new IOException("远端路径含非法控制字符");
            boolean ascii = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9');
            if (!(ascii || c == '.' || c == '_' || c == '-' || c == '/')) {
                throw new IOException("远端路径含非法字符：" + c);
            }
        }
        for (String comp : path.split("/", -1)) {
            if (comp.isEmpty() || comp.length() > 64 || comp.equals(".") || comp.equals("..")) {
                throw new IOException("远端路径含非法目录段：" + comp);
            }
        }
    }

    /** Client-side mirror of hkd's delete-only safeguard for core runtime paths. */
    private static boolean isProtectedPath(String path) {
        int slash = path.indexOf('/');
        String root = slash < 0 ? path : path.substring(0, slash);
        if (root.equals("bin") || root.equals("lib") || root.equals("run")
                || root.equals("apps") || root.equals("themes") || root.equals("backup")) {
            return true;
        }
        if (slash < 0 && (path.equals("libharukaze.so") || path.equals("apps.json")
                || path.equals("themes.json") || path.equals("theme.cfg")
                || path.equals("runtime.version"))) {
            return true;
        }
        for (String comp : path.split("/")) {
            if (comp.startsWith(".")) return true;
        }
        return false;
    }

    public static boolean isValidAppId(String id) {
        return id != null && id.matches("^[A-Za-z0-9][A-Za-z0-9-]{1,31}$");
    }

    public static boolean isValidThemeId(String id) {
        return id != null && !"stock".equals(id) && !id.contains("..")
                && id.matches("^[A-Za-z0-9][A-Za-z0-9._-]{1,46}$");
    }

    /**
     * Accept the absolute path shown in the file manager and map it to the relative path
     * required by hkd. Any other absolute path is rejected; no shell or extra channel is used.
     */
    public static String normalizeRemotePath(String input, boolean forWrite) throws IOException {
        String p = input == null ? "" : input.trim();
        String prefix = HARUKAZE_ROOT_ABS.substring(0, HARUKAZE_ROOT_ABS.length() - 1);
        if (p.equals(prefix) || p.startsWith(prefix + "/")) {
            p = p.substring(prefix.length());
        }
        while (p.startsWith("./")) p = p.substring(2);
        while (p.startsWith("/")) p = p.substring(1);
        while (p.endsWith("/") && p.length() > 0) p = p.substring(0, p.length() - 1);
        if (p.isEmpty()) return p;
        guardRemoteFilePath(p, forWrite);
        return p;
    }

    /** Same mapping for directories; hkd exposes HaruKaze root as the empty relative path. */
    public static String normalizeRemoteDir(String input) throws IOException {
        String p = input == null ? "" : input.trim();
        String prefix = HARUKAZE_ROOT_ABS.substring(0, HARUKAZE_ROOT_ABS.length() - 1);
        if (p.equals(prefix) || p.startsWith(prefix + "/")) p = p.substring(prefix.length());
        while (p.startsWith("./")) p = p.substring(2);
        while (p.startsWith("/")) p = p.substring(1);
        while (p.endsWith("/") && p.length() > 0) p = p.substring(0, p.length() - 1);
        if (p.isEmpty()) return p;
        guardRemoteFilePath(p, false);
        return p;
    }

    /** List a whitelisted directory through the same authenticated 10088 HKTP/1 channel. */
    public static List<FileEntry> listDir(String host, int port, String path, Signer signer, Log log)
            throws IOException {
        guardPort(port);
        String rel = normalizeRemoteDir(path);
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            String req = "{\"path\":\"" + escapeJson(rel) + "\"}";
            sendFrame(s, CHAN_CTRL, CMD_FILE_LIST, req.getBytes(StandardCharsets.UTF_8));
            String rsp = recvRspJson(s, CMD_FILE_LIST);
            List<FileEntry> result = new ArrayList<>();
            try {
                JSONObject obj = new JSONObject(rsp);
                if (!"1".equals(obj.optString("code"))) {
                    throw new IOException("车端拒绝列目录：" + rsp);
                }
                JSONArray items = obj.optJSONArray("entries");
                if (items != null) {
                    for (int i = 0; i < items.length(); i++) {
                        JSONObject item = items.getJSONObject(i);
                        result.add(new FileEntry(item.getString("n"), item.optBoolean("d"),
                                item.optLong("s")));
                    }
                }
            } catch (JSONException e) {
                throw new IOException("车端目录应答格式错误：" + rsp, e);
            }
            if (log != null) log.line("✓ 已列出 " + absPath(rel) + "（" + result.size() + " 项）");
            return result;
        }
    }

    /** Convert a relative whitelist path back to the absolute path displayed in the UI. */
    public static String absPath(String relative) {
        if (relative == null || relative.isEmpty()) return HARUKAZE_ROOT_ABS;
        return HARUKAZE_ROOT_ABS + relative.replace('\\', '/');
    }

    /**
     * 发送前在本地校验 .hkp：gzip tar 安全路径、manifest.json（schema 1）、files[] 逐项
     * size/SHA-256、进程应用或运行时热更新的 ELF 约束，以及整包 SHA-256。
     * 全程流式读取，不把归档或单个 payload 整体读入 JVM 内存。
     */
    public static LocalHkpInfo inspectLocalHkp(File file, String displayName) throws IOException {
        if (file == null || !file.isFile()) {
            throw new IOException("找不到本地 .hkp 文件");
        }
        long size = file.length();
        if (size <= 0 || size > MAX_HKP_BYTES) {
            throw new IOException(".hkp 大小超出限制（" + size + " B；要求 1 B .. 8 MiB）");
        }
        String archiveSha = sha256Hex(file);

        byte[] manifestBytes = readManifestFromTar(file);
        if (manifestBytes == null || manifestBytes.length == 0) {
            throw new IOException(".hkp 缺少 manifest.json");
        }
        String mjson = new String(manifestBytes, StandardCharsets.UTF_8);
        if (jsonLong(mjson, "schema", -1) != 1) {
            throw new IOException("manifest.json schema 必须为 1（实际 " + jsonLong(mjson, "schema", -1) + "）");
        }
        String id = jsonString(mjson, "id");
        String name = jsonString(mjson, "name");
        String version = jsonString(mjson, "version");
        String category = jsonString(mjson, "category");
        String kind = jsonString(mjson, "kind");
        String exec = jsonString(mjson, "exec");
        String description = jsonString(mjson, "description");

        boolean runtime = "runtime".equals(kind);
        boolean process = "process".equals(kind);
        boolean theme = "theme".equals(kind);
        if (!runtime && !process && !theme) {
            throw new IOException("manifest.json kind 必须为 process、runtime 或 theme（实际 " + kind + "）");
        }
        if (theme ? !isValidThemeId(id) : !isValidAppId(id)) {
            throw new IOException("manifest.json id 不合法：" + id);
        }
        if (!version.matches("^(0|[1-9]\\d*)\\.(0|[1-9]\\d*)\\.(0|[1-9]\\d*)$")) {
            throw new IOException("manifest.json version 须为三段 SemVer：" + version);
        }
        if (name.isEmpty() || name.length() > 24) {
            throw new IOException("manifest.json name 长度须在 1..24 之间");
        }
        if (description.length() > 120) {
            throw new IOException("manifest.json description 长度不能超过 120 字符");
        }
        boolean catOk = "connect".equals(category) || "device".equals(category)
                || "tools".equals(category) || "system".equals(category)
                || (theme && "themes".equals(category));
        if (!catOk) {
            throw new IOException("manifest.json category 不合法：" + category);
        }

        if (runtime) {
            if (!RUNTIME_ID.equals(id)) {
                throw new IOException("runtime 热更新包 id 必须为 " + RUNTIME_ID + "（实际 " + id + "）");
            }
            if (!"system".equals(category)) {
                throw new IOException("runtime 热更新包 category 必须为 system");
            }
            if (!exec.isEmpty()) {
                throw new IOException("runtime 热更新包不得声明 exec");
            }
        } else if (theme) {
            if (!exec.isEmpty()) {
                throw new IOException("theme 全局主题包不得声明 exec");
            }
        } else if (!exec.startsWith("bin/")) {
            throw new IOException("process 应用 exec 必须位于 bin/ 下：" + exec);
        }

        List<ManifestFile> declared = parseManifestFiles(mjson);
        if (declared.isEmpty()) {
            throw new IOException("manifest.json files[] 为空或格式不合法");
        }
        Set<String> wanted = new HashSet<>();
        for (ManifestFile f : declared) {
            if (!safeArchivePath(f.path)) {
                throw new IOException("files[] 含不安全路径：" + f.path);
            }
            if (f.size <= 0 || f.size > 32L * 1024L * 1024L) {
                throw new IOException("files[] 条目体积异常：" + f.path + " size=" + f.size);
            }
            if (!f.sha256.matches("[0-9a-f]{64}")) {
                throw new IOException("files[] 条目 sha256 必须为 64 位小写十六进制：" + f.path);
            }
            if (!wanted.add(f.path)) {
                throw new IOException("files[] 存在重复路径：" + f.path);
            }
        }

        if (runtime) {
            boolean hasLib = false;
            for (String path : wanted) {
                if (!RUNTIME_LIB.equals(path) && !RUNTIME_INSTALLER.equals(path)
                        && !RUNTIME_HKD.equals(path) && !RUNTIME_THEME.equals(path)
                        && !RUNTIME_ANIM.equals(path) && !RUNTIME_ICON.equals(path)) {
                    throw new IOException("runtime 热更新包含非法路径：" + path
                            + "（仅允许 lib/libharukaze.so、bin/hk-install、bin/hkd、bin/hk-theme、bin/hk-anim-apply、res/icon.png）");
                }
                hasLib |= RUNTIME_LIB.equals(path);
            }
            if (!hasLib) {
                throw new IOException("runtime 热更新包必须包含 lib/libharukaze.so");
            }
        } else if (theme) {
            if (!wanted.contains(THEME_CONFIG_FILE)) {
                throw new IOException("theme 全局主题包必须包含 theme.json");
            }
        } else if (!wanted.contains(exec)) {
            throw new IOException("process 应用 exec 未出现在 files[]：" + exec);
        }

        Map<String, ArchiveEntry> actual = readArchiveEntries(file, wanted, ELF_SAMPLE_BYTES);
        for (ManifestFile f : declared) {
            ArchiveEntry e = actual.get(f.path);
            if (e.size != f.size) {
                throw new IOException("files[] size 不一致：" + f.path
                        + " 声明 " + f.size + " B，实际 " + e.size + " B");
            }
            if (!f.sha256.equals(e.sha256)) {
                throw new IOException("files[] SHA-256 不一致：" + f.path
                        + " 声明 " + f.sha256 + "，实际 " + e.sha256);
            }
            if (runtime && RUNTIME_LIB.equals(f.path)) {
                if (!isElf32Arm(e.head, 3)) {
                    throw new IOException("runtime 包 lib/libharukaze.so 不是 32-bit ARM ET_DYN 共享库");
                }
            } else if (runtime && (RUNTIME_INSTALLER.equals(f.path) || RUNTIME_HKD.equals(f.path)
                    || RUNTIME_THEME.equals(f.path) || RUNTIME_ANIM.equals(f.path))) {
                if (!isElf32Arm(e.head, 2) || !containsAscii(e.head, ARMHF_INTERPRETER)) {
                    throw new IOException("runtime 包 " + f.path + " 不是带 " + ARMHF_INTERPRETER
                            + " 解释器的 32-bit ARM 可执行文件");
                }
            } else if (theme && f.path.startsWith("home/bin/")) {
                if (!isElf32Arm(e.head, 2) || !containsAscii(e.head, ARMHF_INTERPRETER)) {
                    throw new IOException("theme 原生程序 " + f.path + " 不是带 " + ARMHF_INTERPRETER
                            + " 解释器的 32-bit ARM 可执行文件");
                }
            } else if (process && exec.equals(f.path)) {
                if (!isElf32Arm(e.head, 2) || !containsAscii(e.head, ARMHF_INTERPRETER)) {
                    throw new IOException("入口程序 " + exec + " 不是带 " + ARMHF_INTERPRETER
                            + " 解释器的 32-bit ARM 可执行文件");
                }
            }
        }

        String remoteName = sanitizeRemoteFileName(displayName, id, version);
        return new LocalHkpInfo(id, name, version, category, kind, exec, declared.size(),
                remoteName, size, archiveSha);
    }

    /** 查询仪表端 HaruKaze 状态、userdata 磁盘占用、收件箱与已安装应用列表。 */
    public static Status queryStatus(String host, int port, Signer signer, Log log) throws IOException {
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            if (log != null) log.line("已连接 HaruKaze 专有通道 " + host + ":" + port + "（HKTP/1）");
            sendFrame(s, CHAN_CTRL, CMD_STATUS, new byte[0]);
            String rsp = recvRspJson(s, CMD_STATUS);
            String code = jsonString(rsp, "code");
            if (!"1".equals(code)) {
                throw new IOException("车端返回状态异常 code=" + code + " rsp=" + rsp);
            }
            String ver = jsonString(rsp, "version");
            String runtimeVer = sanitizeRuntimeVersion(jsonString(rsp, "runtime_version"));
            if (runtimeVer.isEmpty()) {
                runtimeVer = readRuntimeVersionFallback(s, deadlineAfter(RESPONSE_TIMEOUT_MS));
            }
            int rport = (int) jsonLong(rsp, "port", port);
            long total = jsonLong(rsp, "total_bytes", 0);
            long used = jsonLong(rsp, "used_bytes", 0);
            long avail = jsonLong(rsp, "avail_bytes", 0);
            List<String> inbox = parseInboxArray(rsp);
            List<InstalledApp> apps = parseInstalledApps(rsp);
            String activeTheme = jsonString(rsp, "active_theme");
            if (activeTheme.isEmpty()) activeTheme = "stock";
            List<InstalledTheme> themes = parseInstalledThemes(rsp);
            return new Status(ver.isEmpty() ? "0.6" : ver, runtimeVer, rport, total, used, avail,
                    inbox, apps, activeTheme, themes);
        }
    }

    private static String readRuntimeVersionFallback(Socket s, long deadline) {
        try {
            byte[] req = "{\"path\":\"runtime.version\",\"offset\":0,\"max\":128}"
                    .getBytes(StandardCharsets.UTF_8);
            sendFrame(s, CHAN_CTRL, CMD_FILE_GET, req);
            Map<String, String> ack = recvControlObject(s, CMD_FILE_GET, deadline);
            if (!"\"1\"".equals(ack.get("code"))) return "";
            long len = unsignedLongField(ack, "len");
            if (len <= 0 || len > 128) return "";
            byte[] data = recvFrame(s, CHAN_DATA, CMD_FILE_GET | RSP_MASK, 128, (int) len, deadline);
            return sanitizeRuntimeVersion(new String(data, StandardCharsets.UTF_8));
        } catch (IOException ignored) {
            return "";
        }
    }

    private static String sanitizeRuntimeVersion(String raw) {
        if (raw == null) return "";
        String t = raw.trim();
        if (t.isEmpty() || t.length() > 32 || !t.matches("[A-Za-z0-9._-]+")) return "";
        return t;
    }

    /** 通过专有端口 10088 流式推送 .hkp 并触发车端原子校验安装。 */
    public static InstallResult pushHkp(String host, int port, File hkpFile, String displayName,
                                        boolean autoInstall, Signer signer, Progress progress, Log log) throws IOException {
        guardPort(port);
        LocalHkpInfo info = inspectLocalHkp(hkpFile, displayName);
        if (log != null) {
            log.line("✓ 本地 HKP 预检通过：" + info.name + "（" + info.id + " v" + info.version
                    + " · " + info.category + " · " + info.kind + " · " + info.fileCount + " 个文件）");
            log.line("  远端包名: " + info.remoteFileName + " · " + info.fileSize + " B");
            log.line("  SHA-256 : " + info.sha256Hex.substring(0, 16) + "…" + info.sha256Hex.substring(48));
            if ("runtime".equals(info.kind)) {
                log.line("  ★ 框架热更新：车端须为 hk-install ≥0.6.2；纯进程外热重载免重启。");
            } else if ("theme".equals(info.kind)) {
                log.line("  ★ 系统主题：安装后可在仪表 HaruKaze「主题」分类中应用。");
            }
        }

        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            if (log != null) {
                log.line("★ 已连接 " + host + ":" + port + "（专有端口，未经过 SSH 22）");
            }

            // 1. RESET
            sendFrame(s, CHAN_CTRL, CMD_RESET, new byte[0]);
            String rstRsp = recvRspJson(s, CMD_RESET);
            if (!"1".equals(jsonString(rstRsp, "code"))) {
                throw new IOException("会话复位失败：" + rstRsp);
            }

            // 2. START
            String startJson = "{\"fileName\":\"" + escapeJson(info.remoteFileName) + "\","
                    + "\"fileSize\":" + info.fileSize + ","
                    + "\"sha256\":\"" + info.sha256Hex + "\","
                    + "\"install\":" + (autoInstall ? 1 : 0) + "}";
            sendFrame(s, CHAN_CTRL, CMD_START, startJson.getBytes(StandardCharsets.UTF_8));
            String startRsp = recvRspJson(s, CMD_START);
            String startCode = jsonString(startRsp, "code");
            if (!"1".equals(startCode)) {
                throw new IOException("START 被车端拒绝（code=" + startCode + "）："
                        + explainRejectCode(startCode, jsonString(startRsp, "msg")));
            }

            // 3. PREPARE
            sendFrame(s, CHAN_CTRL, CMD_PREPARE, new byte[0]);
            String prepRsp = recvRspJson(s, CMD_PREPARE);
            if (!"1".equals(jsonString(prepRsp, "code"))) {
                throw new IOException("PREPARE 失败：" + prepRsp);
            }

            // 4. DATA (64 KiB binary frames)
            long sent = 0;
            byte[] buf = new byte[CHUNK_SIZE];
            try (InputStream in = new FileInputStream(hkpFile)) {
                int n;
                while ((n = in.read(buf)) > 0) {
                    byte[] slice = (n == buf.length) ? buf : copyOf(buf, n);
                    sendFrame(s, CHAN_DATA, CMD_DATA, slice);
                    sent += n;
                    if (progress != null) progress.onBytes(sent, info.fileSize);
                }
            }
            s.getOutputStream().flush();
            if (sent != info.fileSize) {
                throw new IOException("发送字节数不符：" + sent + " != " + info.fileSize);
            }
            if (log != null) {
                log.line("→ DATA 分帧发送完毕：" + sent + " B（"
                        + ((sent + CHUNK_SIZE - 1) / CHUNK_SIZE) + " 帧）");
            }

            // 5. END -> SHA-256 verify + hk-install
            sendFrame(s, CHAN_CTRL, CMD_END, new byte[0]);
            String endRsp = recvRspJson(s, CMD_END);
            String endCode = jsonString(endRsp, "code");
            if (!"1".equals(endCode)) {
                throw new IOException("车端校验/安装未通过（code=" + endCode + "）："
                        + explainRejectCode(endCode, jsonString(endRsp, "msg")));
            }

            boolean installed = endRsp.contains("\"installed\":true");
            String detail = jsonString(endRsp, "detail");
            long avail = jsonLong(endRsp, "avail_bytes", 0);
            return new InstallResult(installed, info.remoteFileName, info.fileSize, detail, avail);
        }
    }

    /** 通过专有端口 10088 远程卸载已安装的 HaruKaze 应用或主题。 */
    public static String uninstallApp(String host, int port, String appId, Signer signer, Log log) throws IOException {
        boolean dotted = appId != null && appId.indexOf('.') >= 0;
        return uninstall(host, port, appId, dotted ? "theme" : null, signer, log);
    }

    /** 通过专有端口 10088 远程卸载已安装的系统级全局主题。 */
    public static String uninstallTheme(String host, int port, String themeId, Signer signer, Log log) throws IOException {
        return uninstall(host, port, themeId, "theme", signer, log);
    }

    /** 统一卸载入口；kind 为 "theme" 时走 --uninstall-theme（需车端 hkd ≥0.11.7）。 */
    public static String uninstall(String host, int port, String id, String kind, Signer signer, Log log) throws IOException {
        boolean isTheme = "theme".equals(kind);
        if (isTheme ? !isValidThemeId(id) : !isValidAppId(id)) {
            throw new IOException((isTheme ? "无效的主题 ID：" : "无效的应用 ID：") + id);
        }
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            String payload = isTheme
                    ? ("{\"appId\":\"" + escapeJson(id) + "\",\"kind\":\"theme\"}")
                    : ("{\"appId\":\"" + escapeJson(id) + "\"}");
            sendFrame(s, CHAN_CTRL, CMD_UNINSTALL, payload.getBytes(StandardCharsets.UTF_8));
            String rsp = recvRspJson(s, CMD_UNINSTALL);
            String code = jsonString(rsp, "code");
            if (!"1".equals(code)) {
                throw new IOException("卸载失败（code=" + code + "）：" + jsonString(rsp, "msg"));
            }
            String detail = jsonString(rsp, "detail");
            if (log != null) log.line("✓ 远端卸载完成：" + (detail.isEmpty() ? id : detail));
            return detail;
        }
    }

    /** 读取当前日志末尾的原始字节，最多一个 HKTP 数据帧。 */
    public static LogTail fetchLogTail(String host, int port, int maxBytes, Signer signer) throws IOException {
        if (maxBytes <= 0) throw new IOException("日志读取上限必须大于 0");
        int limit = Math.min(maxBytes, CHUNK_SIZE);
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            long deadline = deadlineAfter(LOG_TIMEOUT_MS);
            String payload = "{\"max\":" + limit + "}";
            sendFrame(s, CHAN_CTRL, CMD_LOG, payload.getBytes(StandardCharsets.US_ASCII));
            Map<String, String> ack = recvControlObject(s, CMD_LOG, deadline);
            if (!"\"1\"".equals(ack.get("code"))) throw new IOException("车端拒绝读取日志");
            long size = unsignedLongField(ack, "size");
            long offset = unsignedLongField(ack, "offset");
            long len = unsignedLongField(ack, "len");
            // hkd reports a stat snapshot; a concurrent rotation can make the read shorter.
            if (offset != Math.max(0, size - limit) || len > size - offset || len > limit) {
                throw new IOException("日志应答范围无效");
            }
            byte[] bytes = recvFrame(s, CHAN_DATA, CMD_LOG | RSP_MASK, limit, (int) len, deadline);
            return new LogTail(bytes, size, offset);
        }
    }

    /** Create a directory (including parents) inside the vehicle HaruKaze root. */
    public static FileResult mkdir(String host, int port, String remoteDir,
                                   Signer signer, Log log) throws IOException {
        guardPort(port);
        String rel = normalizeRemoteDir(remoteDir);
        if (rel.isEmpty()) {
            throw new IOException("目录路径不能为空");
        }
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            String req = "{\"path\":\"" + escapeJson(rel) + "\"}";
            sendFrame(s, CHAN_CTRL, CMD_FILE_MKDIR, req.getBytes(StandardCharsets.UTF_8));
            String rsp = recvRspJson(s, CMD_FILE_MKDIR);
            if (!"1".equals(jsonString(rsp, "code"))) {
                throw new IOException("车端拒绝新建目录：" + rsp);
            }
            if (log != null) log.line("✓ 已创建目录 " + absPath(rel));
            return new FileResult(rel, 0, 0);
        }
    }

    /** Backward-compatible alias for mkdir(). */
    public static FileResult mkdirDir(String host, int port, String remoteDir,
                                      Signer signer, Log log) throws IOException {
        return mkdir(host, port, remoteDir, signer, log);
    }

    /** Delete a file or directory tree inside the vehicle HaruKaze root. */
    public static FileResult deletePath(String host, int port, String remotePath,
                                        Signer signer, Log log) throws IOException {
        guardPort(port);
        String rel = normalizeRemotePath(remotePath, true);
        if (rel.isEmpty() || isProtectedPath(rel)) {
            throw new IOException("核心运行时路径禁止删除：" + rel);
        }
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            String req = "{\"path\":\"" + escapeJson(rel) + "\"}";
            sendFrame(s, CHAN_CTRL, CMD_FILE_DELETE, req.getBytes(StandardCharsets.UTF_8));
            String rsp = recvRspJson(s, CMD_FILE_DELETE);
            if (!"1".equals(jsonString(rsp, "code"))) {
                throw new IOException("车端拒绝删除：" + rsp);
            }
            if (log != null) log.line("✓ 已删除 " + absPath(rel));
            return new FileResult(rel, 0, 0);
        }
    }

    /**
     * Read a whitelisted regular file under the vehicle HaruKaze root through port 10088.
     * The response is a flat JSON header followed by one DATA frame per 64 KiB chunk.
     */
    public static FileResult fetchFile(String host, int port, String remotePath, OutputStream out,
                                       Signer signer, Progress progress, Log log) throws IOException {
        guardPort(port);
        String rel = normalizeRemotePath(remotePath, false);
        if (out == null) throw new IOException("缺少文件输出流");
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            long offset = 0;
            long declaredSize = -1;
            for (;;) {
                long deadline = deadlineAfter(RESPONSE_TIMEOUT_MS);
                String req = "{\"path\":\"" + escapeJson(rel) + "\",\"offset\":" + offset
                        + ",\"max\":" + CHUNK_SIZE + "}";
                sendFrame(s, CHAN_CTRL, CMD_FILE_GET, req.getBytes(StandardCharsets.UTF_8));
                Map<String, String> ack = recvControlObject(s, CMD_FILE_GET, deadline);
                if (!"\"1\"".equals(ack.get("code"))) {
                    throw new IOException("车端拒绝读取文件：" + ack);
                }
                long size = unsignedLongField(ack, "size");
                long start = unsignedLongField(ack, "offset");
                long len = unsignedLongField(ack, "len");
                if (declaredSize < 0) declaredSize = size;
                if (size != declaredSize || start != offset || len < 0 || len > CHUNK_SIZE
                        || offset > size || len > size - offset) {
                    throw new IOException("车端文件读取范围无效");
                }
                if (len == 0) break;
                byte[] data = recvFrame(s, CHAN_DATA, CMD_FILE_GET | RSP_MASK,
                        CHUNK_SIZE, (int) len, deadline);
                out.write(data);
                offset += len;
                if (progress != null) progress.onBytes(offset, declaredSize);
                if (offset >= declaredSize) break;
            }
            out.flush();
            if (log != null) log.line("✓ 已取回 " + absPath(rel) + "（" + offset + " B）");
            return new FileResult(rel, declaredSize < 0 ? 0 : declaredSize, offset);
        }
    }

    /** Write a local file to a writable HaruKaze-root path through port 10088. */
    public static FileResult putFile(String host, int port, String remotePath, File localFile,
                                     Signer signer, Progress progress, Log log) throws IOException {
        guardPort(port);
        String rel = normalizeRemotePath(remotePath, true);
        if (localFile == null || !localFile.isFile()) throw new IOException("找不到本地文件");
        long size = localFile.length();
        if (size <= 0 || size > MAX_FILE_BYTES) {
            throw new IOException("文件体积须在 1 B .. 8 MiB 之间（实际 " + size + " B）");
        }
        String sha = sha256Hex(localFile);
        try (Socket s = openAuthenticatedSocket(host, port, signer)) {
            String start = "{\"path\":\"" + escapeJson(rel) + "\",\"size\":" + size
                    + ",\"sha256\":\"" + sha + "\"}";
            sendFrame(s, CHAN_CTRL, CMD_FILE_PUT_START, start.getBytes(StandardCharsets.UTF_8));
            String startRsp = recvRspJson(s, CMD_FILE_PUT_START);
            if (!"1".equals(jsonString(startRsp, "code"))) {
                throw new IOException("车端拒绝文件写入：" + startRsp);
            }

            long sent = 0;
            byte[] buf = new byte[CHUNK_SIZE];
            try (InputStream in = new FileInputStream(localFile)) {
                int n;
                while ((n = in.read(buf)) > 0) {
                    byte[] slice = (n == buf.length) ? buf : copyOf(buf, n);
                    sendFrame(s, CHAN_DATA, CMD_DATA, slice);
                    sent += n;
                    if (progress != null) progress.onBytes(sent, size);
                }
            }
            s.getOutputStream().flush();
            if (sent != size) throw new IOException("发送字节数不符：" + sent + " != " + size);

            sendFrame(s, CHAN_CTRL, CMD_FILE_PUT_END, new byte[0]);
            String endRsp = recvRspJson(s, CMD_FILE_PUT_END);
            if (!"1".equals(jsonString(endRsp, "code"))) {
                throw new IOException("车端文件落盘失败：" + endRsp);
            }
            if (log != null) log.line("✓ 已发送 " + absPath(rel) + "（" + sent + " B）");
            return new FileResult(rel, size, sent);
        }
    }

    // ===================== Wire Framing & Helpers =====================

    private static Socket openAuthenticatedSocket(String host, int port, Signer signer) throws IOException {
        guardPort(port);
        if (signer == null) throw new IOException("HaruKaze 连接需要 Ed25519 签名器");
        Socket s = openSocket(host, port);
        boolean authenticated = false;
        try {
            long deadline = deadlineAfter(AUTH_TIMEOUT_MS);
            Map<String, String> hello = recvControlObject(s, CMD_HELLO, deadline);
            String nonce = hello.get("nonce");
            if (!"\"1\"".equals(hello.get("code")) || !"\"HKTP/1\"".equals(hello.get("proto"))
                    || !"\"ed25519\"".equals(hello.get("auth"))
                    || nonce == null || !nonce.matches("\"[0-9a-f]{64}\"")) {
                throw new IOException("无效的 HaruKaze HELLO 应答（需要 HKTP/1 Ed25519）");
            }
            byte[] message = ("HKTP1-AUTH:" + nonce.substring(1, nonce.length() - 1))
                    .getBytes(StandardCharsets.US_ASCII);
            byte[] signature = signer.sign(message);
            if (signature == null || signature.length != ED25519_SIGNATURE_BYTES) {
                throw new IOException("Ed25519 签名必须为 64 字节");
            }
            remainingReadMillis(deadline);
            sendFrame(s, CHAN_CTRL, CMD_AUTH, signature);
            Map<String, String> ack = recvControlObject(s, CMD_AUTH, deadline);
            if (!"\"1\"".equals(ack.get("code"))) {
                throw new IOException("HaruKaze 认证失败（车机 hkd 公钥与当前客户端密钥不匹配，请确认车端已切换公版默认密钥或导入对应公私钥）");
            }
            authenticated = true;
            return s;
        } finally {
            if (!authenticated) {
                try { s.close(); } catch (IOException ignored) { }
            }
        }
    }

    private static Socket openSocket(String host, int port) throws IOException {
        Socket s = new Socket();
        try {
            s.connect(new InetSocketAddress(host, port), CONNECT_TIMEOUT_MS);
            s.setTcpNoDelay(true);
            s.setSendBufferSize(1 << 20);
            s.setReceiveBufferSize(1 << 20);
            return s;
        } catch (IOException e) {
            try { s.close(); } catch (Throwable ignored) { }
            throw new IOException("无法连接 " + host + ":" + port
                    + "（确认手机已连仪表 Wi-Fi Direct，且车端 HaruKaze hkd 已启动）: " + e.getMessage(), e);
        }
    }

    private static void sendFrame(Socket s, int chan, int cmd, byte[] payload) throws IOException {
        int len = payload == null ? 0 : payload.length;
        byte[] hdr = new byte[10];
        hdr[0] = (byte) HKTP_MAGIC;
        hdr[1] = (byte) chan;
        hdr[2] = (byte) (cmd >>> 24);
        hdr[3] = (byte) (cmd >>> 16);
        hdr[4] = (byte) (cmd >>> 8);
        hdr[5] = (byte) cmd;
        hdr[6] = (byte) (len >>> 24);
        hdr[7] = (byte) (len >>> 16);
        hdr[8] = (byte) (len >>> 8);
        hdr[9] = (byte) len;
        OutputStream os = s.getOutputStream();
        os.write(hdr);
        if (len > 0) os.write(payload);
        if (chan == CHAN_CTRL) os.flush();
    }

    private static String recvRspJson(Socket s, int reqCmd) throws IOException {
        byte[] body = recvFrame(s, CHAN_RSP, reqCmd | RSP_MASK, CHUNK_SIZE, -1,
                deadlineAfter(RESPONSE_TIMEOUT_MS));
        return new String(body, StandardCharsets.UTF_8);
    }

    private static byte[] recvFrame(Socket s, int channel, int expectedCmd, int maxLength,
                                    int exactLength, long deadline) throws IOException {
        InputStream in = s.getInputStream();
        byte[] hdr = readExact(s, in, 10, deadline);
        if ((hdr[0] & 0xFF) != HKTP_MAGIC || (hdr[1] & 0xFF) != channel) {
            throw new IOException(String.format(Locale.ROOT,
                    "协议头不匹配（magic=0x%02X chan=0x%02X）", hdr[0] & 0xFF, hdr[1] & 0xFF));
        }
        ByteBuffer fields = ByteBuffer.wrap(hdr, 2, 8);
        int cmd = fields.getInt();
        int len = fields.getInt();
        if (cmd != expectedCmd) {
            throw new IOException(String.format(Locale.ROOT,
                    "应答命令字不匹配（收到 0x%08X，期望 0x%08X）", cmd, expectedCmd));
        }
        if (len < 0 || len > maxLength || (exactLength >= 0 && len != exactLength)) {
            throw new IOException("应答帧长度无效：" + len);
        }
        return readExact(s, in, len, deadline);
    }

    private static long deadlineAfter(int millis) {
        return System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(millis);
    }

    private static int remainingReadMillis(long deadline) throws SocketTimeoutException {
        long remaining = deadline - System.nanoTime();
        if (remaining <= 0) throw new SocketTimeoutException("等待 HaruKaze 应答超时");
        // Round up so setSoTimeout never receives 0 (infinite).
        return (int) (1 + TimeUnit.NANOSECONDS.toMillis(remaining - 1));
    }

    private static byte[] readExact(Socket s, InputStream in, int len, long deadline) throws IOException {
        byte[] out = new byte[len];
        int off = 0;
        while (off < len) {
            s.setSoTimeout(remainingReadMillis(deadline));
            int n = in.read(out, off, len - off);
            if (n < 0) throw new EOFException("对端提前关闭连接（已读 " + off + "/" + len + " B）");
            off += n;
        }
        remainingReadMillis(deadline);
        return out;
    }

    // HELLO, AUTH and LOG use small, flat objects with ASCII field names.
    private static final String JSON_WS = "[ \\t\\r\\n]*";
    private static final String JSON_SCALAR = "(?:\"(?:[^\"\\\\\\x00-\\x1f]|\\\\(?:[\"\\\\/bfnrt]|u[0-9a-fA-F]{4}))*+\""
            + "|-?(?:0|[1-9][0-9]*)(?:\\.[0-9]+)?(?:[eE][+-]?[0-9]+)?|true|false|null)";
    private static final Pattern CONTROL_OPEN = Pattern.compile(JSON_WS + "\\{" + JSON_WS);
    private static final Pattern CONTROL_CLOSE = Pattern.compile("\\}" + JSON_WS);
    private static final Pattern CONTROL_FIELD = Pattern.compile("\"([a-zA-Z0-9_]+)\"" + JSON_WS
            + ":" + JSON_WS + "(" + JSON_SCALAR + ")" + JSON_WS);
    private static final Pattern CONTROL_COMMA = Pattern.compile("," + JSON_WS);

    private static Map<String, String> recvControlObject(Socket s, int reqCmd, long deadline) throws IOException {
        byte[] body = recvFrame(s, CHAN_RSP, reqCmd | RSP_MASK, MAX_CONTROL_JSON_BYTES, -1, deadline);
        String json = StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(body)).toString();
        Map<String, String> fields = new HashMap<>();
        Matcher match = CONTROL_OPEN.matcher(json);
        if (match.lookingAt()) {
            int pos = match.end();
            while (match.usePattern(CONTROL_FIELD).region(pos, json.length()).lookingAt()) {
                if (fields.put(match.group(1), match.group(2)) != null) break;
                pos = match.end();
                if (match.usePattern(CONTROL_CLOSE).region(pos, json.length()).matches()) return fields;
                if (!match.usePattern(CONTROL_COMMA).region(pos, json.length()).lookingAt()) break;
                pos = match.end();
            }
        }
        throw new IOException("无效的 HaruKaze JSON 应答");
    }

    private static long unsignedLongField(Map<String, String> fields, String name) throws IOException {
        String value = fields.get(name);
        if (value != null && value.matches("0|[1-9][0-9]{0,18}")) {
            try {
                return Long.parseLong(value);
            } catch (NumberFormatException ignored) {
                // Unsigned values beyond Long.MAX_VALUE cannot be represented in LogTail.
            }
        }
        throw new IOException("无效的日志应答字段：" + name);
    }

    private static String explainRejectCode(String code, String msg) {
        if ("2".equals(code)) return "包名或字段格式不合法（" + msg + "）";
        if ("3".equals(code)) return "包大小越界，最大支持 8 MiB（" + msg + "）";
        if ("4".equals(code)) return "仪表 userdata 分区可用磁盘空间不足（需预留 ≥8 MiB 余量）";
        if ("5".equals(code)) return "仪表 userdata 文件写入失败（" + msg + "）";
        if ("6".equals(code)) return "传输字节数与声明不一致（" + msg + "）";
        if ("7".equals(code)) return "整包 SHA-256 校验不一致，已丢弃损坏临时包";
        if ("8".equals(code)) return "hk-install 包结构/ELF/版本校验拒绝：" + msg;
        return msg == null || msg.isEmpty() ? ("拒绝码 " + code) : msg;
    }

    private static String sanitizeRemoteFileName(String displayName, String id, String version) {
        if (displayName != null) {
            String base = displayName.trim();
            int slash = Math.max(base.lastIndexOf('/'), base.lastIndexOf(':'));
            if (slash >= 0) base = base.substring(slash + 1);
            if (base.matches("^[A-Za-z0-9][a-zA-Z0-9._-]{0,59}\\.hkp$") && !base.contains("..")) {
                return base;
            }
        }
        return id + "-" + version + ".hkp";
    }

    public static String sha256Hex(File file) throws IOException {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[32768];
            try (InputStream in = new FileInputStream(file)) {
                int n;
                while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            }
            byte[] dig = md.digest();
            StringBuilder sb = new StringBuilder(64);
            for (byte b : dig) sb.append(String.format(Locale.ROOT, "%02x", b & 0xFF));
            return sb.toString();
        } catch (Exception e) {
            throw new IOException("SHA-256 计算失败: " + e.getMessage(), e);
        }
    }

    private static final class ManifestFile {
        final String path;
        final long size;
        final String sha256;

        ManifestFile(String path, long size, String sha256) {
            this.path = path;
            this.size = size;
            this.sha256 = sha256;
        }
    }

    private static final class ArchiveEntry {
        final long size;
        final String sha256;
        final byte[] head;

        ArchiveEntry(long size, String sha256, byte[] head) {
            this.size = size;
            this.sha256 = sha256;
            this.head = head;
        }
    }

    private static byte[] readManifestFromTar(File file) throws IOException {
        byte[] result = null;
        Set<String> names = new HashSet<>();
        try (InputStream fis = new FileInputStream(file);
             GZIPInputStream gis = new GZIPInputStream(fis)) {
            byte[] hdr = new byte[512];
            int entries = 0;
            while (readTarBlock(gis, hdr)) {
                if (hdr[0] == 0) break;
                if (++entries > 256) throw new IOException(".hkp 条目数超过 256 上限");
                String name = readTarString(hdr, 0, 100);
                if (!safeArchivePath(name)) throw new IOException(".hkp 含不安全路径：" + name);
                if (!names.add(name)) throw new IOException(".hkp 存在重复条目：" + name);
                byte type = hdr[156];
                long entrySize = parseTarOctal(hdr, 124, 12);
                checkTarEntry(name, type, entrySize);
                if (type == '5' || name.endsWith("/")) continue;
                if ("manifest.json".equals(name)) {
                    if (result != null) throw new IOException(".hkp 含多个 manifest.json");
                    if (entrySize > MAX_MANIFEST_BYTES) {
                        throw new IOException("manifest.json 超过 " + MAX_MANIFEST_BYTES + " B 上限");
                    }
                    result = readExactBytes(gis, (int) entrySize);
                } else {
                    skipExact(gis, entrySize);
                }
                int pad = tarPadding(entrySize);
                if (pad > 0) skipExact(gis, pad);
            }
        } catch (IOException e) {
            throw new IOException(".hkp 归档校验失败（须为有效 gzip tar 格式）：" + e.getMessage(), e);
        }
        return result;
    }

    private static Map<String, ArchiveEntry> readArchiveEntries(File file, Set<String> wanted,
                                                                int headBytes) throws IOException {
        Map<String, ArchiveEntry> found = new LinkedHashMap<>();
        try (InputStream fis = new FileInputStream(file);
             GZIPInputStream gis = new GZIPInputStream(fis)) {
            byte[] hdr = new byte[512];
            int entries = 0;
            while (readTarBlock(gis, hdr)) {
                if (hdr[0] == 0) break;
                if (++entries > 256) throw new IOException(".hkp 条目数超过 256 上限");
                String name = readTarString(hdr, 0, 100);
                if (!safeArchivePath(name)) throw new IOException(".hkp 含不安全路径：" + name);
                byte type = hdr[156];
                long entrySize = parseTarOctal(hdr, 124, 12);
                checkTarEntry(name, type, entrySize);
                if (type == '5' || name.endsWith("/")) continue;
                int pad = tarPadding(entrySize);
                if (wanted.contains(name)) {
                    if (found.put(name, readEntryWithDigest(gis, entrySize, headBytes)) != null) {
                        throw new IOException(".hkp 存在重复条目：" + name);
                    }
                } else {
                    skipExact(gis, entrySize);
                }
                if (pad > 0) skipExact(gis, pad);
            }
        } catch (IOException e) {
            throw new IOException(".hkp 归档校验失败（须为有效 gzip tar 格式）：" + e.getMessage(), e);
        }
        for (String path : wanted) {
            if (!found.containsKey(path)) throw new IOException(".hkp 缺少 files[] 声明的条目：" + path);
        }
        return found;
    }

    private static ArchiveEntry readEntryWithDigest(InputStream in, long size, int headBytes) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (Exception e) {
            throw new IOException("SHA-256 不可用", e);
        }
        byte[] head = new byte[(int) Math.min(size, headBytes)];
        byte[] buf = new byte[32768];
        long remaining = size;
        int headOff = 0;
        while (remaining > 0) {
            int n = in.read(buf, 0, (int) Math.min(buf.length, remaining));
            if (n < 0) throw new EOFException("tar 条目数据截断");
            digest.update(buf, 0, n);
            if (headOff < head.length) {
                int take = Math.min(n, head.length - headOff);
                System.arraycopy(buf, 0, head, headOff, take);
                headOff += take;
            }
            remaining -= n;
        }
        return new ArchiveEntry(size, hex(digest.digest()), head);
    }

    private static List<ManifestFile> parseManifestFiles(String json) {
        List<ManifestFile> out = new ArrayList<>();
        int idx = json.indexOf("\"files\"");
        if (idx < 0) return out;
        int lb = json.indexOf('[', idx);
        if (lb < 0) return out;
        int depth = 0;
        int objStart = -1;
        boolean inStr = false;
        for (int i = lb + 1; i < json.length(); i++) {
            char c = json.charAt(i);
            if (c == '"' && (i == 0 || json.charAt(i - 1) != '\\')) {
                inStr = !inStr;
                continue;
            }
            if (inStr) continue;
            if (c == '{') {
                if (depth == 0) objStart = i;
                depth++;
            } else if (c == '}') {
                depth--;
                if (depth == 0 && objStart >= 0) {
                    String obj = json.substring(objStart, i + 1);
                    String path = jsonString(obj, "path");
                    if (!path.isEmpty()) {
                        out.add(new ManifestFile(path, jsonLong(obj, "size", -1), jsonString(obj, "sha256")));
                    }
                    objStart = -1;
                }
            } else if (c == ']' && depth == 0) {
                break;
            }
        }
        return out;
    }

    private static boolean safeArchivePath(String path) {
        if (path == null || path.isEmpty() || path.length() > 128) return false;
        if (path.startsWith("/") || path.startsWith("./") || path.contains("..")
                || path.contains("\\") || path.endsWith("/")) return false;
        for (int i = 0; i < path.length(); i++) {
            char c = path.charAt(i);
            if (c < 0x20 || c == 0x7f || c == ':') return false;
        }
        return path.matches("[A-Za-z0-9._/-]+");
    }

    private static void checkTarEntry(String name, byte type, long size) throws IOException {
        if (type != 0 && type != '0' && type != '5') {
            throw new IOException(".hkp 含不支持的 tar 条目类型：" + name + " type=" + (char) type);
        }
        if (size < 0 || size > 32L * 1024L * 1024L) {
            throw new IOException(".hkp 内部条目体积异常：" + name);
        }
    }

    private static int tarPadding(long size) {
        return (int) ((512L - (size % 512L)) % 512L);
    }

    private static boolean isElf32Arm(byte[] head, int expectedType) {
        if (head == null || head.length < 20) return false;
        int eType = (head[16] & 0xFF) | ((head[17] & 0xFF) << 8);
        return (head[0] & 0xFF) == 0x7F && head[1] == 'E' && head[2] == 'L' && head[3] == 'F'
                && head[4] == 1 && head[5] == 1 && head[6] == 1
                && (head[18] & 0xFF) == 40 && eType == expectedType;
    }

    private static boolean containsAscii(byte[] haystack, String needle) {
        if (haystack == null || needle == null || needle.isEmpty()) return false;
        byte[] nb = needle.getBytes(StandardCharsets.US_ASCII);
        outer:
        for (int i = 0; i + nb.length <= haystack.length; i++) {
            for (int j = 0; j < nb.length; j++) {
                if (haystack[i + j] != nb[j]) continue outer;
            }
            return true;
        }
        return false;
    }

    private static String hex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) sb.append(String.format(Locale.ROOT, "%02x", b & 0xFF));
        return sb.toString();
    }

    private static boolean readTarBlock(InputStream in, byte[] blk) throws IOException {
        int off = 0;
        while (off < 512) {
            int n = in.read(blk, off, 512 - off);
            if (n < 0) {
                if (off == 0) return false;
                throw new EOFException("tar 头截断");
            }
            off += n;
        }
        return true;
    }

    private static byte[] readExactBytes(InputStream in, int len) throws IOException {
        byte[] b = new byte[len];
        int off = 0;
        while (off < len) {
            int n = in.read(b, off, len - off);
            if (n < 0) throw new EOFException("tar 条目数据截断");
            off += n;
        }
        return b;
    }

    private static void skipExact(InputStream in, long rem) throws IOException {
        byte[] buf = new byte[4096];
        while (rem > 0) {
            int chunk = (int) Math.min(buf.length, rem);
            int n = in.read(buf, 0, chunk);
            if (n < 0) throw new EOFException("tar 数据提前结束");
            rem -= n;
        }
    }

    private static String readTarString(byte[] hdr, int off, int max) {
        int len = 0;
        while (len < max && hdr[off + len] != 0) len++;
        return new String(hdr, off, len, StandardCharsets.UTF_8).trim();
    }

    private static long parseTarOctal(byte[] hdr, int off, int max) throws IOException {
        String s = readTarString(hdr, off, max);
        if (s.isEmpty()) return 0;
        try {
            return Long.parseLong(s, 8);
        } catch (NumberFormatException e) {
            throw new IOException("无效的 tar 八进制尺寸: " + s);
        }
    }

    private static byte[] copyOf(byte[] src, int len) {
        byte[] out = new byte[len];
        System.arraycopy(src, 0, out, 0, len);
        return out;
    }

    private static String escapeJson(String s) {
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '"' || c == '\\') sb.append('\\').append(c);
            else if (c >= 0x20) sb.append(c);
        }
        return sb.toString();
    }

    static String jsonString(String json, String key) {
        if (json == null) return "";
        Pattern p = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*:\\s*\"((?:\\\\.|[^\"\\\\])*)\"");
        Matcher m = p.matcher(json);
        if (!m.find()) return "";
        return m.group(1).replace("\\\"", "\"").replace("\\\\", "\\");
    }

    static long jsonLong(String json, String key, long def) {
        if (json == null) return def;
        Pattern p = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*:\\s*(-?\\d+)");
        Matcher m = p.matcher(json);
        if (!m.find()) return def;
        try {
            return Long.parseLong(m.group(1));
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static List<String> parseInboxArray(String json) {
        List<String> out = new ArrayList<>();
        int idx = json.indexOf("\"inbox\"");
        if (idx < 0) return out;
        int lb = json.indexOf('[', idx);
        int rb = lb >= 0 ? json.indexOf(']', lb) : -1;
        if (lb < 0 || rb < 0) return out;
        String sub = json.substring(lb + 1, rb);
        Matcher m = Pattern.compile("\"((?:\\\\.|[^\"\\\\])*)\"").matcher(sub);
        while (m.find()) out.add(m.group(1));
        return out;
    }

    private static List<InstalledApp> parseInstalledApps(String json) {
        List<InstalledApp> out = new ArrayList<>();
        int rIdx = json.indexOf("\"registry\"");
        if (rIdx < 0) return out;
        int aIdx = json.indexOf("\"apps\"", rIdx);
        if (aIdx < 0) return out;
        int lb = json.indexOf('[', aIdx);
        if (lb < 0) return out;
        int depth = 0;
        int objStart = -1;
        boolean inStr = false;
        for (int i = lb + 1; i < json.length(); i++) {
            char c = json.charAt(i);
            if (c == '"' && (i == 0 || json.charAt(i - 1) != '\\')) {
                inStr = !inStr;
                continue;
            }
            if (inStr) continue;
            if (c == '{') {
                if (depth == 0) objStart = i;
                depth++;
            } else if (c == '}') {
                depth--;
                if (depth == 0 && objStart >= 0) {
                    String obj = json.substring(objStart, i + 1);
                    String id = jsonString(obj, "id");
                    if (!id.isEmpty()) {
                        out.add(new InstalledApp(
                                id,
                                jsonString(obj, "name"),
                                jsonString(obj, "version"),
                                jsonString(obj, "category")));
                    }
                    objStart = -1;
                }
            } else if (c == ']' && depth == 0) {
                break;
            }
        }
        return out;
    }

    private static List<InstalledTheme> parseInstalledThemes(String json) {
        List<InstalledTheme> out = new ArrayList<>();
        if (json == null || json.isEmpty()) return out;
        try {
            JSONObject root = new JSONObject(json);
            JSONArray arr = root.optJSONArray("themes");
            if (arr == null) return out;
            for (int i = 0; i < arr.length(); i++) {
                JSONObject obj = arr.optJSONObject(i);
                if (obj == null) continue;
                String id = obj.optString("id", "").trim();
                if (id.isEmpty()) continue;
                out.add(new InstalledTheme(
                        id,
                        obj.optString("name", id),
                        obj.optString("version", ""),
                        obj.optString("description", ""),
                        obj.optBoolean("has_home", false),
                        obj.optBoolean("has_wallpaper", false),
                        obj.optBoolean("has_boot_anim", false),
                        obj.optBoolean("has_shutdown_anim", false)));
            }
        } catch (JSONException ignored) {
            return out;
        }
        return out;
    }
}
