// hk-install — .hkp (schema 1) package installer, uninstaller & multi-call shell host.
// Supports:
//   hk-install --shell [--daemon]         (out-of-process HaruKaze UI & lifecycle host)
//   hk-install [--force] <pkg.hkp>        (supports kind="process" apps & kind="runtime" framework)
//   hk-install --uninstall <app-id>
#include "hk_shell_entry.h"
#include "hk_bridge_shm.h"
#include "hk_theme_engine.hpp"

#include <QtCore/qstring.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qdir.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonarray.h>
#include <QtCore/qcryptographichash.h>
#include <QtCore/qdatetime.h>
#include <zlib.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <vector>

namespace {
const char *kRootDefault       = "/media/flash/userdata/harukaze";
const char *kRuntimeId         = "harukaze-runtime";
const char *kRebootFlagPath    = "/tmp/hk-reboot.flag";
const quint64 kMinFreeBytes    = 15ULL * 1024ULL * 1024ULL; // 15 MiB safety floor on userdata

const char *rootDirPath()
{
    const char *env = std::getenv("HARUKAZE_ROOT");
    return (env && env[0] == '/') ? env : kRootDefault;
}

struct Entry {
    QString path;
    QByteArray data;
    bool isFile;
    Entry() : isFile(false) {}
};

int fail(const char *msg, int code = 1)
{
    std::fprintf(stderr, "%s\n", msg);
    return code;
}

bool checkFreeSpace(const QString &dirPath, quint64 minBytes)
{
    struct statvfs st;
    if (::statvfs(dirPath.toUtf8().constData(), &st) != 0) return true;
    const quint64 bsize = st.f_frsize ? static_cast<quint64>(st.f_frsize)
                                      : static_cast<quint64>(st.f_bsize);
    const quint64 avail = static_cast<quint64>(st.f_bavail) * bsize;
    return avail >= minBytes;
}

QByteArray field(const char *p, int n)
{
    int len = 0;
    while (len < n && p[len] != '\0') ++len;
    return QByteArray(p, len);
}

QString sha256hex(const QByteArray &b)
{
    return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex());
}

bool isValidAppId(const QString &id)
{
    if (id.size() < 2 || id.size() > 32) return false;
    const QByteArray b = id.toUtf8();
    if (b.size() != id.size()) return false;
    for (int i = 0; i < b.size(); ++i) {
        const char c = b[i];
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9');
        if (i == 0 && !alnum) return false;
        if (!alnum && c != '-') return false;
    }
    return true;
}

bool isValidThemeId(const QString &id)
{
    if (id.size() < 2 || id.size() > 47) return false;
    if (id == QLatin1String("stock") || id.contains(QLatin1String(".."))) return false;
    const QByteArray b = id.toUtf8();
    if (b.size() != id.size()) return false;
    for (int i = 0; i < b.size(); ++i) {
        const char c = b[i];
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9');
        if (i == 0 && !alnum) return false;
        if (!alnum && c != '-' && c != '_' && c != '.') return false;
    }
    return true;
}

bool parseSemVer(const QString &v, int out[3])
{
    const QStringList parts = v.split(QLatin1Char('.'));
    if (parts.size() != 3) return false;
    for (int i = 0; i < 3; ++i) {
        const QString &s = parts.at(i);
        if (s.isEmpty() || (s.size() > 1 && s.startsWith(QLatin1Char('0')))) return false;
        bool ok = false;
        const int val = s.toInt(&ok);
        if (!ok || val < 0) return false;
        out[i] = val;
    }
    return true;
}

