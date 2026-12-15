// HaruKaze v0.8.0 — Out-of-process UI & lifecycle host (`hk-install --shell`).
// Runs detached from Launcher at nice +5, renders 1024x456 into /tmp/hk-shell.fb
// with DirtyShm incremental updates, manages apps/inbox/ZeeLink/SFX, and updates
// /tmp/hk-bridge.shm lock-free for the ultra-thin Launcher bridge.
#include "hk_shell_entry.h"
#include "hk_bridge_shm.h"
#include "brand_icon.h"
#include "app_card_theme.h"

#include <QtCore/qbytearray.h>
#include <QtCore/qcoreapplication.h>
#include <QtGui/qguiapplication.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qdir.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qjsonarray.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qmap.h>
#include <QtCore/qsocketnotifier.h>
#include <QtCore/qstring.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qvector.h>
#include <QtGui/qcolor.h>
#include <QtGui/qfont.h>
#include <QtGui/qfontmetrics.h>
#include <QtGui/qimage.h>
#include <QtGui/qpainter.h>
#include <QtGui/qpainterpath.h>
#include <QtGui/qpen.h>

#include <zlib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const char *kRuntimeVersion = "0.8.1";
constexpr int kExitZeeLinkNoFrame = -1000;

static const char *kAppAudioPlayer = "/usr/local/bin/audioplayer";
static const char *kAppAudioTrack  = "FILE_AUDIO_Track";
static quint32 hkSfxLastSeq = 0;
static char hkSfxLastId[64] = "";

struct HkSfxShm {
    quint32 magic, seq, event, reserved;
};
static const quint32 kHkSfxMagic = 0x46534b48u; // 'HKSF'

static const quint32 kFbMagic     = 0x42464b48u; // 'HKFB'
static const quint32 kFbVideoFlag = 0x80000000u;
static const quint32 kDirtyMagic  = 0x52444b48u; // 'HKDR'

enum { kDirtyMaxRects = 32 };
struct DirtyRec { quint16 x, y, w, h; };
struct DirtyShm {
    quint32 magic, frame, flags, count;
    DirtyRec r[kDirtyMaxRects];
};

constexpr int kZeeLinkStopGraceMs = 2000;

const char *kRuntimeId      = "harukaze-runtime";
const char *kUserdataRoot   = "/media/flash/userdata";
const char *kHaruKazeRoot   = "/media/flash/userdata/harukaze";
const char *kAppsJson       = "/media/flash/userdata/harukaze/apps.json";
const char *kInboxDir       = "/media/flash/userdata/harukaze/inbox";
const char *kRuntimeVerFile = "/media/flash/userdata/harukaze/runtime.version";
const char *kRebootFlagPath = "/tmp/hk-reboot.flag";
const char *kLog            = "/media/flash/userdata/harukaze/launch.log";
const char *kLogPrev        = "/media/flash/userdata/harukaze/launch.log.1";
const char *kInstallerUser  = "/media/flash/userdata/harukaze/bin/hk-install";
const char *kInstallerApp   = "/application/harukaze/bin/hk-install";

enum {
    kScreenW = 1024,
    kSafeH   = 456,   // Safe viewport height (y = 94..550 in Launcher)
    kRailW   = 216,
    kListEnd = 616,
    kCardX   = 624,
    kCardW   = 388,
    kMaxVisibleRows = 7,
    kHkdPort = 10088,
    kIdleTickMs = 250,
    kHiddenTickMs = 500, // hidden & idle: memory-only heartbeat, no disk polling
    kActiveTickMs = 100,
    kMaxLogBytes = 128 * 1024
};

enum FocusZone {
    ZoneCategory = 0,
    ZoneList = 1,
    ZoneManage = 2
};

enum ManageActionKind {
    ActLaunch = 0,
    ActStop = 1,
    ActInstallPkg = 2,
    ActReinstallApp = 3,
    ActUninstallApp = 4,
    ActDeletePkg = 5,
    ActCancel = 6
};

struct ManageOption {
    ManageActionKind kind;
    QString label;
    bool destructive;
    ManageOption() : kind(ActCancel), destructive(false) {}
    ManageOption(ManageActionKind k, const QString &l, bool d = false)
        : kind(k), label(l), destructive(d) {}
};

struct AppItem {
    QString id, name, version, category, description, execPath, appDir, iconPath;
    QImage iconImg;
    AppCardTheme::Asset cardTheme;
    bool running, launched, exitedOk, framePublished;
    pid_t pid;
    int exitStatus;
    AppItem() : running(false), launched(false), exitedOk(false), framePublished(false), pid(-1), exitStatus(0) {}
};

struct InboxPkg {
    QString fileName, filePath;
    QString id, name, version, category, kind, description;
    QImage iconImg;
    AppCardTheme::Asset cardTheme;
    bool valid, parsed;
    InboxPkg() : valid(false), parsed(false) {}
};

static volatile sig_atomic_t g_sigTerm = 0;
static volatile sig_atomic_t g_sigUsr1 = 0;
static volatile sig_atomic_t g_sigUsr2 = 0;
static volatile sig_atomic_t g_sigHup  = 0;
static int g_sigPipe[2] = { -1, -1 };

static void sigHandler(int sig)
{
    if (sig == SIGTERM || sig == SIGINT) g_sigTerm = 1;
    else if (sig == SIGUSR1) g_sigUsr1 = 1;
    else if (sig == SIGUSR2) g_sigUsr2 = 1;
    else if (sig == SIGHUP)  g_sigHup  = 1;
    if (g_sigPipe[1] >= 0) {
        const int savedErrno = errno;
        const char b = 1;
        ssize_t w = ::write(g_sigPipe[1], &b, 1); // wake the Qt event loop immediately
        (void)w;
        errno = savedErrno;
    }
}

QFont makePxFont(const QString &family, int px)
{
    QFont f(family);
    f.setPixelSize(px);
    return f;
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

enum InboxRel {
    RelInvalid = 0,
    RelFresh,
    RelUpgrade,
    RelSame,
    RelDowngrade
};

void logLine(const QString &s)
{
    const QByteArray b = s.toUtf8();
    std::fprintf(stderr, "%s\n", b.constData());
    std::fflush(stderr);
    struct stat st;
    if (::stat(kLog, &st) == 0 && st.st_size > kMaxLogBytes) {
        ::rename(kLog, kLogPrev);
    }
    QFile f(QString::fromLatin1(kLog));
    if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        f.write(b);
        f.write("\n", 1);
    }
}

int readSfxEvent(const char *path, quint32 *seq)
{
    const int fd = ::open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    HkSfxShm s;
    const ssize_t got = ::read(fd, &s, sizeof s);
    ::close(fd);
    if (got != (ssize_t)sizeof s || s.magic != kHkSfxMagic || s.seq == 0) return 0;
    *seq = s.seq;
    return (int)s.event;
}

void playAppSfx(const QString &appDir, int event)
{
    const char *rel = nullptr;
    if (event == 1) rel = "/res/sounds/button-press.mp3";
    else if (event == 2) rel = "/res/sounds/hit.mp3";
    if (!rel || appDir.isEmpty()) return;

    const QString filePath = appDir + QString::fromLatin1(rel);
    const QByteArray path = filePath.toLocal8Bit();
    struct stat st;
    if (::stat(path.constData(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 64) return;

    const pid_t first = ::fork();
    if (first < 0) return;
    if (first == 0) {
        ::setsid();
        const pid_t second = ::fork();
        if (second == 0) {
            hk_close_fds_from(3);
            ::setenv("LD_LIBRARY_PATH",
                     "/usr/local/lib:/usr/local/qt/lib:/lib:/usr/lib:/application/lib", 1);
            ::execl(kAppAudioPlayer, "audioplayer", kAppAudioTrack,
                    path.constData(), (char *)0);
            ::_exit(127);
        }
        ::_exit(0);
    }
    int childStatus = 0;
    ::waitpid(first, &childStatus, 0);
}

bool usesZeeLinkIpc(const QString &appId)
{
    return appId == QLatin1String("zeelink-widget") || appId == QLatin1String("ZeeLink");
}

QString appIpcId(const QString &appId)
{
    return usesZeeLinkIpc(appId) ? QString::fromLatin1("zeelink-widget") : appId;
}

bool ensureZeeLinkReceiverAlias(const QString &execPath)
{
    const QFileInfo exe(execPath);
    if (exe.fileName() == QLatin1String("zeelink-widget")) return false;

    const QString binDir = exe.absolutePath();
    const QString alias = binDir + QLatin1String("/zeelink-widget");
    const QByteArray aliasUtf8 = alias.toUtf8();
    const QByteArray target = exe.absoluteFilePath().toUtf8();

    const auto resolvable = [&alias]() -> bool {
        char resolved[4096];
        if (!::realpath(alias.toUtf8().constData(), resolved)) return false;
        struct stat st;
        if (::stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) return false;
        return ::access(resolved, X_OK) == 0;
    };

    if (!resolvable()) {
        struct stat st;
        if (::lstat(aliasUtf8.constData(), &st) == 0)
            ::unlink(aliasUtf8.constData());
        const QByteArray rel = exe.fileName().toUtf8();
        if (::symlink(rel.constData(), aliasUtf8.constData()) != 0) {
            if (::link(target.constData(), aliasUtf8.constData()) != 0) {
                if (QFile::copy(exe.absoluteFilePath(), alias)) {
                    ::chmod(aliasUtf8.constData(), 0755);
                }
            }
        }
        if (!resolvable()) return false;
    }
    return true;
}

QString zeeLinkStateDir()
{
    return QString::fromLatin1("/media/flash/userdata/harukaze/zeelink-widget");
}

void restrictZeeLinkConfigPermissions()
{
    const QByteArray path = (zeeLinkStateDir() + QLatin1String("/receiver.conf")).toUtf8();
    const int fd = ::open(path.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_uid == ::geteuid() && (st.st_mode & 0077) != 0) {
        (void)::fchmod(fd, st.st_mode & 0700);
    }
    ::close(fd);
}

int openZeeLinkRunLog()
{
    const QString state = zeeLinkStateDir();
    ::mkdir(state.toUtf8().constData(), 0700);
    const QString path = state + QLatin1String("/zeelink-run.log");
    const QByteArray p = path.toUtf8();
    struct stat st;
    if (::stat(p.constData(), &st) == 0 && st.st_size > 256 * 1024) {
        const QByteArray prev = (path + QLatin1String(".1")).toUtf8();
        ::unlink(prev.constData());
        ::rename(p.constData(), prev.constData());
    }
    const int fd = ::open(p.constData(),
                          O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (fd <= STDERR_FILENO) {
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return moved;
    }
    return fd;
}

void cleanupAppIpc(const QString &appId)
{
    if (appId.isEmpty()) return;
    const QString ipcId = appIpcId(appId);
    const char *exts[] = { "fb", "key", "rawkey", "fps60", "dirty", "sfx" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
        const QByteArray p = QString::fromLatin1("/tmp/hk-%1.%2").arg(ipcId, QLatin1String(exts[i])).toLatin1();
        ::unlink(p.constData());
    }
}

QString readTrimmedSmallFile(const char *path)
{
    QFile f(QString::fromLatin1(path));
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.read(64)).trimmed();
}

QString queryPendingRebootVersion()
{
    const QString flagVer = readTrimmedSmallFile(kRebootFlagPath);
    if (!flagVer.isEmpty()) {
        if (flagVer == QLatin1String(kRuntimeVersion)) {
            ::unlink(kRebootFlagPath);
            return QString();
        }
        return flagVer;
    }
    const QString diskVer = readTrimmedSmallFile(kRuntimeVerFile);
    if (!diskVer.isEmpty() && diskVer != QLatin1String(kRuntimeVersion)) {
        return diskVer;
    }
    return QString();
}

QString categoryDisplayName(const QString &id)
{
    if (id == QLatin1String("connect")) return QString::fromUtf8("连接");
    if (id == QLatin1String("device"))  return QString::fromUtf8("外设");
    if (id == QLatin1String("tools"))   return QString::fromUtf8("工具");
    if (id == QLatin1String("system"))  return QString::fromUtf8("系统");
    if (id == QLatin1String("inbox"))   return QString::fromUtf8("应用安装");
    return id;
}

void queryUserdataDisk(quint64 &totalBytes, quint64 &usedBytes, quint64 &availBytes)
{
    totalBytes = 0;
    usedBytes = 0;
    availBytes = 0;
    struct statvfs st;
    if (::statvfs(kHaruKazeRoot, &st) != 0 && ::statvfs(kUserdataRoot, &st) != 0) return;
    const quint64 bsize = st.f_frsize ? static_cast<quint64>(st.f_frsize)
                                      : static_cast<quint64>(st.f_bsize);
    totalBytes = static_cast<quint64>(st.f_blocks) * bsize;
    availBytes = static_cast<quint64>(st.f_bavail) * bsize;
    const quint64 freeAll = static_cast<quint64>(st.f_bfree) * bsize;
    usedBytes = (totalBytes >= freeAll) ? (totalBytes - freeAll) : 0;
}

void queryWifiDirectEndpoint(QString &ipOut, QString &ifaceOut)
{
    ipOut = QString::fromLatin1("192.168.0.1");
    ifaceOut.clear();
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    const char *kIfaces[] = { "p2p-wlan0-0", "p2p-wlan0-1", "p2p0", "wlan0" };
    for (size_t i = 0; i < sizeof(kIfaces) / sizeof(kIfaces[0]); ++i) {
        struct ifreq ifr;
        std::memset(&ifr, 0, sizeof(ifr));
        std::strncpy(ifr.ifr_name, kIfaces[i], IFNAMSIZ - 1);
        if (::ioctl(fd, SIOCGIFFLAGS, &ifr) != 0) continue;
        if ((ifr.ifr_flags & IFF_UP) == 0) continue;
        std::memset(&ifr, 0, sizeof(ifr));
        std::strncpy(ifr.ifr_name, kIfaces[i], IFNAMSIZ - 1);
        ifr.ifr_addr.sa_family = AF_INET;
        if (::ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            const struct sockaddr_in *sin = reinterpret_cast<const struct sockaddr_in *>(&ifr.ifr_addr);
            char buf[INET_ADDRSTRLEN] = {0};
            if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != 0 && buf[0] != '\0' &&
                std::strcmp(buf, "0.0.0.0") != 0) {
                ipOut = QString::fromLatin1(buf);
                ifaceOut = QString::fromLatin1(kIfaces[i]);
                break;
            }
        }
    }
    ::close(fd);
}

QString formatMb(quint64 bytes)
{
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    return QString::number(mb, 'f', 1);
}

qint64 computeWatchSignature()
{
    qint64 sig = 0;
    const QFileInfo afi(QString::fromLatin1(kAppsJson));
    if (afi.exists()) sig ^= (afi.lastModified().toMSecsSinceEpoch() * 131) ^ afi.size();
    const QFileInfo rfi(QString::fromLatin1(kRuntimeVerFile));
    if (rfi.exists()) sig ^= (rfi.lastModified().toMSecsSinceEpoch() * 257) ^ rfi.size();
    QDir dir(QString::fromLatin1(kInboxDir));
    if (dir.exists()) {
        QStringList filters;
        filters << QString::fromLatin1("*.hkp");
        const QFileInfoList list = dir.entryInfoList(filters, QDir::Files, QDir::Name);
        sig ^= (static_cast<qint64>(list.size()) << 40);
        for (int i = 0; i < list.size(); ++i) {
            sig = (sig * 33) ^ list.at(i).size() ^ list.at(i).lastModified().toMSecsSinceEpoch();
        }
    }
    return sig;
}

bool readOctalTar(const char *p, int n, qint64 &out)
{
    int len = 0;
    while (len < n && p[len] != '\0') ++len;
    const QByteArray s = QByteArray(p, len).trimmed();
    if (s.isEmpty()) { out = 0; return true; }
    bool ok = false;
    out = s.toLongLong(&ok, 8);
    return ok;
}

QMap<QString, QByteArray> readPreviewAssets(const QString &path, const QMap<QString, int> &wanted)
{
    QMap<QString, QByteArray> found;
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || info.size() > 8 * 1024 * 1024) return found;
    gzFile gz = gzopen(path.toUtf8().constData(), "rb");
    if (!gz) return found;
    char block[512];
    const qint64 maxArchive = 33 * 1024 * 1024;
    for (int i = 0; i < 128 && found.size() < wanted.size() && gzread(gz, block, 512) == 512; ++i) {
        if (block[0] == 0) break;
        int nameLen = 0;
        while (nameLen < 100 && block[nameLen] != '\0') ++nameLen;
        const QString name = QString::fromUtf8(block, nameLen);
        qint64 size;
        const qint64 offset = gztell(gz);
        if (!readOctalTar(block + 124, 12, size) || size < 0 || offset < 0 ||
            size > maxArchive - offset)
            break;
        const qint64 next = offset + ((size + 511) / 512) * 512;
        if (next > maxArchive) break;
        const int limit = wanted.value(name, 0);
        if ((block[156] == '0' || block[156] == '\0') && limit && size > 0 && size <= limit) {
            QByteArray data(static_cast<int>(size), Qt::Uninitialized);
            if (gzread(gz, data.data(), static_cast<unsigned>(size)) != size) break;
            found.insert(name, data);
        }
        if (gzseek(gz, static_cast<z_off_t>(next), SEEK_SET) < 0) break;
    }
    gzclose(gz);
    return found;
}

