// hk-install — .hkp (schema 1) package installer & uninstaller for AE5i / HaruKaze.
// Supports:
//   hk-install [--force] <pkg.hkp>
//   hk-install --uninstall <app-id>
// Reads a gzipped tar (zlib gz*, no QtNetwork), validates schema 1, SHA-256,
// ELF32 ARM EABI5 + interpreter, then atomically publishes apps/<id>/<version>
// and atomically replaces apps.json via rename(2).
#include <QtCore/qstring.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qdir.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonarray.h>
#include <QtCore/qcryptographichash.h>
#include <QtCore/qdatetime.h>
#include <zlib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sys/stat.h>
#include <vector>

namespace {
const char *kRootDefault = "/media/flash/userdata/harukaze";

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
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (i == 0 && !alnum) return false;
        if (!alnum && c != '-') return false;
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

bool atomicWriteJson(const QString &targetPath, const QJsonObject &rootObj)
{
    const QString rootDir = QString::fromUtf8(rootDirPath());
    QDir().mkpath(rootDir + QLatin1String("/tmp"));
    const QString tmpFile = rootDir + QLatin1String("/tmp/apps.json.")
                          + QString::number(int(::getpid()));
    const QByteArray bytes = QJsonDocument(rootObj).toJson(QJsonDocument::Indented);
    if (!writeAll(tmpFile, bytes)) return false;
    if (::rename(tmpFile.toUtf8().constData(), targetPath.toUtf8().constData()) != 0) {
        QFile::remove(tmpFile);
        return false;
    }
    return true;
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

int doUninstall(const QString &id)
{
    if (!isValidAppId(id))
        return fail("E_SCHEMA: invalid app id", 2);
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

} // namespace

int main(int argc, char **argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--uninstall") == 0) {
        return doUninstall(QString::fromUtf8(argv[2]));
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
                             "       hk-install --uninstall <app-id>\n");
        return 2;
    }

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
    if (!isValidAppId(id) || !parseSemVer(version, verNums) ||
        name.isEmpty() || name.size() > 24 || description.size() > 120 ||
        !exec.startsWith(QLatin1String("bin/")) ||
        kind != QLatin1String("process") ||
        (category != QLatin1String("connect") && category != QLatin1String("device") &&
         category != QLatin1String("tools") && category != QLatin1String("system")))
        return fail("E_SCHEMA: missing or invalid field");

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
        if (p == exec) execListed = true;
    }
    if (!execListed) return fail("E_SCHEMA: exec not listed in files[]");

    QByteArray elf;
    if (!findEntry(entries, exec, elf)) return fail("E_ELF: exec missing");
    if (!isElf32Arm(elf) || !hasInterpreter(elf))
        return fail("E_ELF: wrong machine or interpreter");

    const QString root = QString::fromUtf8(rootDirPath());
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

    // AE5i userdata is yaffs2: keep staging directory basename <= 15 chars.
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

    std::printf("OK %s %s\n", id.toUtf8().constData(), version.toUtf8().constData());
    return 0;
}