int compareSemVer(const QString &a, const QString &b)
{
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    if (!parseSemVer(a, va) || !parseSemVer(b, vb)) return a.compare(b);
    for (int i = 0; i < 3; ++i) {
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

bool readOctal(const QByteArray &f, qint64 &out)
{
    const QByteArray s = f.trimmed();
    if (s.isEmpty()) { out = 0; return true; }
    bool ok = false;
    out = QByteArray(s).toLongLong(&ok, 8);
    return ok;
}

bool parseTar(const QString &file, std::vector<Entry> &entries)
{
    gzFile gz = gzopen(file.toUtf8().constData(), "rb");
    if (!gz) {
        std::fprintf(stderr, "E_STRUCT: cannot open %s\n", file.toUtf8().constData());
        return false;
    }
    char block[512];
    qint64 total = 0;
    while (gzread(gz, block, 512) == 512) {
        if (block[0] == 0) break;
        const char typeflag = block[156];
        if (typeflag != '\0' && typeflag != '0' && typeflag != '5') {
            gzclose(gz);
            return false;
        }
        Entry e;
        const QByteArray name(field(block + 0, 100));
        if (typeflag == '5' || (!name.isEmpty() && name[name.size() - 1] == '/')) {
            e.isFile = false;
            e.path = QString::fromUtf8(name);
        } else {
            e.isFile = true;
            e.path = QString::fromUtf8(name);
            qint64 size = 0;
            if (!readOctal(field(block + 124, 12), size) || size < 0 || size > 32 * 1024 * 1024) {
                gzclose(gz);
                return false;
            }
            total += size;
            if (total > 32 * 1024 * 1024) {
                gzclose(gz);
                return false;
            }
            e.data.resize(static_cast<int>(size));
            if (size) {
                int got = gzread(gz, e.data.data(), static_cast<unsigned>(size));
                if (got != size) { gzclose(gz); return false; }
                const int pad = (512 - (size % 512)) % 512;
                if (pad) {
                    char tmp[512];
                    if (gzread(gz, tmp, pad) != pad) { gzclose(gz); return false; }
                }
            }
        }
        const QString p = e.path;
        if (p.isEmpty() || p.startsWith(QLatin1String("/")) || p.contains(QLatin1String("..")) ||
            p.contains(QLatin1Char('\\')) || p.contains(QLatin1String("./")) ||
            p.contains(QLatin1Char('\0')) || entries.size() >= 256) {
            gzclose(gz);
            return false;
        }
        entries.push_back(e);
    }
    gzclose(gz);
    return !entries.empty();
}

bool findEntry(const std::vector<Entry> &entries, const QString &path, QByteArray &out)
{
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].isFile && entries[i].path == path) {
            out = entries[i].data;
            return true;
        }
    }
    return false;
}

bool isElf32Arm(const QByteArray &b)
{
    return b.size() > 20 && b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F' &&
           b[4] == 1 && b[5] == 1 && static_cast<unsigned char>(b[18]) == 40;
}

bool isElf32ArmShared(const QByteArray &b)
{
    if (!isElf32Arm(b)) return false;
    const quint16 eType = static_cast<quint16>(
        static_cast<unsigned char>(b[16]) | (static_cast<unsigned char>(b[17]) << 8));
    return eType == 3; // ET_DYN
}

bool hasAe7SixKeyExports(const QByteArray &b)
{
    return b.contains(QByteArray("\0harukaze_key_left\0", 19)) &&
           b.contains(QByteArray("\0harukaze_key_right\0", 20));
}

bool hostRequiresAe7SixKey(const QString &root)
{
    QFile curSo(root + QLatin1String("/libharukaze.so"));
    if (!curSo.open(QIODevice::ReadOnly)) return false;
    return hasAe7SixKeyExports(curSo.readAll());
}

bool hasInterpreter(const QByteArray &b)
{
    return b.contains(QByteArray("/lib/ld-linux-armhf.so.3"));
}

bool writeAll(const QString &path, const QByteArray &data)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    if (f.write(data) != data.size()) return false;
    f.flush();
    ::fsync(f.handle());
    return true;
}

bool atomicReplaceFile(const QString &targetPath, const QByteArray &data, mode_t mode)
{
    const QFileInfo fi(targetPath);
    QDir().mkpath(fi.absolutePath());
    const QString tmpPath = fi.absolutePath() + QLatin1String("/.u")
                          + QString::number(int(::getpid()), 36);
    if (!writeAll(tmpPath, data)) {
        QFile::remove(tmpPath);
        return false;
    }
    ::chmod(tmpPath.toUtf8().constData(), mode);
    if (::rename(tmpPath.toUtf8().constData(), targetPath.toUtf8().constData()) != 0) {
        QFile::remove(tmpPath);
        return false;
    }
    return true;
}

bool atomicWriteJson(const QString &targetPath, const QJsonObject &rootObj)
{
    const QString rootDir = QString::fromUtf8(rootDirPath());
    QDir().mkpath(rootDir + QLatin1String("/tmp"));
    // YAFFS2 short tmp filename (<= 15 chars)
    const QString tmpFile = rootDir + QLatin1String("/tmp/.j")
                          + QString::number(int(::getpid()), 36);
    const QByteArray bytes = QJsonDocument(rootObj).toJson(QJsonDocument::Indented);
    if (!writeAll(tmpFile, bytes)) return false;
    if (::rename(tmpFile.toUtf8().constData(), targetPath.toUtf8().constData()) != 0) {
        QFile::remove(tmpFile);
        return false;
    }
    return true;
}

QJsonArray readCurrentThemes(const QString &path)
{
    QJsonArray arr;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        QJsonParseError e;
        const QJsonDocument d = QJsonDocument::fromJson(f.readAll(), &e);
        if (e.error == QJsonParseError::NoError && d.isObject())
            arr = d.object().value(QLatin1String("themes")).toArray();
    }
    return arr;
}