void inspectPackageArchive(InboxPkg &pkg)
{
    if (pkg.parsed) return;
    pkg.parsed = true;
    pkg.name = pkg.fileName;
    const QString manifestPath = QLatin1String("manifest.json");
    const QString iconPath = QLatin1String("res/icon.png");
    QMap<QString, int> wanted;
    wanted.insert(manifestPath, 512 * 1024);
    wanted.insert(iconPath, 2 * 1024 * 1024);
    const QMap<QString, QByteArray> assets = readPreviewAssets(pkg.filePath, wanted);
    const QJsonDocument doc = QJsonDocument::fromJson(assets.value(manifestPath));
    if (doc.isObject()) {
        const QJsonObject mo = doc.object();
        pkg.id = mo.value(QLatin1String("id")).toString();
        const QString name = mo.value(QLatin1String("name")).toString().trimmed();
        if (!name.isEmpty()) pkg.name = name;
        pkg.version = mo.value(QLatin1String("version")).toString();
        pkg.category = mo.value(QLatin1String("category")).toString();
        pkg.kind = mo.value(QLatin1String("kind")).toString();
        pkg.description = mo.value(QLatin1String("description")).toString().trimmed();
        const bool kindOk = pkg.kind.isEmpty() || pkg.kind == QLatin1String("process") ||
                            (pkg.kind == QLatin1String("runtime") && pkg.id == QLatin1String(kRuntimeId));
        pkg.valid = !pkg.id.isEmpty() && !pkg.version.isEmpty() && kindOk;
        if (pkg.valid) pkg.cardTheme = AppCardTheme::fromManifest(mo);
    }
    if (assets.contains(iconPath)) pkg.iconImg.loadFromData(assets.value(iconPath));
}

QString deriveAppDir(const QJsonObject &o, const QString &execPath)
{
    const QString explicitDir = o.value(QLatin1String("dir")).toString();
    if (!explicitDir.isEmpty()) return explicitDir;
    const int binPos = execPath.lastIndexOf(QLatin1String("/bin/"));
    if (binPos > 0) return execPath.left(binPos);
    return QFileInfo(execPath).absolutePath();
}

void enrichFromManifest(AppItem &a, const QString &appDir)
{
    if (appDir.isEmpty()) return;
    QFile mf(appDir + QLatin1String("/manifest.json"));
    if (mf.open(QIODevice::ReadOnly) && mf.size() <= 512 * 1024) {
        const QJsonDocument doc = QJsonDocument::fromJson(mf.read(512 * 1024 + 1));
        if (doc.isObject()) {
            const QJsonObject mo = doc.object();
            if (a.version.isEmpty())
                a.version = mo.value(QLatin1String("version")).toString();
            if (a.description.isEmpty())
                a.description = mo.value(QLatin1String("description")).toString();
            if (a.iconPath.isEmpty()) {
                const QString relIcon = mo.value(QLatin1String("icon")).toString();
                if (!relIcon.isEmpty()) a.iconPath = appDir + QLatin1String("/") + relIcon;
            }
            a.cardTheme = AppCardTheme::fromManifest(mo);
        }
    }
    if (a.iconPath.isEmpty())
        a.iconPath = appDir + QLatin1String("/res/icon.png");
    if (QFile::exists(a.iconPath))
        a.iconImg.load(a.iconPath);
}

QString resolveInstallerBinary()
{
    if (QFile::exists(QString::fromLatin1(kInstallerUser)))
        return QString::fromLatin1(kInstallerUser);
    return QString::fromLatin1(kInstallerApp);
}

class HkShellHost : public QObject
{
public:
    HkShellHost()
    {
        brandImg_.loadFromData(kBrandIcon32Png, sizeof(kBrandIcon32Png), "PNG");
        sleddingImg_.loadFromData(kBrandIcon128Png, sizeof(kBrandIcon128Png), "PNG");
    }

    ~HkShellHost() override
    {
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0) {
                terminateApp(apps_[i], false, true);
            }
        }
        cleanupShellIpc();
    }

    bool init()
    {
        if (!initBridgeShm()) return false;
        if (!initShellFb()) return false;
        if (!initShellKeyFifo()) return false;

        // Publish fast initial frame BEFORE heavy inbox gzip scanning so Launcher
        // never stalls on first entry.
        pendingRebootVer_ = queryPendingRebootVersion();
        loadManifest();
        scanInboxFilenamesOnly();
        rebuildCategoryRail();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();

        renderShellFrame(true);
        publishBridgeState();

        // Incrementally parse inbox .hkp tar archives in the background (1 package per 40 ms)
        if (!inbox_.isEmpty()) {
            inboxParseIdx_ = 0;
            if (inboxParseTimerId_) killTimer(inboxParseTimerId_);
            inboxParseTimerId_ = startTimer(30);
        }

        tickTimerId_ = startTimer(kIdleTickMs);
        logLine(QString::fromLatin1("[HK-SHELL] v%1 ready pid=%2 apps=%3 inbox=%4")
                .arg(QLatin1String(kRuntimeVersion)).arg(int(::getpid()))
                .arg(apps_.size()).arg(inbox_.size()));
        return true;
    }

    void enterHiddenIdlePublic() { enterHiddenIdle(); }