QJsonArray readCurrentApps(const QString &path)
{
    QJsonArray arr;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        QJsonParseError e;
        const QJsonDocument d = QJsonDocument::fromJson(f.readAll(), &e);
        if (e.error == QJsonParseError::NoError && d.isObject())
            arr = d.object().value(QLatin1String("apps")).toArray();
    }
    return arr;
}

bool removeDirRecursive(const QString &dirPath)
{
    QDir dir(dirPath);
    if (!dir.exists()) return true;
    const QFileInfoList list = dir.entryInfoList(
        QDir::NoDotAndDotDot | QDir::System | QDir::Hidden | QDir::AllDirs | QDir::Files);
    for (int i = 0; i < list.size(); ++i) {
        const QFileInfo &fi = list.at(i);
        if (fi.isDir() && !fi.isSymLink()) {
            if (!removeDirRecursive(fi.absoluteFilePath())) return false;
        } else {
            if (!QFile::remove(fi.absoluteFilePath())) return false;
        }
    }
    return QDir().rmdir(dirPath);
}

bool pruneOldVersions(const QString &appsDir, const QString &keepVersion)
{
    QDir dir(appsDir);
    if (!dir.exists()) return true;
    const QFileInfoList list = dir.entryInfoList(
        QDir::NoDotAndDotDot | QDir::System | QDir::Hidden | QDir::AllDirs | QDir::Files);
    bool ok = true;
    for (int i = 0; i < list.size(); ++i) {
        const QFileInfo &fi = list.at(i);
        if (fi.fileName() == keepVersion) continue;
        const bool removed = (fi.isDir() && !fi.isSymLink())
            ? removeDirRecursive(fi.absoluteFilePath())
            : QFile::remove(fi.absoluteFilePath());
        if (!removed) ok = false;
    }
    return ok;
}

int doUninstallTheme(const QString &id)
{
    if (!isValidThemeId(id))
        return fail("E_SCHEMA: invalid or protected theme id", 2);
    const QString root = QString::fromUtf8(rootDirPath());
    // If currently active, revert to stock first and wake hkd to stop hk-theme
    {
        QFile cf(root + QLatin1String("/theme.cfg"));
        if (cf.open(QIODevice::ReadOnly)) {
            if (QString::fromUtf8(cf.read(64)).trimmed() == id) {
                atomicReplaceFile(root + QLatin1String("/theme.cfg"), QByteArray("stock\n"), 0644);
                const int cfd = ::open(HK_CTL_FIFO_PATH, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
                if (cfd >= 0) { const char cmd = 'T'; if (::write(cfd, &cmd, 1) < 0) {} ::close(cfd); }
            }
        }
    }
    const QString jsonPath = root + QLatin1String("/themes.json");
    QJsonArray arr = readCurrentThemes(jsonPath);
    bool found = false;
    for (int i = arr.size() - 1; i >= 0; --i) {
        if (arr.at(i).toObject().value(QLatin1String("id")).toString() == id) {
            arr.removeAt(i);
            found = true;
        }
    }
    const QString themeDir = root + QLatin1String("/themes/") + id;
    if (!found && !QDir(themeDir).exists())
        return fail("E_NOTFOUND: theme not installed", 4);

    QJsonObject rootObj;
    rootObj.insert(QLatin1String("schema"), 1);
    rootObj.insert(QLatin1String("themes"), arr);
    if (!atomicWriteJson(jsonPath, rootObj))
        return fail("E_IO: cannot update themes.json");
    if (!removeDirRecursive(themeDir))
        return fail("E_IO: theme removed from manifest, but dir cleanup incomplete");
    std::printf("OK uninstall-theme %s\n", id.toUtf8().constData());
    return 0;
}

int installThemePackage(const QString &id, const QString &name, const QString &version,
                        const QString &description, const std::vector<Entry> &entries, bool force)
{
    const QString root = QString::fromUtf8(rootDirPath());
    QByteArray themeJsonBytes;
    if (!findEntry(entries, QLatin1String("theme.json"), themeJsonBytes))
        return fail("E_SCHEMA: theme package missing theme.json");

    const QString jsonPath = root + QLatin1String("/themes.json");
    QJsonArray arr = readCurrentThemes(jsonPath);
    for (int i = 0; i < arr.size(); ++i) {
        const QJsonObject existing = arr.at(i).toObject();
        if (existing.value(QLatin1String("id")).toString() == id) {
            const QString curVer = existing.value(QLatin1String("version")).toString();
            const int cmp = compareSemVer(version, curVer);
            if (!force && cmp < 0) {
                std::fprintf(stderr, "E_VERSION: theme downgrade %s < %s rejected\n",
                             version.toUtf8().constData(), curVer.toUtf8().constData());
                return 3;
            }
        }
    }

    const QString baseDir  = root + QLatin1String("/themes/") + id;
    const QString finalDir = baseDir + QLatin1String("/") + version;
    QDir().mkpath(baseDir);

    QString tmpDir;
    {
        QDir().mkpath(root + QLatin1String("/tmp"));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        bool claimed = false;
        for (int i = 0; i < 64 && !claimed; ++i) {
            const QString cand = root + QLatin1String("/tmp/m") + QString::number((now + i) & 0xFFFFFFLL, 36);
            claimed = QDir().mkdir(cand);
            if (claimed) { tmpDir = cand; ::chmod(cand.toUtf8().constData(), 0755); }
        }
        if (!claimed) return fail("E_IO: cannot create theme staging dir");
    }

    bool hasHome = false, hasWall = false, hasBoot = false, hasShut = false, hasSettings = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].isFile) continue;
        const QString &rel = entries[i].path;
        if (rel == QLatin1String("home/layout.json")) hasHome = true;
        if (rel == QLatin1String("home/settings.json")) hasSettings = true;
        if (rel.startsWith(QLatin1String("home/bin/"))) hasHome = true;
        if (rel.startsWith(QLatin1String("wallpaper/"))) hasWall = true;
        if (rel == QLatin1String("anim/boot.mkv")) hasBoot = true;
        if (rel == QLatin1String("anim/shutdown.h264")) hasShut = true;

        const QString target = tmpDir + QLatin1String("/") + rel;
        const QString parent = QFileInfo(target).absolutePath();
        QDir().mkpath(parent);
        ::chmod(parent.toUtf8().constData(), 0755);
        if (!writeAll(target, entries[i].data)) {
            removeDirRecursive(tmpDir);
            return fail("E_IO: theme file write failed");
        }
        const mode_t m = rel.startsWith(QLatin1String("home/bin/")) ? 0755 : 0644;
        ::chmod(target.toUtf8().constData(), m);
    }

    // Run Safety Validator before publishing!
    char verr[192] = {};
    if (hk_theme_validate_dir(tmpDir.toUtf8().constData(), verr, sizeof(verr)) != 0) {
        removeDirRecursive(tmpDir);
        std::fprintf(stderr, "E_THEME_SAFETY: %s\n", verr[0] ? verr : "validation failed");
        return 1;
    }

    if (QDir(finalDir).exists() && !removeDirRecursive(finalDir)) {
        removeDirRecursive(tmpDir);
        return fail("E_IO: cannot replace existing theme version");
    }
    if (!QDir().rename(tmpDir, finalDir)) {
        removeDirRecursive(tmpDir);
        return fail("E_IO: cannot publish theme dir");
    }

    QJsonObject th;
    th.insert(QLatin1String("schema"), 1);
    th.insert(QLatin1String("id"), id);
    th.insert(QLatin1String("name"), name);
    th.insert(QLatin1String("version"), version);
    if (!description.isEmpty()) th.insert(QLatin1String("description"), description);
    th.insert(QLatin1String("dir"), finalDir);
    th.insert(QLatin1String("has_home"), hasHome);
    th.insert(QLatin1String("has_wallpaper"), hasWall);
    th.insert(QLatin1String("has_boot_anim"), hasBoot);
    th.insert(QLatin1String("has_shutdown_anim"), hasShut);
    th.insert(QLatin1String("has_settings"), hasSettings);

    for (int i = arr.size() - 1; i >= 0; --i) {
        if (arr.at(i).toObject().value(QLatin1String("id")).toString() == id) arr.removeAt(i);
    }
    arr.append(th);
    QJsonObject rootObj;
    rootObj.insert(QLatin1String("schema"), 1);
    rootObj.insert(QLatin1String("themes"), arr);
    if (!atomicWriteJson(jsonPath, rootObj))
        return fail("E_IO: cannot commit themes.json");

    pruneOldVersions(baseDir, version);
    std::printf("OK theme %s %s\n", id.toUtf8().constData(), version.toUtf8().constData());
    std::fflush(stdout);
    return 0;
}