private:
    bool initBridgeShm()
    {
        const int fd = ::open(HK_BRIDGE_SHM_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return false;
        if (::ftruncate(fd, sizeof(HkBridgeShm)) != 0) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, sizeof(HkBridgeShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;

        bridgeShm_ = static_cast<HkBridgeShm *>(m);
        std::memset(bridgeShm_, 0, sizeof(HkBridgeShm));
        bridgeShm_->magic = HK_BRIDGE_MAGIC;
        bridgeShm_->version = HK_BRIDGE_VERSION;
        bridgeShm_->shell_pid = int32_t(::getpid());
        bridgeShm_->active_pid = int32_t(::getpid());
        bridgeShm_->heartbeat_ms = hk_monotonic_ms();
        std::snprintf(bridgeShm_->active_ipc_id, sizeof(bridgeShm_->active_ipc_id), "%s", HK_SHELL_IPC_ID);
        __sync_synchronize();

        QFile pf(QString::fromLatin1(HK_SHELL_PID_PATH));
        if (pf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            pf.write(QByteArray::number(int(::getpid())) + "\n");
        }
        return true;
    }

    bool initShellFb()
    {
        const size_t fbBytes = 16 + size_t(kScreenW) * size_t(kSafeH) * 4;
        const int fd = ::open("/tmp/hk-shell.fb", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return false;
        if (::ftruncate(fd, off_t(fbBytes)) != 0) { ::close(fd); return false; }
        void *m = ::mmap(nullptr, fbBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;

        fbMap_ = static_cast<uchar *>(m);
        fbMapSize_ = fbBytes;
        quint32 *hdr = reinterpret_cast<quint32 *>(fbMap_);
        hdr[0] = kFbMagic;
        hdr[1] = kScreenW;
        hdr[2] = kSafeH;
        hdr[3] = 0;

        const int dfd = ::open("/tmp/hk-shell.dirty", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (dfd >= 0) {
            if (::ftruncate(dfd, sizeof(DirtyShm)) == 0) {
                void *dm = ::mmap(nullptr, sizeof(DirtyShm), PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
                if (dm != MAP_FAILED) {
                    dirtyMap_ = static_cast<DirtyShm *>(dm);
                    std::memset(dirtyMap_, 0, sizeof(DirtyShm));
                    dirtyMap_->magic = kDirtyMagic;
                }
            }
            ::close(dfd);
        }
        return true;
    }

    bool initShellKeyFifo()
    {
        const char *fifoPath = "/tmp/hk-shell.key";
        struct stat st;
        if (::lstat(fifoPath, &st) == 0 && !S_ISFIFO(st.st_mode)) {
            ::unlink(fifoPath);
        }
        ::mkfifo(fifoPath, 0600);
        ::chmod(fifoPath, 0600);
        keyFifoFd_ = ::open(fifoPath, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (keyFifoFd_ < 0) return false;
        keyNotifier_ = new QSocketNotifier(keyFifoFd_, QSocketNotifier::Read, this);
        connect(keyNotifier_, &QSocketNotifier::activated, this, &HkShellHost::onKeyFifoReadable);
        if (g_sigPipe[0] >= 0) {
            sigNotifier_ = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, this);
            connect(sigNotifier_, &QSocketNotifier::activated, this, &HkShellHost::onSignalPipeReadable);
        }
        return true;
    }

    void cleanupShellIpc()
    {
        if (keyNotifier_) { delete keyNotifier_; keyNotifier_ = nullptr; }
        if (keyFifoFd_ >= 0) { ::close(keyFifoFd_); keyFifoFd_ = -1; }
        if (fbMap_) { ::munmap(fbMap_, fbMapSize_); fbMap_ = nullptr; }
        if (dirtyMap_) { ::munmap(dirtyMap_, sizeof(DirtyShm)); dirtyMap_ = nullptr; }
        if (bridgeShm_) {
            bridgeShm_->flags = 0;
            bridgeShm_->shell_pid = -1;
            __sync_synchronize();
            ::munmap(bridgeShm_, sizeof(HkBridgeShm));
            bridgeShm_ = nullptr;
        }
        ::unlink("/tmp/hk-shell.fb");
        ::unlink("/tmp/hk-shell.dirty");
        ::unlink("/tmp/hk-shell.key");
        ::unlink(HK_BRIDGE_SHM_PATH);
        ::unlink(HK_SHELL_PID_PATH);
    }

    int activeForegroundAppIndex() const
    {
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0) return i;
        }
        return -1;
    }

    void publishBridgeState()
    {
        if (!bridgeShm_) return;
        const int fgIdx = activeForegroundAppIndex();
        uint32_t mode = HK_INPUT_OPERATOR;
        uint32_t flags = HK_FLAG_SHELL_READY;
        uint32_t pollMs = kIdleTickMs;
        int32_t activePid = int32_t(::getpid());
        char targetId[64];
        std::snprintf(targetId, sizeof(targetId), "%s", HK_SHELL_IPC_ID);

        if (fgIdx >= 0) {
            const AppItem &app = apps_[fgIdx];
            const QString ipcId = appIpcId(app.id);
            const QByteArray idUtf8 = ipcId.toLatin1();
            std::snprintf(targetId, sizeof(targetId), "%s", idUtf8.constData());
            activePid = int32_t(app.pid);
            pollMs = kActiveTickMs;

            flags |= HK_FLAG_NO_LONGBACK_EXIT;
            if (usesZeeLinkIpc(app.id)) {
                mode = HK_INPUT_ZEELINK;
                flags |= HK_FLAG_VIDEO_APERTURE;
            } else {
                if (QFile::exists(QString::fromLatin1("/tmp/hk-%1.rawkey").arg(ipcId))) {
                    mode = HK_INPUT_RAWKEY;
                    pollMs = QFile::exists(QString::fromLatin1("/tmp/hk-%1.fps60").arg(ipcId)) ? 16 : 33;
                }
                // Non-video child apps are opaque 1024x456: zero-copy blit unless the app
                // opts into alpha with /tmp/hk-<id>.alpha.
                if (!QFile::exists(QString::fromLatin1("/tmp/hk-%1.alpha").arg(ipcId)))
                    flags |= HK_FLAG_OPAQUE_FAST_BLIT;
            }
        } else {
            // Shell menu surface is always opaque 1024x456 RGB32
            flags |= HK_FLAG_OPAQUE_FAST_BLIT;
            if (zone_ == ZoneCategory) flags |= HK_FLAG_AT_ROOT;
        }

        const uint32_t nextSeq = (bridgeShm_->state_seq + 1u) | 1u;
        bridgeShm_->state_seq = nextSeq;
        __sync_synchronize();

        bridgeShm_->shell_pid = int32_t(::getpid());
        bridgeShm_->active_pid = activePid;
        bridgeShm_->input_mode = mode;
        bridgeShm_->flags = flags;
        bridgeShm_->poll_interval_ms = pollMs;
        std::memcpy(bridgeShm_->active_ipc_id, targetId, sizeof(targetId));
        bridgeShm_->heartbeat_ms = hk_monotonic_ms();

        __sync_synchronize();
        bridgeShm_->state_seq = nextSeq + 1u;
    }

    void parseNextInboxStep()
    {
        if (inboxParseIdx_ < 0 || inboxParseIdx_ >= inbox_.size()) {
            if (inboxParseTimerId_) {
                killTimer(inboxParseTimerId_);
                inboxParseTimerId_ = 0;
            }
            return;
        }
        inspectPackageArchive(inbox_[inboxParseIdx_]);
        ++inboxParseIdx_;
        if (catIds_.value(cat_) == QLatin1String("inbox") && activeForegroundAppIndex() < 0) {
            renderShellFrame(false);
        }
        if (inboxParseIdx_ < inbox_.size()) {
            if (inboxParseTimerId_) killTimer(inboxParseTimerId_);
            inboxParseTimerId_ = startTimer(35);
        } else {
            if (inboxParseTimerId_) killTimer(inboxParseTimerId_);
            inboxParseTimerId_ = 0;
        }
    }

    // Hidden & idle: keep the process (and its warm caches) but drop to a
    // 500 ms memory-only heartbeat so Launcher's isShellHealthy() stays true
    // (stale threshold 2500 ms) while statvfs / hkd.state / watch-signature
    // disk polling is skipped entirely.
    void enterHiddenIdle()
    {
        if (hiddenIdle_) return;
        // Re-entry must start at the category root (the old process exited on hide).
        // Re-render once only if the visible state differs, so the retained tail frame
        // is always the root view and wake can reuse it without a repaint.
        if (zone_ != ZoneCategory || !notice_.isEmpty()) {
            zone_ = ZoneCategory;
            manageActions_.clear();
            notice_.clear();
            renderShellFrame(true);
        }
        hiddenIdle_ = true;
        if (tickTimerId_) killTimer(tickTimerId_);
        tickTimerId_ = startTimer(kHiddenTickMs);
        logLine(QString::fromLatin1("[HK-SHELL] hidden & idle -> low-power heartbeat"));
        publishBridgeState();
    }

    void wakeFromHidden()
    {
        if (!hiddenIdle_) return;
        hiddenIdle_ = false;
        if (tickTimerId_) killTimer(tickTimerId_);
        tickTimerId_ = startTimer(kIdleTickMs);
        bgAccumMs_ = 0;
        publishBridgeState(); // refresh heartbeat_ms immediately
        // Reuse the retained tail frame when nothing changed on disk and we are at the root.
        const bool reuse = (zone_ == ZoneCategory) && (computeWatchSignature() == watchSig_);
        if (!reuse) {
            watchSig_ = -1; // next full tick reloads state
            renderShellFrame(true);
        }
        publishBridgeState();
    }

    void onSignalPipeReadable()
    {
        char buf[32];
        while (g_sigPipe[0] >= 0 && ::read(g_sigPipe[0], buf, sizeof(buf)) > 0) {}
        processPendingSignals();
    }

    // Returns true when the event was fully handled (caller must not continue its tick).
    bool processPendingSignals()
    {
        if (g_sigTerm) {
            QCoreApplication::quit();
            return true;
        }
        if (g_sigUsr2) {
            g_sigUsr2 = 0;
            for (int i = 0; i < apps_.size(); ++i) {
                if (apps_[i].running && apps_[i].pid > 0) {
                    terminateApp(apps_[i], false, false);
                }
            }
            zone_ = ZoneCategory;
            manageActions_.clear();
            notice_.clear();
            renderShellFrame(true);
            publishBridgeState();
            return true;
        }
        if (g_sigHup) {
            g_sigHup = 0;
            // Launcher hid HaruKaze tab: keep the process and its last frame, drop to low power.
            if (activeForegroundAppIndex() < 0 && !installerRunning_) {
                enterHiddenIdle();
                return true;
            }
        }
        if (g_sigUsr1) {
            g_sigUsr1 = 0;
            if (hiddenIdle_) {
                wakeFromHidden();
                return true;
            }
            watchSig_ = -1; // Force immediate state reload
        }
        return false;
    }

    void onKeyFifoReadable()
    {
        wakeFromHidden();
        char buf[64];
        ssize_t n;
        bool needRender = false;
        while ((n = ::read(keyFifoFd_, buf, sizeof(buf))) > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                const char ch = buf[i];
                if (activeForegroundAppIndex() >= 0) continue;
                if (handleMenuKey(ch)) needRender = true;
            }
        }
        if (needRender) {
            renderShellFrame(false);
        }
        publishBridgeState();
    }

    bool handleMenuKey(char ch)
    {
        if (ch == 'B' || ch == '<') {
            if (zone_ == ZoneManage) {
                zone_ = ZoneList;
                manageActions_.clear();
                return true;
            }
            if (zone_ == ZoneList) {
                zone_ = ZoneCategory;
                notice_.clear();
                return true;
            }
            return false;
        }

        if (zone_ == ZoneManage) {
            handleManageKey(ch);
        } else if (zone_ == ZoneList) {
            handleListKey(ch);
        } else {
            handleCategoryKey(ch);
        }
        return true;
    }

    void timerEvent(QTimerEvent *event) override
    {
        const int tid = event->timerId();
        if (inboxParseTimerId_ && tid == inboxParseTimerId_) {
            parseNextInboxStep();
            return;
        }
        if (pendingKillTimerId_ && tid == pendingKillTimerId_) {
            const pid_t pid = pendingKillPid_;
            killTimer(pendingKillTimerId_);
            pendingKillTimerId_ = 0;
            pendingKillPid_ = -1;
            if (pid > 0 && ::kill(pid, 0) == 0) {
                ::kill(-pid, SIGKILL);
                ::kill(pid, SIGKILL);
            }
            return;
        }
        if (tid != tickTimerId_) return;

        if (processPendingSignals()) return;
        if (hiddenIdle_) {
            // Pure-memory heartbeat only (no statvfs / hkd.state / signature polling).
            publishBridgeState();
            return;
        }

        // Reap async hk-install subprocess if active
        if (installerRunning_ && installerPid_ > 0) {
            char buf[256];
            ssize_t r;
            while (installerPipeFd_ >= 0 && (r = ::read(installerPipeFd_, buf, sizeof(buf))) > 0) {
                if (installerOut_.size() < 2048) installerOut_.append(buf, int(r));
            }
            int st = 0;
            const pid_t wr = ::waitpid(installerPid_, &st, WNOHANG);
            if (wr == installerPid_ || (wr < 0 && errno == ECHILD)) {
                if (installerPipeFd_ >= 0) { ::close(installerPipeFd_); installerPipeFd_ = -1; }
                const int rc = (wr == installerPid_ && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
                const QString out = QString::fromUtf8(installerOut_).trimmed();
                installerRunning_ = false;
                installerPid_ = -1;
                onInstallerFinished(rc, out);
            }
        }

        // Reap foreground apps asynchronously
        bool changed = false;
        for (int i = 0; i < apps_.size(); ++i) {
            if (!apps_[i].running || apps_[i].pid <= 0) continue;
            int st = 0;
            const pid_t r = ::waitpid(apps_[i].pid, &st, WNOHANG);
            const bool reaped = (r == apps_[i].pid);
            if (reaped || (r < 0 && errno == ECHILD)) {
                const bool zeeLink = usesZeeLinkIpc(apps_[i].id);
                const bool exitedZero = reaped && WIFEXITED(st) && WEXITSTATUS(st) == 0;
                const bool zeeLinkNoFrame = zeeLink && exitedZero &&
                                            !apps_[i].framePublished && !hasPublishedZeeLinkFrame();
                apps_[i].running = false;
                apps_[i].pid = -1;
                apps_[i].exitedOk = exitedZero && !zeeLinkNoFrame;
                apps_[i].exitStatus = zeeLinkNoFrame ? kExitZeeLinkNoFrame :
                    reaped && WIFEXITED(st) ? WEXITSTATUS(st) :
                    reaped && WIFSIGNALED(st) ? -WTERMSIG(st) : -1;
                cleanupAppIpc(apps_[i].id);
                logLine(QString::fromLatin1("[HK-SHELL] app exited %1 status=%2")
                        .arg(apps_[i].id).arg(apps_[i].exitStatus));
                changed = true;
            }
        }

        // Dino local game-event SFX & ZeeLink first-frame latch
        const int fgIdx = activeForegroundAppIndex();
        if (fgIdx >= 0) {
            if (usesZeeLinkIpc(apps_[fgIdx].id) && !apps_[fgIdx].framePublished &&
                hasPublishedZeeLinkFrame()) {
                apps_[fgIdx].framePublished = true;
            }
            const QByteArray sfxApp = appIpcId(apps_[fgIdx].id).toLocal8Bit();
            char sfxFile[160];
            std::snprintf(sfxFile, sizeof(sfxFile), "/tmp/hk-%s.sfx", sfxApp.constData());
            quint32 sfxSeq = 0;
            const int sfxEvent = readSfxEvent(sfxFile, &sfxSeq);
            if (sfxEvent > 0 &&
                (std::strncmp(hkSfxLastId, sfxApp.constData(), sizeof(hkSfxLastId)) != 0 ||
                 sfxSeq != hkSfxLastSeq)) {
                std::snprintf(hkSfxLastId, sizeof(hkSfxLastId), "%s", sfxApp.constData());
                hkSfxLastSeq = sfxSeq;
                playAppSfx(apps_[fgIdx].appDir, sfxEvent);
            }
        }

        // Background telemetry & hot-reload watch (every ~1s)
        // No NAND / inbox / state polling while a child app owns the screen.
        if (fgIdx < 0) bgAccumMs_ += kIdleTickMs;
        if (fgIdx < 0 && bgAccumMs_ >= 1000) {
            bgAccumMs_ = 0;
            ++telemetryTick_;

            QFile state(QString::fromLatin1(kHaruKazeRoot) + QLatin1String("/run/hkd.state"));
            QString status = QString::fromUtf8("HaruLink 未连接");
            bool receivingNow = false;
            if (state.open(QIODevice::ReadOnly)) {
                const QByteArray data = state.read(512);
                if (data.contains("\nphase=receiving\n")) {
                    receivingNow = true;
                    const int start = data.indexOf("\npct=");
                    const int end = data.indexOf('\n', start + 5);
                    bool ok = false;
                    const int pct = start >= 0 && end > start
                        ? data.mid(start + 5, end - start - 5).toInt(&ok) : 0;
                    if (ok && pct >= 0 && pct <= 100)
                        status = QString::fromUtf8("HaruLink 接收 %1%").arg(pct);
                } else if (data.contains("\nphase=connected\n")) {
                    status = QString::fromUtf8("HaruLink 已认证");
                }
            }
            if (!receivingNow && !pendingRebootVer_.isEmpty()) {
                status = QString::fromUtf8("待重启生效 v%1").arg(pendingRebootVer_);
            }
            if (linkStatus_ != status) {
                linkStatus_ = status;
                changed = true;
            }

            const qint64 sig = computeWatchSignature();
            if (sig != watchSig_) {
                watchSig_ = sig;
                pendingRebootVer_ = queryPendingRebootVersion();
                reloadAllFull();
                refreshTelemetry();
                noticeOk_ = true;
                notice_ = !pendingRebootVer_.isEmpty()
                    ? QString::fromUtf8("框架已更新至 v%1，请重启仪表生效").arg(pendingRebootVer_)
                    : QString::fromUtf8("应用列表与收件箱已同步更新");
                changed = true;
            } else if ((telemetryTick_ % 3 == 0) && catIds_.value(cat_) == QLatin1String("inbox")) {
                const quint64 prevAvail = diskAvail_;
                const QString prevIface = p2pIface_;
                const QString prevIp = p2pIp_;
                refreshTelemetry();
                if (diskAvail_ != prevAvail || p2pIface_ != prevIface || p2pIp_ != prevIp)
                    changed = true;
            }
        }

        if (changed && activeForegroundAppIndex() < 0) {
            renderShellFrame(true);
        }
        publishBridgeState();
    }

    bool hasPublishedZeeLinkFrame() const
    {
        const int fd = ::open("/tmp/hk-zeelink-widget.fb", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        quint32 header[4] = {0, 0, 0, 0};
        const ssize_t bytes = ::pread(fd, header, sizeof(header), 0);
        ::close(fd);
        return bytes == ssize_t(sizeof(header)) && header[0] == kFbMagic &&
               header[1] > 0 && header[1] <= kScreenW &&
               header[2] > 0 && header[2] <= kSafeH && header[3] != 0;
    }

    void renderShellFrame(bool fullDirty)
    {
        if (!fbMap_) return;
        QElapsedTimer renderTimer;
        renderTimer.start();
        // Paint into a private back buffer; the shared surface is only touched by the
        // single memcpy below (guarded by fb_write_seq) so Launcher never blits a
        // half-drawn / black-cleared frame.
        if (backBuf_.isNull() || backBuf_.width() != kScreenW || backBuf_.height() != kSafeH)
            backBuf_ = QImage(kScreenW, kSafeH, QImage::Format_RGB32);
        QPainter p(&backBuf_);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.fillRect(0, 0, kScreenW, kSafeH, QColor(0, 0, 0));

        const QString fontFamily = QString::fromUtf8("Alibaba PuHuiTi");
        // Pixel sizes: independent of the QPA screen DPI (offscreen vs directfb).
        const QFont titleFont = makePxFont(fontFamily, 22);
        const QFont midFont   = makePxFont(fontFamily, 17);
        const QFont smallFont = makePxFont(fontFamily, 14);
        const QFont bodyFont  = makePxFont(fontFamily, 13);
        const QFont hintFont  = makePxFont(fontFamily, 12);
        const QColor sakura(235, 128, 158);

        // 1. Left Rail (x = 0..216, y = 0..456 in viewport coordinates)
        p.setPen(QColor(72, 74, 82));
        p.drawLine(0, 0, kListEnd, 0);
        p.drawLine(0, kSafeH - 1, kListEnd, kSafeH - 1);
        p.drawLine(kRailW, 0, kRailW, kSafeH);

        p.drawImage(QRect(12, 8, 32, 32), brandImg_);
        p.setPen(Qt::white);
        p.setFont(midFont);
        p.drawText(QRect(52, 6, kRailW - 60, 36),
                   Qt::AlignLeft | Qt::AlignVCenter, QString::fromLatin1("HaruKaze"));
        p.setFont(hintFont);
        if (!pendingRebootVer_.isEmpty() && linkStatus_.startsWith(QString::fromUtf8("待重启"))) {
            p.setPen(QColor(255, 204, 77));
        } else {
            p.setPen(Qt::white);
        }
        p.drawText(QRect(12, 42, kRailW - 24, 24),
                   Qt::AlignLeft | Qt::AlignVCenter, linkStatus_);

        p.setFont(midFont);
        const QFontMetrics fmMid(midFont);
        const int firstCategory = qMax(0, cat_ - 5);
        for (int i = firstCategory; i < catIds_.size() && i < firstCategory + 6; ++i) {
            const int itemTop = 71 + (i - firstCategory) * 54;
            const QRect box(8, itemTop, kRailW - 16, 46);
            const QString cid = catIds_.at(i);
            const int cnt = itemCountForCat(cid);
            const bool isCur = (i == cat_);

            if (isCur && zone_ == ZoneCategory) {
                QPainterPath bp;
                bp.addRoundedRect(QRectF(box), 6.0, 6.0);
                p.fillPath(bp, QColor(255, 255, 255));
                p.fillRect(QRect(box.left(), box.top() + 8, 4, box.height() - 16), sakura);
                p.setPen(QColor(0, 0, 0));
            } else if (isCur) {
                QPainterPath bp;
                bp.addRoundedRect(QRectF(box), 6.0, 6.0);
                p.fillPath(bp, QColor(40, 42, 50));
                p.fillRect(QRect(box.left(), box.top() + 8, 4, box.height() - 16), sakura);
                p.setPen(QColor(255, 255, 255));
            } else {
                p.setPen(QColor(152, 154, 162));
            }

            p.setFont(midFont);
            const QString label = fmMid.elidedText(catNames_.at(i), Qt::ElideRight, box.width() - 56);
            p.drawText(QRect(box.left() + 14, box.top(), box.width() - 54, box.height()),
                       Qt::AlignLeft | Qt::AlignVCenter, label);

            p.setFont(smallFont);
            if (isCur && zone_ == ZoneCategory) p.setPen(QColor(90, 90, 96));
            else if (isCur) p.setPen(QColor(190, 192, 200));
            else p.setPen(QColor(105, 108, 116));
            p.drawText(QRect(box.right() - 40, box.top(), 30, box.height()),
                       Qt::AlignRight | Qt::AlignVCenter, QString::number(cnt));
        }

        // 2. Middle List (x = 216..616)
        const QString curCat = catIds_.value(cat_);
        const bool isInbox = (curCat == QLatin1String("inbox"));
        const int totalVis = itemCountForCat(curCat);
        const bool inboxOverviewMode = isInbox && (zone_ == ZoneCategory || inbox_.isEmpty());

        p.setFont(smallFont);
        p.setPen(QColor(148, 150, 158));
        p.drawText(QRect(kRailW + 22, 6, 36, 26), Qt::AlignLeft | Qt::AlignVCenter, QString::fromLatin1("#"));
        p.drawText(QRect(kRailW + 64, 6, 210, 26), Qt::AlignLeft | Qt::AlignVCenter,
                   isInbox ? QString::fromUtf8("安装包 (inbox)") : QString::fromUtf8("应用列表"));
        p.drawText(QRect(kListEnd - 124, 6, 112, 26), Qt::AlignRight | Qt::AlignVCenter,
                   (!inboxOverviewMode && totalVis > kMaxVisibleRows)
                       ? QString::fromLatin1("%1/%2").arg(row_ + 1).arg(totalVis)
                       : QString::fromUtf8("状态"));

        if (totalVis == 0) {
            p.setFont(midFont);
            p.setPen(QColor(138, 140, 148));
            p.drawText(QRect(kRailW + 24, 56, kListEnd - kRailW - 36, 44),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       isInbox ? QString::fromUtf8("（收件箱暂无 .hkp 安装包）")
                               : QString::fromUtf8("（该分类暂无已安装应用）"));
        } else {
            int firstRow = 0;
            if (!inboxOverviewMode && totalVis > kMaxVisibleRows) {
                firstRow = row_ - (kMaxVisibleRows / 2);
                if (firstRow < 0) firstRow = 0;
                if (firstRow > totalVis - kMaxVisibleRows) firstRow = totalVis - kMaxVisibleRows;
            }
            const int endRow = qMin(totalVis, firstRow + kMaxVisibleRows);

            QList<int> catAppIndices;
            if (!isInbox) {
                for (int i = 0; i < apps_.size(); ++i)
                    if (apps_[i].category == curCat) catAppIndices.append(i);
            }

            for (int visIdx = firstRow; visIdx < endRow; ++visIdx) {
                const int slot = visIdx - firstRow;
                const int rowTop = 38 + slot * 54;
                const QRect rowBox(kRailW + 12, rowTop, kListEnd - (kRailW + 12), 46);
                const bool sel = (!inboxOverviewMode) && (visIdx == row_);
                const bool activeFocus = sel && (zone_ == ZoneList || zone_ == ZoneManage);

                if (activeFocus) {
                    QPainterPath rp;
                    rp.addRoundedRect(QRectF(rowBox), 6.0, 6.0);
                    p.fillPath(rp, QColor(255, 255, 255));
                    p.fillRect(QRect(rowBox.left(), rowBox.top() + 8, 4, rowBox.height() - 16), sakura);
                    p.setPen(QColor(0, 0, 0));
                } else if (sel) {
                    QPainterPath rp;
                    rp.addRoundedRect(QRectF(rowBox), 6.0, 6.0);
                    p.fillPath(rp, QColor(32, 34, 42));
                    p.setPen(QColor(84, 88, 98));
                    p.drawPath(rp);
                    p.setPen(QColor(255, 255, 255));
                } else {
                    p.setPen(QColor(240, 240, 244));
                }

                QString rowName, stText;
                if (isInbox) {
                    const InboxPkg &pkg = inbox_.at(visIdx);
                    rowName = pkg.name;
                    stText = inboxStatusLabel(pkg);
                } else {
                    const AppItem &app = apps_.at(catAppIndices.at(visIdx));
                    rowName = app.name;
                    if (app.running) stText = QString::fromUtf8("运行中");
                    else if (app.launched) {
                        stText = (app.exitStatus == kExitZeeLinkNoFrame)
                            ? QString::fromUtf8("未进入画面")
                            : (app.exitedOk ? QString::fromUtf8("已完成")
                                            : QString::fromUtf8("异常(%1)").arg(app.exitStatus));
                    }
                }

                p.setFont(midFont);
                p.drawText(QRect(kRailW + 24, rowTop, 36, 46),
                           Qt::AlignLeft | Qt::AlignVCenter, QString::number(visIdx + 1));
                p.drawText(QRect(kRailW + 64, rowTop, 218, 46),
                           Qt::AlignLeft | Qt::AlignVCenter, fmMid.elidedText(rowName, Qt::ElideRight, 214));

                if (!stText.isEmpty()) {
                    p.setFont(smallFont);
                    if (!activeFocus) {
                        if (stText == QString::fromUtf8("降级版本") || stText == QString::fromUtf8("框架降级"))
                            p.setPen(QColor(255, 168, 76));
                        else if (stText == QString::fromUtf8("待重启") || stText == QString::fromUtf8("框架更新"))
                            p.setPen(QColor(255, 204, 77));
                        else
                            p.setPen(QColor(170, 174, 184));
                    }
                    p.drawText(QRect(kListEnd - 120, rowTop, 108, 46),
                               Qt::AlignRight | Qt::AlignVCenter, stText);
                }
            }
        }

        // 3. Right Detail / Overview / Manage Card (x = 624..1012)
        const QRect cardRect(kCardX, 0, kCardW, kSafeH);
        if (inboxOverviewMode && zone_ != ZoneManage) {
            paintInboxOverviewCard(p, cardRect, titleFont, bodyFont, hintFont);
        } else if (zone_ != ZoneManage && paintApplicationTheme(p, cardRect, isInbox, bodyFont)) {
            // Custom app card theme rendered
        } else {
            QPainterPath cardPath;
            cardPath.addRoundedRect(QRectF(cardRect), 10.0, 10.0);
            p.fillPath(cardPath, QColor(255, 255, 255));
            if (zone_ == ZoneManage) {
                paintManageCard(p, titleFont, midFont, bodyFont, hintFont, sakura);
            } else {
                paintDetailCard(p, isInbox, titleFont, bodyFont, hintFont, sakura);
            }
        }
        p.end();

        // Publish: odd write-seq -> single memcpy -> frame counter -> even write-seq
        const quint32 ws = bridgeShm_ ? bridgeShm_->fb_write_seq : 0u;
        if (bridgeShm_) {
            bridgeShm_->fb_write_seq = ws | 1u;
            __sync_synchronize();
        }
        std::memcpy(fbMap_ + 16, backBuf_.constBits(), size_t(kScreenW) * size_t(kSafeH) * 4);
        const quint32 nextFrame = ++fbFrame_;
        if (dirtyMap_) {
            dirtyMap_->frame = nextFrame;
            dirtyMap_->flags = fullDirty ? 1u : 0u;
            dirtyMap_->count = 1;
            dirtyMap_->r[0] = { 0, 0, kScreenW, kSafeH };
            __sync_synchronize();
        }
        quint32 *hdr = reinterpret_cast<quint32 *>(fbMap_);
        __sync_synchronize();
        hdr[3] = nextFrame;
        if (bridgeShm_) {
            __sync_synchronize();
            bridgeShm_->fb_write_seq = (ws | 1u) + 1u; // back to even
        }

        ++renderCount_;
        if (renderCount_ == 1 || (renderCount_ % 50u) == 0u) {
            logLine(QString::fromLatin1("[HK-SHELL] render #%1 %2 us")
                    .arg(renderCount_).arg(renderTimer.nsecsElapsed() / 1000));
        }
    }

    void paintInboxOverviewCard(QPainter &p, const QRect &cardRect,
                                const QFont &titleFont, const QFont &bodyFont, const QFont &hintFont)
    {
        QPainterPath cardPath;
        cardPath.addRoundedRect(QRectF(cardRect).adjusted(1.0, 1.0, -1.0, -1.0), 10.0, 10.0);
        p.fillPath(cardPath, QColor(0, 0, 0));
        p.setPen(QPen(QColor(255, 255, 255), 2.0));
        p.drawPath(cardPath);

        const QRect logoRect(kCardX + (kCardW - 112) / 2, 18, 112, 112);
        if (!sleddingImg_.isNull()) p.drawImage(logoRect, sleddingImg_);

        p.setFont(titleFont);
        p.setPen(QColor(255, 255, 255));
        p.drawText(QRect(kCardX + 16, 134, kCardW - 32, 34), Qt::AlignHCenter | Qt::AlignVCenter,
                   QString::fromUtf8("应用安装"));

        p.setFont(hintFont);
        p.setPen(QColor(186, 190, 200));
        p.drawText(QRect(kCardX + 16, 168, kCardW - 32, 22), Qt::AlignHCenter | Qt::AlignVCenter,
                   QString::fromUtf8("HaruKaze v%1 · 收件箱 %2 项")
                       .arg(QLatin1String(kRuntimeVersion)).arg(inbox_.size()));

        const QRect diskBox(kCardX + 20, 198, kCardW - 40, 76);
        QPainterPath diskPath;
        diskPath.addRoundedRect(QRectF(diskBox), 8.0, 8.0);
        p.fillPath(diskPath, QColor(18, 20, 26));
        p.setPen(QPen(QColor(96, 100, 112), 1.0));
        p.drawPath(diskPath);

        int pct = diskTotal_ > 0 ? int((diskUsed_ * 100ULL + diskTotal_ / 2ULL) / diskTotal_) : 0;
        p.setFont(bodyFont);
        p.setPen(QColor(255, 255, 255));
        p.drawText(QRect(diskBox.left() + 14, diskBox.top() + 8, 130, 22),
                   Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("磁盘空间"));

        p.setFont(hintFont);
        p.setPen(QColor(220, 224, 232));
        const QString usageRight = diskTotal_ > 0
            ? QString::fromUtf8("已用 %1 / %2 MB").arg(formatMb(diskUsed_), formatMb(diskTotal_))
            : QString::fromUtf8("userdata 未挂载");
        p.drawText(QRect(diskBox.left() + 120, diskBox.top() + 8, diskBox.width() - 134, 22),
                   Qt::AlignRight | Qt::AlignVCenter, usageRight);

        const QRect barTrack(diskBox.left() + 14, diskBox.top() + 36, diskBox.width() - 28, 8);
        QPainterPath trackPath;
        trackPath.addRoundedRect(QRectF(barTrack), 4.0, 4.0);
        p.fillPath(trackPath, QColor(52, 56, 68));
        if (diskTotal_ > 0 && diskUsed_ > 0) {
            int fillW = qBound(6, int((double(diskUsed_) / double(diskTotal_)) * barTrack.width()), barTrack.width());
            QPainterPath fillPath;
            fillPath.addRoundedRect(QRectF(barTrack.left(), barTrack.top(), fillW, barTrack.height()), 4.0, 4.0);
            p.fillPath(fillPath, pct >= 85 ? QColor(235, 76, 92) : QColor(255, 255, 255));
        }

        p.setFont(hintFont);
        p.setPen(QColor(174, 180, 192));
        p.drawText(QRect(diskBox.left() + 14, diskBox.top() + 48, diskBox.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   diskTotal_ > 0 ? QString::fromUtf8("可用 %1 MB（占用 %2%）").arg(formatMb(diskAvail_)).arg(pct)
                                  : QString::fromUtf8("等待文件系统就绪"));

        const QRect wifiBox(kCardX + 20, 284, kCardW - 40, 86);
        QPainterPath wifiPath;
        wifiPath.addRoundedRect(QRectF(wifiBox), 8.0, 8.0);
        p.fillPath(wifiPath, QColor(18, 20, 26));
        p.setPen(QPen(QColor(96, 100, 112), 1.0));
        p.drawPath(wifiPath);

        p.setFont(bodyFont);
        if (!p2pIface_.isEmpty()) {
            p.setPen(QColor(110, 236, 172));
            p.drawText(QRect(wifiBox.left() + 14, wifiBox.top() + 8, wifiBox.width() - 28, 22),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       QString::fromUtf8("Wi-Fi Direct 已就绪 (%1)").arg(p2pIface_));
        } else {
            p.setPen(QColor(255, 255, 255));
            p.drawText(QRect(wifiBox.left() + 14, wifiBox.top() + 8, wifiBox.width() - 28, 22),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       QString::fromUtf8("请连接至仪表 Wi-Fi Direct 设备"));
        }

        p.setFont(hintFont);
        p.setPen(QColor(214, 218, 228));
        p.drawText(QRect(wifiBox.left() + 14, wifiBox.top() + 34, wifiBox.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromUtf8("手机连上车机 P2P 后由 HaruLink 推送 .hkp"));
        p.setPen(QColor(170, 178, 192));
        p.drawText(QRect(wifiBox.left() + 14, wifiBox.top() + 56, wifiBox.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromUtf8("专有通道：%1:%2（避开 SSH 22）").arg(p2pIp_).arg(int(kHkdPort)));

        const QString effNotice = !notice_.isEmpty() ? notice_
            : (!pendingRebootVer_.isEmpty()
               ? QString::fromUtf8("框架更新 v%1 已就绪，请重启仪表应用更改").arg(pendingRebootVer_)
               : QString());
        if (!effNotice.isEmpty()) {
            const bool isPendingHint = notice_.isEmpty() && !pendingRebootVer_.isEmpty();
            const QRect banner(kCardX + 20, kSafeH - 70, kCardW - 40, 26);
            QPainterPath bp;
            bp.addRoundedRect(QRectF(banner), 6.0, 6.0);
            if (isPendingHint) {
                p.fillPath(bp, QColor(68, 50, 14));
                p.setPen(QColor(255, 214, 102));
            } else {
                p.fillPath(bp, noticeOk_ ? QColor(20, 62, 42) : QColor(72, 24, 32));
                p.setPen(noticeOk_ ? QColor(124, 242, 172) : QColor(255, 146, 158));
            }
            p.setFont(hintFont);
            p.drawText(QRect(banner.left() + 10, banner.top(), banner.width() - 20, banner.height()),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       QFontMetrics(hintFont).elidedText(effNotice, Qt::ElideRight, banner.width() - 20));
        }

        p.setFont(hintFont);
        p.setPen(QColor(232, 234, 240));
        p.drawText(QRect(kCardX + 18, kSafeH - 34, kCardW - 36, 24),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   inbox_.isEmpty() ? QString::fromUtf8("等待无线推送 .hkp  Back返回仪表")
                                    : QString::fromUtf8("按下Set选择收件箱安装包  Back返回仪表"));
    }

    void paintAppIcon(QPainter &p, const QRect &iconRect, double radius,
                      const QImage &img, const QString &fallbackTitle, const QColor &sakura)
    {
        QPainterPath ip;
        ip.addRoundedRect(QRectF(iconRect), radius, radius);
        if (!img.isNull()) {
            p.save();
            p.setClipPath(ip);
            p.drawImage(iconRect, img);
            p.restore();
        } else {
            p.fillPath(ip, sakura);
            if (!fallbackTitle.isEmpty() && iconRect.width() >= 50) {
                const QFont monoFont = makePxFont(QString::fromUtf8("Alibaba PuHuiTi"), iconRect.width() >= 120 ? 44 : 20);
                p.setFont(monoFont);
                p.setPen(QColor(255, 255, 255));
                p.drawText(iconRect, Qt::AlignCenter, fallbackTitle.left(1).toUpper());
            }
        }
    }

    bool paintApplicationTheme(QPainter &p, const QRect &rect, bool isInbox, const QFont &bodyFont)
    {
        const AppCardTheme::Asset *asset;
        QString path;
        const QString entry = QLatin1String(AppCardTheme::kImageEntry);
        if (isInbox) {
            if (row_ < 0 || row_ >= inbox_.size()) return false;
            const InboxPkg &pkg = inbox_.at(row_);
            asset = &pkg.cardTheme;
            path = pkg.filePath;
        } else {
            const int index = selectedApp();
            if (index < 0) return false;
            const AppItem &app = apps_.at(index);
            asset = &app.cardTheme;
            path = app.appDir + QLatin1Char('/') + entry;
        }

        if (!asset->enabled()) {
            cardThemePath_.clear();
            cardTheme_ = QImage();
            return false;
        }

        const QFileInfo info(path);
        const qint64 size = info.isFile() ? info.size() : -1;
        const qint64 stamp = info.lastModified().toMSecsSinceEpoch();
        if (path != cardThemePath_ || size != cardThemeSize_ || stamp != cardThemeStamp_ ||
            asset->sha256 != cardThemeHash_) {
            cardThemePath_ = path;
            cardThemeSize_ = size;
            cardThemeStamp_ = stamp;
            cardThemeHash_ = asset->sha256;
            QByteArray data;
            if (!info.isSymLink()) {
                if (isInbox) {
                    QMap<QString, int> wanted;
                    wanted.insert(entry, asset->size);
                    data = readPreviewAssets(path, wanted).value(entry);
                } else if (size == asset->size) {
                    QFile file(path);
                    if (file.open(QIODevice::ReadOnly)) data = file.read(asset->size + 1);
                }
            }
            cardTheme_ = AppCardTheme::decode(data, *asset);
        }
        if (cardTheme_.isNull()) return false;
        p.fillRect(rect, QColor(17, 10, 14));
        p.drawImage(rect, cardTheme_);
        const QString dgTheme = (isInbox && notice_.isEmpty()) ? inboxDowngradeNote(row_) : QString();
        if (!dgTheme.isEmpty()) {
            const QRect banner(rect.left() + 10, rect.bottom() - 64, rect.width() - 20, 25);
            p.fillRect(banner, QColor(72, 38, 10, 245));
            p.setFont(bodyFont);
            p.setPen(QColor(255, 188, 120));
            const QRect label = banner.adjusted(8, 0, -8, 0);
            p.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
                       QFontMetrics(bodyFont).elidedText(dgTheme, Qt::ElideRight, label.width()));
        } else if (!notice_.isEmpty() && !noticeOk_) {
            const QRect banner(rect.left() + 10, rect.bottom() - 64, rect.width() - 20, 25);
            p.fillRect(banner, QColor(42, 12, 20, 245));
            p.setFont(bodyFont);
            p.setPen(QColor(255, 193, 201));
            const QRect label = banner.adjusted(8, 0, -8, 0);
            p.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
                       QFontMetrics(bodyFont).elidedText(notice_, Qt::ElideRight, label.width()));
        }
        return true;
    }

    void paintDetailCard(QPainter &p, bool isInbox, const QFont &titleFont,
                         const QFont &bodyFont, const QFont &hintFont, const QColor &sakura)
    {
        const QRect iconRect(kCardX + (kCardW - 160) / 2, 28, 160, 160);
        const QFontMetrics fmTitle(titleFont);

        if (isInbox && row_ >= 0 && row_ < inbox_.size()) {
            const InboxPkg &pkg = inbox_.at(row_);
            const bool isRuntime = isRuntimePkg(pkg);
            paintAppIcon(p, iconRect, 28.0,
                         pkg.iconImg.isNull() && isRuntime ? brandImg_ : pkg.iconImg,
                         pkg.name, sakura);

            p.setFont(titleFont);
            p.setPen(QColor(0, 0, 0));
            p.drawText(QRect(kCardX + 16, 202, kCardW - 32, 38),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       fmTitle.elidedText(pkg.name, Qt::ElideRight, kCardW - 32));

            p.setFont(bodyFont);
            p.setPen(QColor(34, 34, 34));
            const QString desc = !pkg.description.isEmpty() ? pkg.description
                : (isRuntime ? QString::fromUtf8("HaruKaze 运行时框架更新包（当前运行 v%1）").arg(QLatin1String(kRuntimeVersion))
                             : QString::fromUtf8("待安装应用包：%1").arg(pkg.fileName));
            p.drawText(QRect(kCardX + 24, 248, kCardW - 48, 52),
                       Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, desc);

            const QString verLine = isRuntime
                ? QString::fromUtf8("目标版本: v%1 · 当前运行: v%2")
                      .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version)
                      .arg(QLatin1String(kRuntimeVersion))
                : QString::fromUtf8("Version: %1 · %2")
                      .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version)
                      .arg(categoryDisplayName(pkg.category));
            p.drawText(QRect(kCardX + 20, 304, kCardW - 40, 24), Qt::AlignHCenter | Qt::AlignVCenter,
                       QFontMetrics(bodyFont).elidedText(verLine, Qt::ElideRight, kCardW - 40));

            p.setFont(hintFont);
            p.setPen(QColor(110, 112, 120));
            p.drawText(QRect(kCardX + 20, 330, kCardW - 40, 22), Qt::AlignHCenter | Qt::AlignVCenter,
                       QFontMetrics(hintFont).elidedText(pkg.fileName, Qt::ElideMiddle, kCardW - 40));
        } else if (!isInbox && selectedApp() >= 0) {
            const AppItem &app = apps_.at(selectedApp());
            paintAppIcon(p, iconRect, 28.0, app.iconImg, app.name, sakura);

            p.setFont(titleFont);
            p.setPen(QColor(0, 0, 0));
            p.drawText(QRect(kCardX + 16, 202, kCardW - 32, 38),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       fmTitle.elidedText(app.name, Qt::ElideRight, kCardW - 32));

            p.setFont(bodyFont);
            p.setPen(QColor(34, 34, 34));
            p.drawText(QRect(kCardX + 24, 248, kCardW - 48, 52),
                       Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
                       app.description.isEmpty() ? QString::fromUtf8("暂无应用说明") : app.description);

            p.drawText(QRect(kCardX + 24, 304, kCardW - 48, 24),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       QFontMetrics(bodyFont).elidedText(
                           QString::fromLatin1("Version: %1").arg(app.version.isEmpty() ? QString::fromLatin1("1.0") : app.version),
                           Qt::ElideRight, kCardW - 48));
        } else {
            paintAppIcon(p, iconRect, 28.0, QImage(), QString::fromLatin1("H"), sakura);
            p.setFont(titleFont);
            p.setPen(QColor(0, 0, 0));
            p.drawText(QRect(kCardX + 16, 202, kCardW - 32, 38), Qt::AlignHCenter | Qt::AlignVCenter,
                       QString::fromLatin1("HaruKaze v") + QLatin1String(kRuntimeVersion));
            p.setFont(bodyFont);
            p.setPen(QColor(100, 100, 106));
            p.drawText(QRect(kCardX + 24, 252, kCardW - 48, 52),
                       Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
                       QString::fromUtf8("当前分类暂无已安装应用，可前往「应用安装」推送或安装 .hkp 包。"));
        }

        const QString dgNote = (isInbox && notice_.isEmpty()) ? inboxDowngradeNote(row_) : QString();
        const QString effNotice = !notice_.isEmpty() ? notice_
            : (!dgNote.isEmpty() ? dgNote
               : (!pendingRebootVer_.isEmpty()
                  ? QString::fromUtf8("框架已更新至 v%1，请重启仪表应用更改").arg(pendingRebootVer_)
                  : QString()));
        if (!effNotice.isEmpty()) {
            const bool isDowngradeWarn = !dgNote.isEmpty();
            const bool isPendingHint = notice_.isEmpty() && dgNote.isEmpty() && !pendingRebootVer_.isEmpty();
            const QRect banner(kCardX + 20, kSafeH - 72, kCardW - 40, 28);
            QPainterPath bp;
            bp.addRoundedRect(QRectF(banner), 6.0, 6.0);
            if (isDowngradeWarn) {
                p.fillPath(bp, QColor(255, 232, 204));
                p.setPen(QColor(176, 60, 12));
            } else if (isPendingHint) {
                p.fillPath(bp, QColor(254, 243, 199));
                p.setPen(QColor(146, 64, 14));
            } else {
                p.fillPath(bp, noticeOk_ ? QColor(232, 247, 238) : QColor(253, 236, 238));
                p.setPen(noticeOk_ ? QColor(16, 118, 60) : QColor(196, 36, 48));
            }
            p.setFont(hintFont);
            p.drawText(QRect(banner.left() + 10, banner.top(), banner.width() - 20, banner.height()),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       QFontMetrics(hintFont).elidedText(effNotice, Qt::ElideRight, banner.width() - 20));
        }

        p.setFont(hintFont);
        p.setPen(QColor(24, 24, 28));
        QString footer;
        if (zone_ == ZoneCategory) {
            footer = QString::fromUtf8("按下Set进入列表  Back返回仪表");
        } else if (isInbox) {
            footer = QString::fromUtf8("按下Set打开操作菜单  Back返回分类");
        } else {
            footer = QString::fromUtf8("按下Set进入  长按Set管理");
        }
        p.drawText(QRect(kCardX + 18, kSafeH - 34, kCardW - 36, 24), Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics(hintFont).elidedText(footer, Qt::ElideRight, kCardW - 36));
    }

    void paintManageCard(QPainter &p, const QFont &titleFont, const QFont &midFont,
                         const QFont &bodyFont, const QFont &hintFont, const QColor &sakura)
    {
        const bool isInbox = (catIds_.value(cat_) == QLatin1String("inbox"));
        QImage icon;
        QString title, sub;
        bool subWarn = false;
        if (isInbox && row_ >= 0 && row_ < inbox_.size()) {
            const InboxPkg &pkg = inbox_.at(row_);
            icon = (pkg.iconImg.isNull() && isRuntimePkg(pkg)) ? brandImg_ : pkg.iconImg;
            title = pkg.name;
            QString curVer;
            if (classifyInboxPkg(pkg, &curVer) == RelDowngrade) {
                subWarn = true;
                sub = QString::fromUtf8("降级警告：已装 v%1 → 目标 v%2").arg(curVer, pkg.version);
            } else {
                sub = (isRuntimePkg(pkg) ? QString::fromUtf8("框架更新管理 · Version %1")
                                         : QString::fromUtf8("安装包管理 · Version %1"))
                          .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version);
            }
        } else if (selectedApp() >= 0) {
            const AppItem &app = apps_.at(selectedApp());
            icon = app.iconImg;
            title = app.name;
            sub = QString::fromUtf8("应用管理 · Version %1").arg(app.version.isEmpty() ? QString::fromLatin1("1.0") : app.version);
        }

        paintAppIcon(p, QRect(kCardX + 24, 20, 56, 56), 12.0, icon, title, sakura);
        p.setFont(titleFont);
        p.setPen(QColor(0, 0, 0));
        p.drawText(QRect(kCardX + 94, 18, kCardW - 114, 34), Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics(titleFont).elidedText(title, Qt::ElideRight, kCardW - 114));
        p.setFont(bodyFont);
        p.setPen(subWarn ? QColor(206, 54, 48) : QColor(100, 102, 110));
        p.drawText(QRect(kCardX + 94, 52, kCardW - 114, 24), Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics(bodyFont).elidedText(sub, Qt::ElideRight, kCardW - 114));

        p.setPen(QColor(226, 228, 234));
        p.drawLine(kCardX + 20, 92, kCardX + kCardW - 20, 92);

        p.setFont(midFont);
        for (int i = 0; i < manageActions_.size(); ++i) {
            const ManageOption &opt = manageActions_.at(i);
            const QRect btn(kCardX + 24, 112 + i * 58, kCardW - 48, 48);
            const bool sel = (i == manageIdx_);
            QPainterPath bp;
            bp.addRoundedRect(QRectF(btn), 8.0, 8.0);
            if (sel) {
                p.fillPath(bp, opt.destructive ? QColor(214, 48, 62) : QColor(24, 26, 34));
                if (!opt.destructive) p.fillRect(QRect(btn.left(), btn.top() + 10, 5, btn.height() - 20), sakura);
                p.setPen(QColor(255, 255, 255));
            } else {
                p.fillPath(bp, QColor(242, 243, 247));
                p.setPen(opt.destructive ? QColor(196, 38, 52) : QColor(28, 30, 36));
            }
            p.drawText(QRect(btn.left() + 18, btn.top(), btn.width() - 36, btn.height()),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       QFontMetrics(midFont).elidedText(opt.label, Qt::ElideRight, btn.width() - 36));
        }

        p.setFont(hintFont);
        p.setPen(QColor(60, 62, 70));
        p.drawText(QRect(kCardX + 18, kSafeH - 34, kCardW - 36, 24),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QFontMetrics(hintFont).elidedText(QString::fromUtf8("上/下选择  按下Set确认  Back取消"),
                                                     Qt::ElideRight, kCardW - 36));
    }

    bool isRuntimePkg(const InboxPkg &pkg) const
    {
        return pkg.kind == QLatin1String("runtime") && pkg.id == QLatin1String(kRuntimeId);
    }

    // Relation of an inbox package to what is currently installed / running.
    // Runtime packages compare against the pending-reboot version when present,
    // otherwise the running runtime version.
    InboxRel classifyInboxPkg(const InboxPkg &pkg, QString *curVerOut = nullptr) const
    {
        if (!pkg.parsed || !pkg.valid) return RelInvalid;
        QString cur;
        if (isRuntimePkg(pkg)) {
            cur = !pendingRebootVer_.isEmpty() ? pendingRebootVer_ : QString::fromLatin1(kRuntimeVersion);
        } else {
            for (int i = 0; i < apps_.size(); ++i) {
                if (apps_[i].id == pkg.id) { cur = apps_[i].version; break; }
            }
        }
        if (curVerOut) *curVerOut = cur;
        if (cur.isEmpty()) return RelFresh;
        const int c = compareSemVer(pkg.version, cur);
        return c < 0 ? RelDowngrade : (c == 0 ? RelSame : RelUpgrade);
    }

    QString inboxStatusLabel(const InboxPkg &pkg) const
    {
        if (!pkg.parsed) return QString::fromUtf8("读取中");
        if (!pkg.valid) return QString::fromUtf8("格式无效");
        const InboxRel rel = classifyInboxPkg(pkg);
        if (isRuntimePkg(pkg)) {
            if (!pendingRebootVer_.isEmpty() && pendingRebootVer_ == pkg.version) return QString::fromUtf8("待重启");
            if (rel == RelSame) return QString::fromUtf8("当前版本");
            if (rel == RelDowngrade) return QString::fromUtf8("框架降级");
            return QString::fromUtf8("框架更新");
        }
        switch (rel) {
        case RelDowngrade: return QString::fromUtf8("降级版本");
        case RelSame:      return QString::fromUtf8("已安装");
        case RelUpgrade:   return QString::fromUtf8("可升级");
        default:           return QString::fromUtf8("待安装");
        }
    }

    // Downgrade warning text for the selected inbox row ("" when not a downgrade).
    QString inboxDowngradeNote(int r) const
    {
        if (r < 0 || r >= inbox_.size()) return QString();
        QString cur;
        if (classifyInboxPkg(inbox_.at(r), &cur) != RelDowngrade) return QString();
        return QString::fromUtf8("注意：低于已装 v%1，继续安装将执行降级").arg(cur);
    }

    int itemCountForCat(const QString &cid) const
    {
        if (cid == QLatin1String("inbox")) return inbox_.size();
        int n = 0;
        for (int i = 0; i < apps_.size(); ++i)
            if (apps_[i].category == cid) ++n;
        return n;
    }

    int selectedApp() const
    {
        const QString curCat = catIds_.value(cat_);
        if (curCat == QLatin1String("inbox")) return -1;
        int seen = 0;
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].category != curCat) continue;
            if (seen++ == row_) return i;
        }
        return -1;
    }

    QString findMatchingInboxPkg(const QString &appId) const
    {
        for (int i = 0; i < inbox_.size(); ++i) {
            if (inbox_[i].valid && inbox_[i].id == appId) return inbox_[i].filePath;
        }
        return QString();
    }

    void refreshTelemetry()
    {
        queryUserdataDisk(diskTotal_, diskUsed_, diskAvail_);
        queryWifiDirectEndpoint(p2pIp_, p2pIface_);
    }

    void reloadAllFull()
    {
        loadManifest();
        scanInboxFilenamesOnly();
        for (int i = 0; i < inbox_.size(); ++i) inspectPackageArchive(inbox_[i]);
        rebuildCategoryRail();
    }

    void rebuildCategoryRail()
    {
        const QString prevCatId = catIds_.value(cat_);
        QStringList newIds, newNames;
        const char *kOrder[4] = { "connect", "device", "tools", "system" };
        for (int k = 0; k < 4; ++k) {
            const QString cid = QString::fromLatin1(kOrder[k]);
            bool hasApp = false;
            for (int i = 0; i < apps_.size(); ++i) {
                if (apps_[i].category == cid) { hasApp = true; break; }
            }
            if (hasApp || cid == QLatin1String("tools")) {
                newIds << cid;
                newNames << categoryDisplayName(cid);
            }
        }
        for (int i = 0; i < apps_.size(); ++i) {
            if (!newIds.contains(apps_[i].category)) {
                newIds << apps_[i].category;
                newNames << categoryDisplayName(apps_[i].category);
            }
        }
        newIds << QString::fromLatin1("inbox");
        newNames << categoryDisplayName(QString::fromLatin1("inbox"));

        catIds_ = newIds;
        catNames_ = newNames;

        if (!prevCatId.isEmpty()) {
            const int found = catIds_.indexOf(prevCatId);
            if (found >= 0) cat_ = found;
            else { cat_ = 0; row_ = 0; zone_ = ZoneCategory; manageActions_.clear(); }
        } else if (cat_ >= catIds_.size()) {
            cat_ = 0;
        }
        const int vis = itemCountForCat(catIds_.value(cat_));
        if (row_ >= vis) row_ = vis > 0 ? vis - 1 : 0;
        if (vis == 0 && zone_ != ZoneCategory) {
            zone_ = ZoneCategory;
            manageActions_.clear();
        }
    }

    void loadManifest()
    {
        QFile f(QString::fromLatin1(kAppsJson));
        if (!f.open(QIODevice::ReadOnly)) return;
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) return;
        const QJsonValue entries = doc.object().value(QLatin1String("apps"));
        if (!entries.isArray()) return;

        QList<AppItem> old;
        old.swap(apps_);
        const QJsonArray arr = entries.toArray();
        for (int i = 0; i < arr.size(); ++i) {
            const QJsonObject o = arr.at(i).toObject();
            AppItem a;
            a.id = o.value(QLatin1String("id")).toString();
            a.name = o.value(QLatin1String("name")).toString();
            a.version = o.value(QLatin1String("version")).toString();
            a.category = o.value(QLatin1String("category")).toString();
            a.description = o.value(QLatin1String("description")).toString();
            a.execPath = o.value(QLatin1String("exec")).toString();
            if (a.id.isEmpty() || a.execPath.isEmpty()) continue;
            if (o.value(QLatin1String("kind")).toString() != QLatin1String("process")) continue;

            a.appDir = deriveAppDir(o, a.execPath);
            const QString iconField = o.value(QLatin1String("icon")).toString();
            if (!iconField.isEmpty()) {
                a.iconPath = iconField.startsWith(QLatin1Char('/'))
                    ? iconField
                    : (a.appDir + QLatin1String("/") + iconField);
            }
            enrichFromManifest(a, a.appDir);

            for (int j = 0; j < old.size(); ++j) {
                if (old[j].id == a.id && old[j].execPath == a.execPath) {
                    a.running = old[j].running;
                    a.launched = old[j].launched;
                    a.exitedOk = old[j].exitedOk;
                    a.pid = old[j].pid;
                    a.exitStatus = old[j].exitStatus;
                    old[j].running = false;
                    break;
                }
            }
            apps_.append(a);
        }
        for (AppItem &app : old) {
            if (app.running && usesZeeLinkIpc(app.id)) terminateApp(app, false, false);
        }
    }

    void scanInboxFilenamesOnly()
    {
        inbox_.clear();
        QDir dir(QString::fromLatin1(kInboxDir));
        if (!dir.exists()) return;
        QStringList filters;
        filters << QString::fromLatin1("*.hkp");
        const QFileInfoList files = dir.entryInfoList(filters, QDir::Files, QDir::Name);
        for (int i = 0; i < files.size(); ++i) {
            InboxPkg pkg;
            pkg.fileName = files.at(i).fileName();
            pkg.filePath = files.at(i).absoluteFilePath();
            pkg.name = pkg.fileName;
            inbox_.append(pkg);
        }
    }

    void handleCategoryKey(char ch)
    {
        if (catIds_.isEmpty()) return;
        if (ch == 'U') {
            cat_ = (cat_ + catIds_.size() - 1) % catIds_.size();
            row_ = 0;
            notice_.clear();
            if (catIds_.value(cat_) == QLatin1String("inbox")) refreshTelemetry();
        } else if (ch == 'D') {
            cat_ = (cat_ + 1) % catIds_.size();
            row_ = 0;
            notice_.clear();
            if (catIds_.value(cat_) == QLatin1String("inbox")) refreshTelemetry();
        } else if (ch == 'S' || ch == 'L' || ch == '>') {
            if (catIds_.value(cat_) == QLatin1String("inbox")) {
                for (int i = 0; i < inbox_.size(); ++i) inspectPackageArchive(inbox_[i]);
                refreshTelemetry();
            }
            const int vis = itemCountForCat(catIds_.value(cat_));
            if (vis > 0) {
                row_ = 0;
                zone_ = ZoneList;
                notice_.clear();
                if (ch == 'L') openManageMenu();
            } else {
                noticeOk_ = false;
                notice_ = catIds_.value(cat_) == QLatin1String("inbox")
                    ? QString::fromUtf8("收件箱暂无 .hkp 安装包，请通过 HaruLink 推送")
                    : QString::fromUtf8("当前分类暂无可操作条目");
            }
        }
    }

    void handleListKey(char ch)
    {
        const QString curCat = catIds_.value(cat_);
        const int vis = itemCountForCat(curCat);
        if (vis <= 0) { zone_ = ZoneCategory; return; }
        if (ch == 'U') {
            row_ = (row_ + vis - 1) % vis;
            notice_.clear();
        } else if (ch == 'D') {
            row_ = (row_ + 1) % vis;
            notice_.clear();
        } else if (ch == 'S') {
            if (curCat == QLatin1String("inbox")) openManageMenu();
            else launchSelected();
        } else if (ch == 'L' || ch == '>') {
            openManageMenu();
        }
    }

    void openManageMenu()
    {
        manageActions_.clear();
        manageIdx_ = 0;
        const QString curCat = catIds_.value(cat_);
        if (curCat == QLatin1String("inbox")) {
            if (row_ < 0 || row_ >= inbox_.size()) return;
            inspectPackageArchive(inbox_[row_]);
            const InboxPkg &pkg = inbox_.at(row_);
            if (pkg.valid) {
                QString cur;
                const InboxRel rel = classifyInboxPkg(pkg, &cur);
                const bool rt = isRuntimePkg(pkg);
                const QString tgt = pkg.version;
                QString label;
                bool danger = false;
                switch (rel) {
                case RelDowngrade:
                    label = rt ? QString::fromUtf8("确认降级框架 (v%1 → v%2)").arg(cur, tgt)
                               : QString::fromUtf8("确认降级安装 (v%1 → v%2)").arg(cur, tgt);
                    danger = true;
                    break;
                case RelUpgrade:
                    label = rt ? QString::fromUtf8("更新框架至 v%1").arg(tgt)
                               : QString::fromUtf8("升级应用 (v%1 → v%2)").arg(cur, tgt);
                    break;
                case RelSame:
                    label = rt ? QString::fromUtf8("强制重装框架更新包")
                               : QString::fromUtf8("重新安装当前版本");
                    break;
                default:
                    label = rt ? QString::fromUtf8("安装框架更新包")
                               : QString::fromUtf8("安装此应用包");
                    break;
                }
                manageActions_.append(ManageOption(ActInstallPkg, label, danger));
            }
            manageActions_.append(ManageOption(ActDeletePkg, QString::fromUtf8("删除收件箱安装包"), true));
            manageActions_.append(ManageOption(ActCancel, QString::fromUtf8("取消返回")));
            zone_ = ZoneManage;
        } else {
            const int idx = selectedApp();
            if (idx < 0) return;
            const AppItem &app = apps_.at(idx);
            if (app.running) manageActions_.append(ManageOption(ActStop, QString::fromUtf8("终止正在运行的进程")));
            else manageActions_.append(ManageOption(ActLaunch, QString::fromUtf8("启动应用")));
            if (!findMatchingInboxPkg(app.id).isEmpty())
                manageActions_.append(ManageOption(ActReinstallApp, QString::fromUtf8("从收件箱重新安装")));
            manageActions_.append(ManageOption(ActUninstallApp, QString::fromUtf8("卸载应用"), true));
            manageActions_.append(ManageOption(ActCancel, QString::fromUtf8("取消返回")));
            zone_ = ZoneManage;
        }
    }

    void handleManageKey(char ch)
    {
        if (manageActions_.isEmpty()) { zone_ = ZoneList; return; }
        if (ch == 'U') { manageIdx_ = (manageIdx_ + manageActions_.size() - 1) % manageActions_.size(); return; }
        if (ch == 'D') { manageIdx_ = (manageIdx_ + 1) % manageActions_.size(); return; }
        if (ch != 'S' && ch != 'L') return;

        const ManageActionKind act = manageActions_.at(manageIdx_).kind;
        zone_ = ZoneList;
        manageActions_.clear();

        if (act == ActLaunch) launchSelected();
        else if (act == ActStop) {
            const int idx = selectedApp();
            if (idx >= 0) terminateApp(apps_[idx], true, false);
        } else if (act == ActInstallPkg) installInboxRow(row_, true);
        else if (act == ActReinstallApp) {
            const int idx = selectedApp();
            if (idx >= 0) {
                const QString pkgPath = findMatchingInboxPkg(apps_[idx].id);
                if (!pkgPath.isEmpty()) startInstallerAsync(QString::fromLatin1("--force"), pkgPath, QString());
            }
        } else if (act == ActUninstallApp) {
            const int idx = selectedApp();
            if (idx >= 0) {
                if (apps_[idx].running) terminateApp(apps_[idx], false, false);
                startInstallerAsync(QString::fromLatin1("--uninstall"), apps_[idx].id, apps_[idx].name);
            }
        } else if (act == ActDeletePkg) {
            if (row_ >= 0 && row_ < inbox_.size()) {
                const QString fn = inbox_[row_].fileName;
                const bool ok = QFile::remove(inbox_[row_].filePath);
                reloadAllFull();
                refreshTelemetry();
                watchSig_ = computeWatchSignature();
                noticeOk_ = ok;
                notice_ = ok ? QString::fromUtf8("已删除安装包：%1").arg(fn)
                             : QString::fromUtf8("删除失败：%1").arg(fn);
            }
        }
    }

    void installInboxRow(int r, bool force)
    {
        if (r < 0 || r >= inbox_.size()) return;
        inspectPackageArchive(inbox_[r]);
        const InboxPkg pkg = inbox_.at(r);
        if (!pkg.valid) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("安装包清单无效，无法安装");
            return;
        }
        const InboxRel rel = classifyInboxPkg(pkg);
        const bool needForce = (rel == RelSame || rel == RelDowngrade);
        if (force || needForce) startInstallerAsync(QString::fromLatin1("--force"), pkg.filePath, QString());
        else startInstallerAsync(pkg.filePath, QString(), QString());
    }

    void startInstallerAsync(const QString &arg1, const QString &arg2, const QString &labelHint)
    {
        if (installerRunning_) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("后台正在执行安装/卸载，请稍候");
            return;
        }
        const QByteArray bin = resolveInstallerBinary().toUtf8();
        const QByteArray a1 = arg1.toUtf8();
        const QByteArray a2 = arg2.toUtf8();
        int pipefd[2] = {-1, -1};
        if (::pipe(pipefd) != 0) return;

        char b0[256], b1[256], b2[512];
        std::snprintf(b0, sizeof(b0), "%s", bin.constData());
        std::snprintf(b1, sizeof(b1), "%s", a1.constData());
        std::snprintf(b2, sizeof(b2), "%s", a2.constData());
        char *argv[4] = { b0, b1, a2.isEmpty() ? nullptr : b2, nullptr };
        char envLd[] = "LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib";
        char *envp[2] = { envLd, nullptr };

        const pid_t pid = ::fork();
        if (pid == 0) {
            ::setpriority(PRIO_PROCESS, 0, 5);
            ::close(pipefd[0]);
            ::dup2(pipefd[1], STDOUT_FILENO);
            ::dup2(pipefd[1], STDERR_FILENO);
            ::close(pipefd[1]);
            hk_close_fds_from(3);
            ::execve(bin.constData(), argv, envp);
            ::_exit(127);
        }
        ::close(pipefd[1]);
        if (pid < 0) {
            ::close(pipefd[0]);
            noticeOk_ = false;
            notice_ = QString::fromUtf8("无法启动安装器");
            return;
        }
        const int flags = ::fcntl(pipefd[0], F_GETFL, 0);
        ::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

        installerRunning_ = true;
        installerPid_ = pid;
        installerPipeFd_ = pipefd[0];
        installerOut_.clear();
        installerLabel_ = labelHint;
        noticeOk_ = true;
        notice_ = QString::fromUtf8("正在校验并写入包文件...");
    }

    void onInstallerFinished(int rc, const QString &out)
    {
        pendingRebootVer_ = queryPendingRebootVersion();
        reloadAllFull();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();

        if (rc == 0) {
            noticeOk_ = true;
            if (out.startsWith(QLatin1String("OK runtime "))) {
                if (out.contains(QLatin1String("hot-reload"))) {
                    notice_ = QString::fromUtf8("框架已热更新并立即生效");
                } else {
                    notice_ = QString::fromUtf8("框架已更新至 v%1，请重启仪表以应用更改").arg(pendingRebootVer_);
                }
            } else if (!installerLabel_.isEmpty()) {
                notice_ = QString::fromUtf8("已卸载：%1").arg(installerLabel_);
            } else {
                notice_ = QString::fromUtf8("安装成功：%1").arg(out.section(QLatin1Char('\n'), 0, 0));
            }
        } else {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("操作失败：%1").arg(out.section(QLatin1Char('\n'), 0, 0));
        }
        renderShellFrame(true);
        publishBridgeState();
    }

    void terminateApp(AppItem &app, bool setNotice, bool blocking)
    {
        if (!app.running || app.pid <= 0) return;
        const pid_t pid = app.pid;
        const bool zeeLink = usesZeeLinkIpc(app.id);
        if (!zeeLink) ::kill(-pid, SIGTERM);
        ::kill(pid, SIGTERM);

        if (blocking) {
            int st = 0;
            bool reaped = false;
            const int graceMs = zeeLink ? kZeeLinkStopGraceMs : 200;
            for (int elapsed = 0; elapsed < graceMs; elapsed += 20) {
                const pid_t r = ::waitpid(pid, &st, WNOHANG);
                if (r == pid || (r < 0 && errno == ECHILD)) { reaped = true; break; }
                ::usleep(20000);
            }
            if (!reaped) {
                ::kill(-pid, SIGKILL);
                ::kill(pid, SIGKILL);
                while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            }
            cleanupAppIpc(app.id);
            app.running = false;
            app.pid = -1;
            app.exitedOk = false;
            app.exitStatus = -15;
        } else {
            // Escalate SIGKILL after grace period without stalling main loop
            const int delayMs = zeeLink ? kZeeLinkStopGraceMs : 250;
            if (pendingKillTimerId_) {
                if (pendingKillPid_ > 0 && pendingKillPid_ != pid && ::kill(pendingKillPid_, 0) == 0) {
                    ::kill(-pendingKillPid_, SIGKILL);
                    ::kill(pendingKillPid_, SIGKILL);
                }
                killTimer(pendingKillTimerId_);
                pendingKillTimerId_ = 0;
            }
            pendingKillPid_ = pid;
            pendingKillTimerId_ = startTimer(delayMs);
            cleanupAppIpc(app.id);
            app.running = false;
            app.pid = -1;
            app.exitedOk = false;
            app.exitStatus = -15;
        }
        if (setNotice) {
            noticeOk_ = true;
            notice_ = QString::fromUtf8("已终止运行：%1").arg(app.name);
        }
    }

    void launchSelected()
    {
        const int idx = selectedApp();
        if (idx < 0) return;
        AppItem &app = apps_[idx];
        if (app.running) {
            noticeOk_ = true;
            notice_ = QString::fromUtf8("%1 正在运行中").arg(app.name);
            return;
        }
        if (!QFile::exists(app.execPath)) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("入口不存在，请刷新或重新安装");
            return;
        }

        const bool zeeLink = usesZeeLinkIpc(app.id);
        cleanupAppIpc(app.id);
        if (zeeLink) ensureZeeLinkReceiverAlias(app.execPath);

        const QByteArray path = app.execPath.toUtf8();
        const QByteArray workDir = QFileInfo(app.execPath).absolutePath().toUtf8();
        const QString ipcId = appIpcId(app.id);
        const QByteArray envAppId = (QString::fromLatin1("HK_APP_ID=") + ipcId).toUtf8();
        const QByteArray envAppDir = (QString::fromLatin1("HK_APP_DIR=") + app.appDir).toUtf8();
        const QByteArray envFbPath = QString::fromLatin1("HK_FB_PATH=/tmp/hk-%1.fb").arg(ipcId).toLatin1();
        const QByteArray envKeyFifo = QString::fromLatin1("HK_KEY_FIFO=/tmp/hk-%1.key").arg(ipcId).toLatin1();

        char *argv[2] = { const_cast<char *>(path.constData()), nullptr };
        char *envp[] = {
            const_cast<char*>("PATH=/usr/local/bin:/bin:/sbin:/usr/bin:/usr/sbin:/application/bin"),
            const_cast<char*>("LD_LIBRARY_PATH=/usr/local/lib:/usr/local/qt/lib:/lib:/usr/lib:/application/lib"),
            const_cast<char*>("DFBARGS=pixelformat=ARGB,fbdev=/dev/fb0,no-cursor-updates,vsync-after,quiet,module-dir=/usr/local/lib/directfb-1.6-0-pure,no-sighandler,no-vt,no-vt-switch,no-hardware,disable-module=gal"),
            const_cast<char*>("HOME=/tmp"),
            const_cast<char*>("HK_ROOT=/media/flash/userdata/harukaze"),
            const_cast<char*>("HK_SAFE_W=1024"),
            const_cast<char*>("HK_SAFE_H=456"),
            const_cast<char*>(envAppId.constData()),
            const_cast<char*>(envAppDir.constData()),
            const_cast<char*>(envFbPath.constData()),
            const_cast<char*>(envKeyFifo.constData()),
            nullptr, nullptr, nullptr, nullptr, nullptr
        };
        size_t envCount = sizeof(envp) / sizeof(envp[0]) - 5;

        int runLog = -1;
        if (zeeLink) {
            restrictZeeLinkConfigPermissions();
            envp[envCount++] = const_cast<char*>("HK_VIDEO_APERTURE=1");
            envp[envCount++] = const_cast<char*>("ZEELINK_LOG=debug");
            runLog = openZeeLinkRunLog();
        }

        const pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            ::setpriority(PRIO_PROCESS, 0, 2); // Foreground app: nice +2 (above shell +5, below Launcher)
            if (runLog >= 0) {
                if (::dup2(runLog, STDOUT_FILENO) < 0 || ::dup2(runLog, STDERR_FILENO) < 0)
                    ::_exit(126);
            }
            hk_close_fds_from(3);
            if (::chdir(workDir.constData()) != 0 && zeeLink) ::_exit(126);
            ::execve(path.constData(), argv, envp);
            ::_exit(127);
        }
        if (runLog >= 0) ::close(runLog);
        if (pid > 0) {
            app.running = true;
            app.launched = true;
            app.framePublished = false;
            app.pid = pid;
            notice_.clear();
            publishBridgeState();
            logLine(QString::fromLatin1("[HK-SHELL] launch %1 pid=%2").arg(app.id).arg(pid));
        } else {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("启动失败 (errno=%1)").arg(errno);
        }
    }

    HkBridgeShm *bridgeShm_ = nullptr;
    uchar *fbMap_ = nullptr;
    size_t fbMapSize_ = 0;
    DirtyShm *dirtyMap_ = nullptr;
    quint32 fbFrame_ = 0;

    int keyFifoFd_ = -1;
    QSocketNotifier *keyNotifier_ = nullptr;
    QSocketNotifier *sigNotifier_ = nullptr;
    QImage backBuf_;
    quint32 renderCount_ = 0;
    int tickTimerId_ = 0;
    bool hiddenIdle_ = false;
    int bgAccumMs_ = 0;
    int telemetryTick_ = 0;

    FocusZone zone_ = ZoneCategory;
    QStringList catIds_, catNames_;
    QList<AppItem> apps_;
    QList<InboxPkg> inbox_;
    QList<ManageOption> manageActions_;
    QImage brandImg_, sleddingImg_;
    QString linkStatus_, pendingRebootVer_;
    int cat_ = 0, row_ = 0, manageIdx_ = 0;
    int inboxParseIdx_ = -1;
    int inboxParseTimerId_ = 0;
    int pendingKillTimerId_ = 0;
    pid_t pendingKillPid_ = -1;
    QString notice_;
    bool noticeOk_ = true;
    quint64 diskTotal_ = 0, diskUsed_ = 0, diskAvail_ = 0;
    QString p2pIp_, p2pIface_;
    qint64 watchSig_ = 0;

    QImage cardTheme_;
    QString cardThemePath_;
    QByteArray cardThemeHash_;
    qint64 cardThemeSize_ = -2;
    qint64 cardThemeStamp_ = 0;

    bool installerRunning_ = false;
    pid_t installerPid_ = -1;
    int installerPipeFd_ = -1;
    QByteArray installerOut_;
    QString installerLabel_;
};

} // namespace