int doUninstall(const QString &id)
{
    if (!isValidAppId(id) || id == QLatin1String(kRuntimeId))
        return fail("E_SCHEMA: invalid or protected app id", 2);
    const QString root = QString::fromUtf8(rootDirPath());
    const QString jsonPath = root + QLatin1String("/apps.json");
    QJsonArray arr = readCurrentApps(jsonPath);
    bool foundInJson = false;
    for (int i = arr.size() - 1; i >= 0; --i) {
        if (arr.at(i).toObject().value(QLatin1String("id")).toString() == id) {
            arr.removeAt(i);
            foundInJson = true;
        }
    }
    const QString appsDir = root + QLatin1String("/apps/") + id;
    if (!foundInJson && !QDir(appsDir).exists())
        return fail("E_NOTFOUND: app not installed", 4);

    QJsonObject rootObj;
    rootObj.insert(QLatin1String("schema"), 1);
    rootObj.insert(QLatin1String("apps"), arr);
    if (!atomicWriteJson(jsonPath, rootObj))
        return fail("E_IO: cannot update apps.json");

    if (!removeDirRecursive(appsDir))
        return fail("E_IO: removed from manifest, but version dir cleanup incomplete");

    std::printf("OK uninstall %s\n", id.toUtf8().constData());
    return 0;
}

int installRuntimePackage(const QString &version, const QJsonArray &files,
                          const std::vector<Entry> &entries, bool force)
{
    const QString root = QString::fromUtf8(rootDirPath());
    const QString verFile = root + QLatin1String("/runtime.version");
    QString curVer;
    {
        QFile vf(verFile);
        if (vf.open(QIODevice::ReadOnly))
            curVer = QString::fromUtf8(vf.read(64)).trimmed();
    }
    if (!force && !curVer.isEmpty()) {
        const int cmp = compareSemVer(version, curVer);
        if (cmp < 0) {
            std::fprintf(stderr, "E_VERSION: runtime downgrade %s < %s rejected\n",
                         version.toUtf8().constData(), curVer.toUtf8().constData());
            return 3;
        }
        if (cmp == 0) {
            std::fprintf(stderr, "E_VERSION: runtime %s already installed\n",
                         version.toUtf8().constData());
            return 3;
        }
    }

    QByteArray prevSoHash;
    {
        QFile curSo(root + QLatin1String("/libharukaze.so"));
        if (curSo.open(QIODevice::ReadOnly)) {
            prevSoHash = QCryptographicHash::hash(curSo.readAll(), QCryptographicHash::Sha256);
        }
    }

    struct Target { QString pkgPath; QString dstPath; bool isSharedLib; QByteArray data; };
    std::vector<Target> plan;
    bool hasMainSo = false;
    bool soChanged = true;

    for (int i = 0; i < files.size(); ++i) {
        const QString p = files.at(i).toObject().value(QLatin1String("path")).toString();
        QByteArray data;
        if (!findEntry(entries, p, data))
            return fail("E_HASH: missing runtime file");

        Target t;
        t.pkgPath = p;
        t.data = data;
        if (p == QLatin1String("lib/libharukaze.so")) {
            if (!isElf32ArmShared(data))
                return fail("E_ELF: libharukaze.so is not ARM32 ET_DYN");
            if (hostRequiresAe7SixKey(root) && !hasAe7SixKeyExports(data))
                return fail("E_ABI: libharukaze.so missing AE7 6-key exports");
            t.dstPath = root + QLatin1String("/libharukaze.so");
            t.isSharedLib = true;
            hasMainSo = true;
            const QByteArray newHash = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
            if (!prevSoHash.isEmpty() && prevSoHash == newHash) soChanged = false;
        } else if (p == QLatin1String("bin/hk-install")) {
            if (!isElf32Arm(data) || !hasInterpreter(data))
                return fail("E_ELF: hk-install invalid ARM32 binary");
            t.dstPath = root + QLatin1String("/bin/hk-install");
            t.isSharedLib = false;
        } else if (p == QLatin1String("bin/hk-shell")) {
            if (!isElf32Arm(data) || !hasInterpreter(data))
                return fail("E_ELF: hk-shell invalid ARM32 binary");
            t.dstPath = root + QLatin1String("/bin/hk-shell");
            t.isSharedLib = false;
        } else if (p == QLatin1String("bin/hkd") ||
                   p == QLatin1String("bin/hk-theme") ||
                   p == QLatin1String("bin/hk-anim-apply")) {
            if (!isElf32Arm(data) || !hasInterpreter(data))
                return fail("E_ELF: hkd/theme/anim invalid ARM32 binary");
            t.dstPath = root + QLatin1String("/") + p;
            t.isSharedLib = false;
        } else if (p == QLatin1String("res/icon.png")) {
            continue;
        } else {
            std::fprintf(stderr, "E_SCHEMA: disallowed runtime path %s\n", p.toUtf8().constData());
            return 1;
        }
        plan.push_back(t);
    }

    if (!hasMainSo)
        return fail("E_SCHEMA: runtime package must include lib/libharukaze.so");

    for (size_t i = 0; i < plan.size(); ++i) {
        // Tier-1 hot-reload optimization: skip rewriting libharukaze.so when SHA-256 is unchanged
        if (plan[i].isSharedLib && !soChanged) continue;
        if (!atomicReplaceFile(plan[i].dstPath, plan[i].data, 0755)) {
            std::fprintf(stderr, "E_IO: atomic replace failed for %s\n",
                         plan[i].dstPath.toUtf8().constData());
            return 1;
        }
    }

    const QByteArray verBytes = (version + QLatin1String("\n")).toUtf8();
    atomicReplaceFile(verFile, verBytes, 0644);
    if (soChanged) {
        writeAll(QString::fromLatin1(kRebootFlagPath), verBytes);
    } else {
        ::unlink(kRebootFlagPath);
    }
    ::sync();

    // Signal active hk-shell to terminate cleanly so next frame/entry loads the new binary
    {
        QFile pf(QString::fromLatin1(HK_SHELL_PID_PATH));
        if (pf.open(QIODevice::ReadOnly)) {
            bool ok = false;
            const int spid = QString::fromUtf8(pf.read(32)).trimmed().toInt(&ok);
            if (ok && spid > 1) ::kill(pid_t(spid), SIGTERM);
        }
    }
    // Ask hkd to hot-exec its updated binary
    // Signal hkd to hot-reload cleanly. Note: legacy <0.10.0 hkd used execv("/proc/self/exe")
    // which re-execs the unlinked old inode after atomic rename; detect a deleted hkd exe and
    // respawn the new on-disk bin/hkd cleanly so upgrades from 0.9.x immediately gain 0.10.0 hkd.
    {
        bool respawnedLegacyHkd = false;
        const QString hkdPath = root + QLatin1String("/bin/hkd");
        DIR *pd = ::opendir("/proc");
        if (pd) {
            struct dirent *de = nullptr;
            while ((de = ::readdir(pd)) != nullptr) {
                if (!std::isdigit(static_cast<unsigned char>(de->d_name[0]))) continue;
                char lp[64], target[320];
                std::snprintf(lp, sizeof(lp), "/proc/%s/exe", de->d_name);
                ssize_t n = ::readlink(lp, target, sizeof(target) - 1);
                if (n <= 0) continue;
                target[n] = '\0';
                if (std::strstr(target, "/bin/hkd") && std::strstr(target, "(deleted)")) {
                    pid_t oldPid = static_cast<pid_t>(std::atoi(de->d_name));
                    if (oldPid > 1) {
                        ::kill(oldPid, SIGTERM);
                        for (int i = 0; i < 15; ++i) {
                            if (::kill(oldPid, 0) != 0 && errno == ESRCH) break;
                            ::usleep(50000);
                        }
                        if (::kill(oldPid, 0) == 0) ::kill(oldPid, SIGKILL);
                        respawnedLegacyHkd = true;
                    }
                }
            }
            ::closedir(pd);
        }
        if (respawnedLegacyHkd && ::access(hkdPath.toUtf8().constData(), X_OK) == 0) {
            pid_t pid = ::fork();
            if (pid == 0) {
                ::setsid();
                int dn = ::open("/dev/null", O_RDWR);
                if (dn >= 0) {
                    ::dup2(dn, 0);
                    ::dup2(dn, 1);
                    ::dup2(dn, 2);
                    if (dn > 2) ::close(dn);
                }
                for (int fd = 3; fd < 256; ++fd) ::close(fd);
                QByteArray hb = hkdPath.toUtf8();
                QByteArray rb = root.toUtf8();
                char *argvHkd[] = {
                    hb.data(),
                    const_cast<char *>("--port"),
                    const_cast<char *>("10088"),
                    const_cast<char *>("--root"),
                    rb.data(),
                    nullptr
                };
                ::execv(hb.constData(), argvHkd);
                ::_exit(127);
            }
        } else {
            const int cfd = ::open(HK_CTL_FIFO_PATH, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
            if (cfd >= 0) {
                const char cmd = 'R';
                if (::write(cfd, &cmd, 1) < 0) {}
                ::close(cfd);
            }
        }
    }

    if (soChanged) {
        std::printf("OK runtime %s (reboot required)\n", version.toUtf8().constData());
    } else {
        std::printf("OK runtime %s (hot-reload)\n", version.toUtf8().constData());
    }
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "--shell") == 0) {
        return run_hk_shell(argc - 1, argv + 1);
    }
    if (argc == 3 && std::strcmp(argv[1], "--uninstall") == 0) {
        return doUninstall(QString::fromUtf8(argv[2]));
    }
    if (argc == 3 && std::strcmp(argv[1], "--uninstall-theme") == 0) {
        return doUninstallTheme(QString::fromUtf8(argv[2]));
    }
    bool force = false;
    QString pkg;
    if (argc == 2) {
        pkg = QString::fromUtf8(argv[1]);
    } else if (argc == 3 && std::strcmp(argv[1], "--force") == 0) {
        force = true;
        pkg = QString::fromUtf8(argv[2]);
    } else {
        std::fprintf(stderr, "usage: hk-install [--force] <pkg.hkp>\n"
                             "       hk-install --uninstall <app-id>\n"
                             "       hk-install --shell [--daemon]\n");
        return 2;
    }

    const QString root = QString::fromUtf8(rootDirPath());
    if (!checkFreeSpace(root, kMinFreeBytes))
        return fail("E_SPACE: userdata free space below 15 MiB");

    const QFileInfo pkgInfo(pkg);
    if (!pkgInfo.exists() || pkgInfo.size() <= 0 || pkgInfo.size() > 8 * 1024 * 1024)
        return fail("E_STRUCT: package missing or exceeds 8 MiB");

    std::vector<Entry> entries;
    if (!parseTar(pkg, entries))
        return fail("E_STRUCT: unsafe tar or size limit exceeded");

    QByteArray manifest;
    if (!findEntry(entries, QLatin1String("manifest.json"), manifest))
        return fail("E_SCHEMA: missing manifest.json");

    QJsonParseError perr;
    const QJsonDocument md = QJsonDocument::fromJson(manifest, &perr);
    if (perr.error != QJsonParseError::NoError || !md.isObject())
        return fail("E_SCHEMA: invalid JSON");
    const QJsonObject mo = md.object();
    if (mo.value(QLatin1String("schema")).toInt(-1) != 1)
        return fail("E_SCHEMA: schema must be 1");

    const QString id = mo.value(QLatin1String("id")).toString();
    const QString version = mo.value(QLatin1String("version")).toString();
    const QString name = mo.value(QLatin1String("name")).toString().trimmed();
    const QString category = mo.value(QLatin1String("category")).toString();
    const QString kind = mo.value(QLatin1String("kind")).toString();
    const QString exec = mo.value(QLatin1String("exec")).toString();
    const QString description = mo.value(QLatin1String("description")).toString().trimmed();
    int verNums[3];

    const bool isRuntime = (kind == QLatin1String("runtime") && id == QLatin1String(kRuntimeId));
    const bool isTheme   = (kind == QLatin1String("theme"));
    const bool idOk      = isTheme ? isValidThemeId(id) : isValidAppId(id);
    const bool catOk     = (category == QLatin1String("connect") || category == QLatin1String("device") ||
                            category == QLatin1String("tools") || category == QLatin1String("system") ||
                            (isTheme && category == QLatin1String("themes")));
    if (!idOk || !parseSemVer(version, verNums) ||
        name.isEmpty() || name.size() > 24 || description.size() > 120 || !catOk)
        return fail("E_SCHEMA: missing or invalid field");

    if (!isRuntime && !isTheme && (kind != QLatin1String("process") || !exec.startsWith(QLatin1String("bin/"))))
        return fail("E_SCHEMA: invalid kind or exec");

    const QJsonArray files = mo.value(QLatin1String("files")).toArray();
    if (files.isEmpty()) return fail("E_SCHEMA: files empty");
    bool execListed = false;
    for (int i = 0; i < files.size(); ++i) {
        const QJsonObject fo = files.at(i).toObject();
        const QString p = fo.value(QLatin1String("path")).toString();
        const QString want = fo.value(QLatin1String("sha256")).toString();
        const int wantSize = fo.value(QLatin1String("size")).toInt(-1);
        QByteArray data;
        if (!findEntry(entries, p, data)) {
            std::fprintf(stderr, "E_HASH: missing %s\n", p.toUtf8().constData());
            return 1;
        }
        if (wantSize >= 0 && data.size() != wantSize) {
            std::fprintf(stderr, "E_HASH: size mismatch %s\n", p.toUtf8().constData());
            return 1;
        }
        if (sha256hex(data) != want) {
            std::fprintf(stderr, "E_HASH: mismatch %s\n", p.toUtf8().constData());
            return 1;
        }
        if (!isRuntime && !isTheme && p == exec) execListed = true;
    }

    if (isRuntime) {
        return installRuntimePackage(version, files, entries, force);
    }
    if (isTheme) {
        return installThemePackage(id, name, version, description, entries, force);
    }

    if (!execListed) return fail("E_SCHEMA: exec not listed in files[]");

    QByteArray elf;
    if (!findEntry(entries, exec, elf)) return fail("E_ELF: exec missing");
    if (!isElf32Arm(elf) || !hasInterpreter(elf))
        return fail("E_ELF: wrong machine or interpreter");

    const QString jsonPath = root + QLatin1String("/apps.json");
    QJsonArray arr = readCurrentApps(jsonPath);
    for (int i = 0; i < arr.size(); ++i) {
        const QJsonObject existing = arr.at(i).toObject();
        if (existing.value(QLatin1String("id")).toString() == id) {
            const QString curVer = existing.value(QLatin1String("version")).toString();
            const int cmp = compareSemVer(version, curVer);
            if (!force && cmp < 0) {
                std::fprintf(stderr, "E_VERSION: downgrade %s < %s rejected\n",
                             version.toUtf8().constData(), curVer.toUtf8().constData());
                return 3;
            }
            if (!force && cmp == 0 && QDir(root + QLatin1String("/apps/") + id + QLatin1String("/") + version).exists()) {
                std::fprintf(stderr, "E_VERSION: %s already installed\n", version.toUtf8().constData());
                return 3;
            }
        }
    }

    const QString appsDir = root + QLatin1String("/apps/") + id;
    const QString finalDir = appsDir + QLatin1String("/") + version;
    QDir().mkpath(appsDir);
    if (!force && QDir(finalDir).exists()) {
        std::fprintf(stderr, "E_VERSION: %s already installed\n", version.toUtf8().constData());
        return 3;
    }

    QString tmpDir;
    {
        QDir().mkpath(root + QLatin1String("/tmp"));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        bool claimed = false;
        for (int i = 0; i < 64 && !claimed; ++i) {
            const QString cand = root + QLatin1String("/tmp/t") + QString::number(now + i, 36);
            claimed = QDir().mkdir(cand);
            if (claimed) { tmpDir = cand; ::chmod(cand.toUtf8().constData(), 0755); }
        }
        if (!claimed) return fail("E_IO: cannot create staging dir");
    }

    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].isFile) continue;
        const QString target = tmpDir + QLatin1String("/") + entries[i].path;
        const QString parent = QFileInfo(target).absolutePath();
        QDir().mkpath(parent);
        ::chmod(parent.toUtf8().constData(), 0755);
        if (!writeAll(target, entries[i].data)) {
            removeDirRecursive(tmpDir);
            return fail("E_IO: write failed");
        }
        ::chmod(target.toUtf8().constData(), 0644);
    }
    ::chmod(QString(tmpDir + QLatin1String("/") + exec).toUtf8().constData(), 0755);

    if (force && QDir(finalDir).exists()) {
        if (!removeDirRecursive(finalDir)) {
            removeDirRecursive(tmpDir);
            return fail("E_IO: cannot replace existing version dir");
        }
    }
    if (!QDir().rename(tmpDir, finalDir)) {
        removeDirRecursive(tmpDir);
        return fail("E_IO: cannot publish version dir");
    }

    QJsonObject app;
    app.insert(QLatin1String("schema"), 1);
    app.insert(QLatin1String("id"), id);
    app.insert(QLatin1String("name"), name);
    app.insert(QLatin1String("version"), version);
    app.insert(QLatin1String("category"), category);
    app.insert(QLatin1String("kind"), QLatin1String("process"));
    if (!description.isEmpty())
        app.insert(QLatin1String("description"), description);
    app.insert(QLatin1String("dir"), finalDir);
    app.insert(QLatin1String("exec"), finalDir + QLatin1String("/") + exec);
    QByteArray unusedIcon;
    if (findEntry(entries, QLatin1String("res/icon.png"), unusedIcon))
        app.insert(QLatin1String("icon"), finalDir + QLatin1String("/res/icon.png"));
    app.insert(QLatin1String("autostart"), false);

    for (int i = arr.size() - 1; i >= 0; --i) {
        if (arr.at(i).toObject().value(QLatin1String("id")).toString() == id)
            arr.removeAt(i);
    }
    arr.append(app);
    QJsonObject rootObj;
    rootObj.insert(QLatin1String("schema"), 1);
    rootObj.insert(QLatin1String("apps"), arr);
    if (!atomicWriteJson(jsonPath, rootObj))
        return fail("E_IO: cannot commit apps.json");

    const bool pruned = pruneOldVersions(appsDir, version);
    std::printf("OK %s %s\n", id.toUtf8().constData(), version.toUtf8().constData());
    std::fflush(stdout);
    if (!pruned)
        std::fprintf(stderr, "WARN: old version cleanup incomplete for %s\n",
                     id.toUtf8().constData());
    return 0;
}