int run_hk_shell(int argc, char **argv)
{
    bool daemonize = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--daemon") == 0) daemonize = true;
    }

    // Singleton lock prevents duplicate shells when Launcher vfork and hkd race
    const int lockFd = ::open(HK_SHELL_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lockFd < 0 || ::lockf(lockFd, F_TLOCK, 0) != 0) {
        return 0;
    }

    if (daemonize) {
        const pid_t p = ::fork();
        if (p < 0) return 1;
        if (p > 0) ::_exit(0);
        ::setsid();
    }

    ::setpriority(PRIO_PROCESS, 0, 5);
    if (::pipe(g_sigPipe) == 0) {
        for (int i = 0; i < 2; ++i) {
            ::fcntl(g_sigPipe[i], F_SETFL, ::fcntl(g_sigPipe[i], F_GETFL, 0) | O_NONBLOCK);
            ::fcntl(g_sigPipe[i], F_SETFD, FD_CLOEXEC);
        }
    } else {
        g_sigPipe[0] = g_sigPipe[1] = -1;
    }
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, sigHandler);
    std::signal(SIGINT,  sigHandler);
    std::signal(SIGUSR1, sigHandler);
    std::signal(SIGUSR2, sigHandler);
    std::signal(SIGHUP,  sigHandler);

    // Use the "offscreen" QPA plugin: it ships QBasicFontDatabase (reads
    // QT_QPA_FONTDIR) whereas "minimal" ships an empty DummyFontDatabase (CJK
    // renders as tofu). Never directfb/linuxfb (single-master /dev/fb0).
    ::setenv("QT_QPA_PLATFORM", "offscreen", 1);
    ::setenv("QT_QPA_PLATFORM_PLUGIN_PATH", "/usr/local/qt/plugins", 1);
    // Full factory font set (same as Launcher): QBasicFontDatabase needs the
    // complete directory for Latin/digit fallback.
    ::setenv("QT_QPA_FONTDIR", "/application/fonts", 1);

    int qtArgc = 1;
    char arg0[] = "hk-shell";
    char *qtArgv[] = { arg0, nullptr };
    QGuiApplication app(qtArgc, qtArgv);
    {
        // QImage reports the DPI that Qt uses to convert point sizes when painting on it.
        const QImage dpiProbe(1, 1, QImage::Format_RGB32);
        logLine(QString::fromLatin1("[HK-SHELL] paint-device dpi logical x=%1 y=%2 physical x=%3 y=%4 platform=%5")
                .arg(dpiProbe.logicalDpiX()).arg(dpiProbe.logicalDpiY())
                .arg(dpiProbe.physicalDpiX()).arg(dpiProbe.physicalDpiY())
                .arg(QGuiApplication::platformName()));
    }

    HkShellHost host;
    if (!host.init()) return 1;
    if (const char *pw = ::getenv("HK_PREWARM")) {
        if (pw[0] == '1') host.enterHiddenIdlePublic();
    }
    return app.exec();
}