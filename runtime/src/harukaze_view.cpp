// HaruKaze v0.7.10 — Multi-zone Qt view loaded in-process from /media/flash/userdata/harukaze/libharukaze.so.
// C++11, no Q_OBJECT / moc / signals-slots. QWidget subclass with virtual overrides only.
//
// Firmware operator routing (F23 + F24):
//   harukaze_create_widget(parent)      -> constructs/reuses HaruKazeView
//   harukaze_key_up(page)               -> UpOperator (+0xc8)
//   harukaze_key_down(page)             -> DownOperator (+0xcc)
//   harukaze_key_enter(page, qsp)       -> RightOperator (+0xd4, short SET)
//   harukaze_key_enter_long(page, ms)   -> RightLongOperator (+0xec, >=3000 ms native long SET -> App Management / 'L' to fg app)
//   harukaze_key_back(page)             -> LeftOperator (+0xd0, short BACK -> step out or 'B' to fg app or return 0 to exit)
//   harukaze_key_back_long(page, ms)    -> LeftLongOperator (+0xe8, >=600 ms native long BACK -> stop fg app, reset & exit)
#include <QtCore/qbytearray.h>
#include <QtCore/qstring.h>
#include <QtCore/qvector.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qdir.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qtimer.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qpointer.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qjsonarray.h>
#include <QtGui/qpainter.h>
#include <QtGui/qpainterpath.h>
#include <QtGui/qfontmetrics.h>
#include <QtGui/qcolor.h>
#include <QtGui/qfont.h>
#include <QtGui/qevent.h>
#include <QtGui/qimage.h>
#include <QtGui/qregion.h>
#include <QtGui/qpen.h>
#include <QtWidgets/qwidget.h>
#include "brand_icon.h"
#include "app_card_theme.h"
#include <QtCore/qmap.h>
#include <zlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const char *kRuntimeVersion = "0.8.17";
constexpr int kExitZeeLinkNoFrame = -1000;
static quint32 hkFbPartialCopies = 0, hkFbFullCopies = 0;

void logLine(const QString &s);

// --- App-local game-event sound ------------------------------------------------
// Dino publishes jump/collision events in /tmp/hk-<id>.sfx.  The host plays the
// Chrome original MP3 shipped inside the Dino HKP via the factory user-space
// player.  This verifies HaruKaze's local application audio path: no MCUCOM
// fixed track, no system/userdata audio-library rewrite, no extra daemon.
static const char *kAppAudioPlayer = "/usr/local/bin/audioplayer";
static const char *kAppAudioTrack = "FILE_AUDIO_Track";
static quint32 hkSfxLastSeq = 0;
static char hkSfxLastId[64] = "";

struct HkSfxShm {
    quint32 magic, seq, event, reserved;
};
static const quint32 kHkSfxMagic = 0x46534b48u;  /* 'HKSF' */

static int readSfxEvent(const char *path, quint32 *seq)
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

static void playAppSfx(const QString &appDir, int event)
{
    const char *rel = 0;
    if (event == 1) rel = "/res/sounds/button-press.mp3";   // Chrome BUTTON_PRESS
    else if (event == 2) rel = "/res/sounds/hit.mp3";       // Chrome HIT
    if (!rel || appDir.isEmpty()) {
        logLine(QString::fromLatin1("[HK] sfx event=%1 no appDir").arg(event));
        return;
    }
    const QString filePath = appDir + QString::fromLatin1(rel);
    const QByteArray path = filePath.toLocal8Bit();
    struct stat st;
    if (::stat(path.constData(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 64) {
        logLine(QString::fromLatin1("[HK] sfx event=%1 missing file=%2")
                .arg(event).arg(filePath));
        return;
    }

    // audioplayer blocks until playback finishes.  Double-fork so the timer is
    // never stalled and the grandchild is reparented instead of becoming our
    // zombie (waitpid in timerEvent only reaps app pids).
    const pid_t first = ::fork();
    if (first < 0) {
        logLine(QString::fromLatin1("[HK] sfx event=%1 fork errno=%2")
                .arg(event).arg(errno));
        return;
    }
    if (first == 0) {
        ::setsid();
        const pid_t second = ::fork();
        if (second == 0) {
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
    logLine(QString::fromLatin1("[HK] sfx event=%1 file=%2 player=local")
            .arg(event).arg(filePath));
}
constexpr int kZeeLinkLongPressMs = 2000;
constexpr int kZeeLinkExitHoldMs = 5000;
constexpr int kZeeLinkStopGraceMs = 2000;
constexpr int kRawExitHoldMs = 5000;
constexpr int kRawSetCallbackWindowMs = 250;
// WA_OpaquePaintEvent widgets are never background-erased by Qt.  On the AE5i
// firmware the compositor can grab the page before the first queued paint is
// delivered, leaving the safe area black until a key triggers another paint.
// Repaint synchronously on show and across the first-frame window.
constexpr int kStartupRepaintMs = 40;
constexpr int kStartupRepaintCount = 8;
struct ZeeLinkKey { int qtKey; char tap; char hold; int holdMs; };
constexpr ZeeLinkKey kZeeLinkKeys[] = {
    {0x1100227, 'u', 'U', kZeeLinkLongPressMs},
    {0x110022b, 'd', 'D', kZeeLinkLongPressMs},
    {0x1100226, 's', 'L', kZeeLinkLongPressMs},
    {0x110022e, 'R', 'X', kZeeLinkExitHoldMs},
};
struct RawKeyDef { int qtKey; char press; char release; };
constexpr RawKeyDef kRawKeys[] = {
    {0x1100227, 'U', 'u'},
    {0x110022b, 'D', 'd'},
    {0x1100226, 'S', 's'},
    {0x110022e, 'B', 'b'},
    {0x110023e, '<', ','}, // AE7 joystick Left  (GPIO PE8, KeyID 0xDC)
    {0x110023c, '>', '.'}, // AE7 joystick Right (GPIO PE7, KeyID 0xDB)
};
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
    kScreenH = 600,
    kSafeTop = 94,
    kSafeBot = 550,
    kSafeH   = kSafeBot - kSafeTop,   // 456 px
    kRailW   = 216,
    kListEnd = 616,
    kCardX   = 624,
    kCardW   = 388,
    kMaxVisibleRows = 7,
    kHkdPort = 10088,
    kIdleTimerMs = 500,
    kActiveTimerMs = 100,             // 10 Hz HKFB polling (throttled for ~80% cluster CPU load)
    kRawKeyTimerMs = 33,              // ~30 Hz HKFB polling for interactive raw-key apps (e.g. Doom)
    kFps60TimerMs = 16,               // opt-in ~60 Hz polling: /tmp/hk-<id>.fps60 marker
    kMaxLogBytes = 128 * 1024         // 128 KiB cap to protect remaining ~63 MiB userdata
};

enum KeyOp {
    OpUp = 1,
    OpDown = 2,
    OpSet = 3,
    OpSetLong = 4,
    OpBack = 5,
    OpLeft = 6,
    OpRight = 7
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
    bool running, launched, exitedOk, videoAperture;
    pid_t pid;
    int exitStatus;
    AppItem() : running(false), launched(false), exitedOk(false), videoAperture(false), pid(-1), exitStatus(0) {}
};

struct InboxPkg {
    QString fileName, filePath;
    QString id, name, version, category, kind, description;
    QImage iconImg;
    AppCardTheme::Asset cardTheme;
    bool valid;
    InboxPkg() : valid(false) {}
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

// The existing ZeeLink 0.6.26 launcher has a fixed IPC and data namespace.
bool usesZeeLinkIpc(const QString &appId)
{
    return appId == QLatin1String("zeelink-widget") || appId == QLatin1String("ZeeLink");
}

QString appIpcId(const QString &appId)
{
    return usesZeeLinkIpc(appId) ? QString::fromLatin1("zeelink-widget") : appId;
}

// Community ZeeLink 0.6.26+ uses an uppercase app id and executable name, but
// its launcher resolves the receiver as "$HK_APP_DIR/bin/zeelink-widget" and
// then requires realpath() + S_ISREG + access(X_OK).  Keep a lowercase sibling
// that resolves to the same binary so both package layouts launch.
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
        int symErr = 0, linkErr = 0, copyErr = 0;
        if (::symlink(rel.constData(), aliasUtf8.constData()) != 0) {
            symErr = errno;
            if (::link(target.constData(), aliasUtf8.constData()) != 0) {
                linkErr = errno;
                if (QFile::copy(exe.absoluteFilePath(), alias)) {
                    ::chmod(aliasUtf8.constData(), 0755);
                } else {
                    copyErr = errno;
                }
            }
        }
        if (!resolvable()) {
            logLine(QString::fromLatin1("[HK] ZeeLink receiver alias failed sym=%1 link=%2 copy=%3")
                    .arg(symErr).arg(linkErr).arg(copyErr));
            return false;
        }
    }

    // Do not exec through the alias: the launcher treats a slash-bearing
    // argv[0] as the receiver executable, so the real path keeps the process
    // identity identical to the reference runtimes.
    logLine(QString::fromLatin1("[HK] ZeeLink receiver alias=%1").arg(alias));
    return true;
}

// ZeeLink keeps a fixed lowercase state namespace (receiver.conf, identity/,
// diagnostic.log).  HK_ROOT already makes the app resolve the same path; we do
// not override ZEELINK_STATE_DIR so the launch environment stays identical to
// the reference runtimes.
QString zeeLinkStateDir()
{
    return QString::fromLatin1("/media/flash/userdata/harukaze/zeelink-widget");
}

// ZeeLink rejects receiver.conf if it is accessible to group or others.
void restrictZeeLinkConfigPermissions()
{
    const QByteArray path = (zeeLinkStateDir() + QLatin1String("/receiver.conf")).toUtf8();
    const int fd = ::open(path.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_uid == ::geteuid() && (st.st_mode & 0077) != 0 &&
        ::fchmod(fd, st.st_mode & 0700) != 0) {
        logLine(QString::fromLatin1("[HK] ZeeLink receiver.conf chmod failed errno=%1").arg(errno));
    }
    ::close(fd);
}

void logZeeLinkState()
{
    const QString state = zeeLinkStateDir();
    ::mkdir(state.toUtf8().constData(), 0700);
    const QString ident = state + QLatin1String("/identity/identity.pk8");
    const QString conf = state + QLatin1String("/receiver.conf");
    logLine(QString::fromLatin1("[HK] ZeeLink state=%1 identity=%2 conf=%3 btlib=%4 binder=%5 nvmbt=%6")
            .arg(state,
                 QFile::exists(ident) ? QString::fromLatin1("ok") : QString::fromLatin1("missing"),
                 QFile::exists(conf) ? QString::fromLatin1("ok") : QString::fromLatin1("default"),
                 QFile::exists(QString::fromLatin1("/usr/local/lib/libspbluetooth.so"))
                     ? QString::fromLatin1("ok") : QString::fromLatin1("missing"),
                 QFile::exists(QString::fromLatin1("/dev/binder"))
                     ? QString::fromLatin1("ok") : QString::fromLatin1("missing"),
                 QFile::exists(QString::fromLatin1("/media/flash/nvm/btlib.ini"))
                     ? QString::fromLatin1("ok") : QString::fromLatin1("missing")));
}

// ZeeLink prints the reason for a preflight stop (BLUETOOTH_REQUIRED and
// friends) to stdout, not to diagnostic.log.  Keep that text in a bounded
// sidecar: one 256 KiB backup, then truncate.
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
    const QByteArray fb = QString::fromLatin1("/tmp/hk-%1.fb").arg(ipcId).toLatin1();
    const QByteArray key = QString::fromLatin1("/tmp/hk-%1.key").arg(ipcId).toLatin1();
    const QByteArray raw = QString::fromLatin1("/tmp/hk-%1.rawkey").arg(ipcId).toLatin1();
    const QByteArray fps60 = QString::fromLatin1("/tmp/hk-%1.fps60").arg(ipcId).toLatin1();
    const QByteArray dirty = QString::fromLatin1("/tmp/hk-%1.dirty").arg(ipcId).toLatin1();
    ::unlink(fb.constData());
    ::unlink(key.constData());
    ::unlink(raw.constData());
    ::unlink(fps60.constData());
    ::unlink(dirty.constData());
}

QString readTrimmedSmallFile(const char *path)
{
    QFile f(QString::fromLatin1(path));
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.read(64)).trimmed();
}

// Returns non-empty target version when a runtime .hkp update has been installed
// on disk and is waiting for a dashboard / Launcher restart to take effect.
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
    if (afi.exists()) {
        sig ^= (afi.lastModified().toMSecsSinceEpoch() * 131) ^ afi.size();
    }
    const QFileInfo rfi(QString::fromLatin1(kRuntimeVerFile));
    if (rfi.exists()) {
        sig ^= (rfi.lastModified().toMSecsSinceEpoch() * 257) ^ rfi.size();
    }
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

// Read only requested regular files. The inbox may contain uninstalled packages.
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
            a.videoAperture = mo.value(QLatin1String("video_aperture")).toBool();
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

int runInstallerCmd(const QString &arg1, const QString &arg2, QString &outMsg)
{
    const QByteArray bin = resolveInstallerBinary().toUtf8();
    const QByteArray a1 = arg1.toUtf8();
    const QByteArray a2 = arg2.toUtf8();
    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) return -1;

    char b0[256], b1[256], b2[512];
    ::snprintf(b0, sizeof(b0), "%s", bin.constData());
    ::snprintf(b1, sizeof(b1), "%s", a1.constData());
    ::snprintf(b2, sizeof(b2), "%s", a2.constData());
    char *argv[4] = { b0, b1, a2.isEmpty() ? 0 : b2, 0 };
    char envLd[] = "LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib";
    char *envp[2] = { envLd, 0 };

    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        ::execve(bin.constData(), argv, envp);
        _exit(127);
    }
    ::close(pipefd[1]);
    if (pid < 0) {
        ::close(pipefd[0]);
        return -1;
    }
    QByteArray captured;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
        if (captured.size() < 2048) captured.append(buf, static_cast<int>(n));
    }
    ::close(pipefd[0]);
    int st = 0;
    ::waitpid(pid, &st, 0);
    outMsg = QString::fromUtf8(captured).trimmed();
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

class HaruKazeView : public QWidget
{
public:
    explicit HaruKazeView(QWidget *parent)
        : QWidget(parent), fbFrame_(0), fbCacheFrame_(0), zone_(ZoneCategory), cat_(0), row_(0),
          manageIdx_(0), timerId_(0), timerIntervalMs_(kIdleTimerMs),
          bgAccumMs_(0), telemetryTick_(0), keys_(0), noticeOk_(true),
          diskTotal_(0), diskUsed_(0), diskAvail_(0), watchSig_(0)
    {
        setGeometry(0, 0, kScreenW, kScreenH);
        setFocusPolicy(Qt::NoFocus);
        setAutoFillBackground(false);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        brandImg_.loadFromData(kBrandIcon32Png, sizeof(kBrandIcon32Png), "PNG");
        sleddingImg_.loadFromData(kBrandIcon128Png, sizeof(kBrandIcon128Png), "PNG");
        pendingRebootVer_ = queryPendingRebootVersion();
        reloadAll();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();
        timerId_ = startTimer(timerIntervalMs_);
        QCoreApplication::instance()->installEventFilter(this);
        logLine(QString::fromLatin1("[HK] view v%1 created apps=%2 inbox=%3 sledding=%4x%5 disk_mb=%6 pid=%7")
                .arg(QLatin1String(kRuntimeVersion)).arg(apps_.size()).arg(inbox_.size())
                .arg(sleddingImg_.width()).arg(sleddingImg_.height())
                .arg(formatMb(diskTotal_)).arg(int(getpid())));
    }

    ~HaruKazeView()
    {
        stopZeeLinkKeyTimer();
        stopRawExitTimer();
        if (timerId_) killTimer(timerId_);
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0) {
                terminateApp(apps_[i], false);
            }
        }
        resetFbCache();
    }

    // Returns true when handled inside HaruKaze, false to let firmware exit/fallback run.
    bool handleOperator(KeyOp op)
    {
        if (!isVisible()) return false;
        if (keys_ < 500) {
            ++keys_;
            logLine(QString::fromLatin1("[HK] op=%1 zone=%2 cat=%3 row=%4 m=%5")
                    .arg(int(op)).arg(int(zone_)).arg(cat_).arg(row_).arg(manageIdx_));
        }

        // Foreground GUI app (e.g. KoHaru / Purser) owns the safe area: forward keys over
        // /tmp/hk-<id>.key (U/D/S/L/B/</>). Short Back is handled by the app itself for multi-level
        // navigation; Long Back in handleLongBack() serves as the host force-exit fallback.
        if (forwardToForegroundApp(op)) return true;

        if (op == OpBack || op == OpLeft) {
            if (zone_ == ZoneManage) {
                zone_ = ZoneList;
                manageActions_.clear();
                logLine(QString::fromLatin1(op == OpLeft ? "[HK] left: manage closed -> list"
                                                         : "[HK] manage closed -> list"));
                update();
                return true;
            }
            if (zone_ == ZoneList) {
                zone_ = ZoneCategory;
                notice_.clear();
                logLine(QString::fromLatin1(op == OpLeft ? "[HK] left: list -> category"
                                                         : "[HK] list -> category"));
                update();
                return true;
            }
            if (op == OpLeft) {
                // Physical Left stays on HaruKaze root rather than exiting to cluster.
                logLine(QString::fromLatin1("[HK] left at category root -> stay"));
                return true;
            }
            // At ZoneCategory root: return false so thunk_left calls cave_hkLeft -> exit to cluster.
            logLine(QString::fromLatin1("[HK] category back -> exit"));
            return false;
        }

        if (zone_ == ZoneManage) {
            handleManageKey(op);
        } else if (zone_ == ZoneList) {
            handleListKey(op);
        } else {
            handleCategoryKey(op);
        }
        update();
        return true;
    }

    // Long-press BACK (>=600 ms): terminate any running foreground app cleanly, reset state,
    // and return false so thunk_left_long exits directly to the instrument cluster.
    bool handleLongBack()
    {
        if (!isVisible()) return false;
        if (runningZeeLinkIndex() >= 0) return true;
        if (rawKeyForeground() >= 0) return true;
        // Purser: long BACK is reserved by the vehicle (reverse gear).
        // Ignore the host force-exit; use Settings > Exit Purser instead.
        for (const AppItem& app : apps_) {
            if (app.running && (app.id.contains("purser", Qt::CaseInsensitive) ||
                                app.execPath.contains("purser", Qt::CaseInsensitive))) {
                logLine(QString::fromLatin1("[HK] op=back_long -> ignored (purser)"));
                return true;
            }
        }
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0) {
                terminateApp(apps_[i], false);
            }
        }
        resetFbCache();
        syncTimerRate();
        zone_ = ZoneCategory;
        manageActions_.clear();
        notice_.clear();
        logLine(QString::fromLatin1("[HK] op=back_long -> direct exit"));
        return false;
    }

    void timerEvent(QTimerEvent *event)
    {
        if (event->timerId() == startupPaintTimer_) {
            if (isVisible()) {
                fbNeedFullPaint_ = true;
                // Synchronous repaint: an async update() can be coalesced or
                // delivered after the compositor's first frame grab.  Paint
                // straight through so the opaque safe area is never shown black.
                repaint(rect());
                if (++startupPaintStage_ < kStartupRepaintCount) {
                    return;  // keep the staged timer running
                }
            }
            killTimer(startupPaintTimer_);
            startupPaintTimer_ = 0;
            return;
        }
        if (event->timerId() == keyHoldTimer_) {
            const pid_t target = keyTargetPid_;
            stopZeeLinkKeyTimer();
            if (heldKey_) sendZeeLinkKey(target, heldKey_->hold);
            return;
        }
        if (event->timerId() == rawExitTimer_) {
            const pid_t target = rawExitPid_;
            stopRawExitTimer();
            const int idx = rawKeyForeground();
            if (idx >= 0 && apps_[idx].pid == target) {
                logLine(QString::fromLatin1("[HK] raw-key 5s back hold -> stop %1 pid=%2")
                        .arg(apps_[idx].id).arg(target));
                terminateApp(apps_[idx], false);
                resetFbCache();
                syncTimerRate();
                update();
            }
            return;
        }
        bool changed = false;       // non-FB UI/app-list changes -> full repaint
        bool fbChanged = false;
        for (int i = 0; i < apps_.size(); ++i) {
            if (!apps_[i].running || apps_[i].pid <= 0) continue;
            int st = 0;
            pid_t r = waitpid(apps_[i].pid, &st, WNOHANG);
            const bool reaped = r == apps_[i].pid;
            if (reaped || (r < 0 && errno == ECHILD)) {
                const bool zeeLink = usesZeeLinkIpc(apps_[i].id);
                const bool exitedZero = reaped && WIFEXITED(st) && WEXITSTATUS(st) == 0;
                const bool zeeLinkNoFrame = zeeLink && exitedZero &&
                    fbFrame_ == 0 && !hasPublishedZeeLinkFrame();
                apps_[i].running = false;
                apps_[i].pid = -1;
                apps_[i].exitedOk = exitedZero && !zeeLinkNoFrame;
                apps_[i].exitStatus = zeeLinkNoFrame ? kExitZeeLinkNoFrame :
                    reaped && WIFEXITED(st) ? WEXITSTATUS(st) :
                    reaped && WIFSIGNALED(st) ? -WTERMSIG(st) : -1;
                cleanupAppIpc(apps_[i].id);
                if (zeeLink) setZeeLinkVideoPaint(false);
                resetFbCache();
                logLine(QString::fromLatin1("[HK] app exited %1 status=%2%3")
                        .arg(apps_[i].id).arg(apps_[i].exitStatus)
                        .arg(zeeLinkNoFrame ? QString::fromLatin1(" reason=no-frame") : QString()));
                changed = true;
            }
        }

        syncTimerRate();

        // Game-event sound: Dino writes jump/collision events to a tiny shared
        // sidecar.  The host plays the MP3 bundled in the app's own HKP through
        // the factory local-file player; a stale GUI/MCU sound track is not used.
        const int sfxIdx = rawKeyForeground();
        if (sfxIdx >= 0) {
            const QByteArray sfxApp = apps_[sfxIdx].id.toLocal8Bit();
            char sfxFile[160];
            snprintf(sfxFile, sizeof sfxFile, "/tmp/hk-%s.sfx", sfxApp.constData());
            quint32 sfxSeq = 0;
            const int sfxEvent = readSfxEvent(sfxFile, &sfxSeq);
            if (sfxEvent > 0 &&
                (strncmp(hkSfxLastId, sfxApp.constData(), sizeof hkSfxLastId) != 0 ||
                 sfxSeq != hkSfxLastSeq)) {
                snprintf(hkSfxLastId, sizeof hkSfxLastId, "%s", sfxApp.constData());
                hkSfxLastSeq = sfxSeq;
                playAppSfx(apps_[sfxIdx].appDir, sfxEvent);
            }
        }

        bgAccumMs_ += timerIntervalMs_;
        if (isVisible() && bgAccumMs_ >= 1000) {
            bgAccumMs_ = 0;
            ++telemetryTick_;
            QFile state(QString::fromLatin1(kHaruKazeRoot) + QLatin1String("/run/hkd.state"));
            QString status = QString::fromUtf8("JeeTerm 未连接");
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
                        status = QString::fromUtf8("JeeTerm 接收 %1%").arg(pct);
                } else if (data.contains("\nphase=connected\n")) {
                    status = QString::fromUtf8("JeeTerm 已认证");
                } else if (data.contains("\nphase=received\n")) {
                    status = QString::fromUtf8("JeeTerm 已收包");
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
                reloadAll();
                refreshTelemetry();
                noticeOk_ = true;
                notice_ = !pendingRebootVer_.isEmpty()
                    ? QString::fromUtf8("框架已更新至 v%1，请重启仪表生效").arg(pendingRebootVer_)
                    : QString::fromUtf8("应用列表与收件箱已同步更新");
                logLine(QString::fromLatin1("[HK] live-reload apps=%1 inbox=%2 reboot_ver=%3")
                        .arg(apps_.size()).arg(inbox_.size()).arg(pendingRebootVer_));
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

        const quint32 fbFrame = readForegroundFb(false);
        if (fbFrame != fbFrame_) {
            if (fbFrame_ == 0 && fbFrame)
                logLine(QString::fromLatin1("[HK] hkfb first frame=%1").arg(fbFrame));
            const bool firstOrJump = (fbFrame_ == 0) || (fbFrame > fbFrame_ + 6) ||
                                     !fbDirtyValid_ || (rawKeyForeground() < 0);
            fbFrame_ = fbFrame;
            fbChanged = true;
            if (firstOrJump) {
                fbNeedFullPaint_ = true;
            } else {
                for (int i = 0; i < fbDirtyRects_.size(); ++i) {
                    const QRect &r = fbDirtyRects_.at(i);
                    fbPendingDirty_ += QRect(r.x(), kSafeTop + r.y(), r.width(), r.height());
                }
            }
        }
        // A full-viewport raw-key app can still leave a stale backing patch
        // when the compositor drops or coalesces an early frame.  Repaint the
        // whole safe viewport once per second so static regions self-heal
        // without paying a 60 Hz full-blit cost.  Theme flips and the app's
        // full-frame hold still force immediate full repaints above.
        bool selfHealFull = false;
        const qint64 repaintNowMs = QDateTime::currentMSecsSinceEpoch();
        if (fbMap_ && rawKeyForeground() >= 0 &&
            fbW_ == kScreenW && fbH_ == kSafeH &&
            repaintNowMs - lastFullRepaintMs_ >= 1000) {
            selfHealFull = true;
            lastFullRepaintMs_ = repaintNowMs;
        }
        if (changed || selfHealFull) {
            fbNeedFullPaint_ = true;
            update();
        } else if (fbChanged) {
            ++profFbUpdates_;
            if (fbNeedFullPaint_) {
                update();
            } else if (!fbPendingDirty_.isEmpty()) {
                update(fbPendingDirty_);
            }
        }
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::ApplicationDeactivate ||
            (watched == this && event->type() == QEvent::Hide)) {
            stopZeeLinkKeyTimer();
            heldKey_ = nullptr;
            rawSetReleasePending_ = false;
            rawSetReleaseAtMs_ = 0;
            stopRawExitTimer();
            const int rawIdx = rawKeyForeground();
            if (rawIdx >= 0) sendRawKey(apps_[rawIdx].id, '!');
        }
        if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease)
            return QWidget::eventFilter(watched, event);
        const auto *key = static_cast<QKeyEvent *>(event);
        const int rawIdx = rawKeyForeground();
        if (rawIdx >= 0) {
            const RawKeyDef *rk = nullptr;
            for (const RawKeyDef &cand : kRawKeys) {
                if (cand.qtKey == key->key()) {
                    rk = &cand;
                    break;
                }
            }
            if (rk) {
                if (!key->isAutoRepeat()) {
                    if (event->type() == QEvent::KeyPress) {
                        if (rk->press == 'B') {
                            stopRawExitTimer();
                            rawExitPid_ = apps_[rawIdx].pid;
                            rawExitTimer_ = startTimer(kRawExitHoldMs, Qt::PreciseTimer);
                        }
                        sendRawKey(apps_[rawIdx].id, rk->press);
                    } else if (event->type() == QEvent::KeyRelease) {
                        if (rk->press == 'B') stopRawExitTimer();
                        if (rk->press == 'S') {
                            rawSetReleasePending_ = true;
                            rawSetReleaseAtMs_ = QDateTime::currentMSecsSinceEpoch();
                        }
                        sendRawKey(apps_[rawIdx].id, rk->release);
                    }
                }
                return true;
            }
        }
        const ZeeLinkKey *layout = nullptr;
        for (const ZeeLinkKey &candidate : kZeeLinkKeys) {
            if (candidate.qtKey == key->key()) {
                layout = &candidate;
                break;
            }
        }
        if (!layout)
            return QWidget::eventFilter(watched, event);
        const pid_t target = zeeLinkForeground();
        if (target <= 0 && !heldKey_) return QWidget::eventFilter(watched, event);
        if (!key->isAutoRepeat()) {
            if (event->type() == QEvent::KeyRelease && heldKey_ == layout) {
                const pid_t recipient = keyTargetPid_;
                const qint64 duration = keyElapsed_.elapsed();
                const char action = duration >= layout->holdMs ? layout->hold :
                    layout->hold == 'X' && duration >= kZeeLinkLongPressMs ? 'H' : layout->tap;
                stopZeeLinkKeyTimer();
                heldKey_ = nullptr;
                sendZeeLinkKey(recipient, action);
            } else if (event->type() == QEvent::KeyPress && !heldKey_ && target > 0) {
                heldKey_ = layout;
                keyTargetPid_ = target;
                keyElapsed_.start();
                keyHoldTimer_ = startTimer(layout->holdMs, Qt::PreciseTimer);
            }
        }
        return true;
    }

    void showEvent(QShowEvent *)
    {
        zone_ = ZoneCategory;
        manageActions_.clear();
        notice_.clear();
        pendingRebootVer_ = queryPendingRebootVersion();
        reloadAll();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();
        syncTimerRate();
        fbNeedFullPaint_ = true;
        // Paint synchronously before returning from show(): the AE5i compositor
        // may grab this page's frame immediately after show(), and an opaque
        // widget (WA_OpaquePaintEvent, no auto-fill) has nothing to show until
        // paintEvent actually runs.  update() only queues, which lost the race.
        repaint(rect());
        // A few more staged synchronous paints cover the compositor's subsequent
        // grabs/first anim frame (where the early paint can be discarded/reset).
        // Stops on its own; no key press required.
        startupPaintStage_ = 0;
        if (startupPaintTimer_) killTimer(startupPaintTimer_);
        startupPaintTimer_ = startTimer(kStartupRepaintMs, Qt::PreciseTimer);
    }

    void paintEvent(QPaintEvent *event)
    {
        QElapsedTimer pt;
        pt.start();
        QPainter p(this);
        const qint64 tBegin = pt.nsecsElapsed();

        bool videoAperture = false;
        if (readForegroundFb(true, &videoAperture)) {
            const qint64 tRead = pt.nsecsElapsed();
            if (videoAperture) {
                p.fillRect(0, 0, kScreenW, kSafeTop, Qt::black);
                p.fillRect(0, kSafeBot, kScreenW, kScreenH - kSafeBot, Qt::black);
                // Match EasyConnect's clear composition in the central HKFB viewport.
                p.setCompositionMode(QPainter::CompositionMode_Clear);
                p.fillRect(0, kSafeTop, kScreenW, kSafeH, Qt::transparent);
                return;
            }
            const bool opaqueFastBlit = fbMap_ && (rawKeyForeground() >= 0) &&
                fbW_ == kScreenW && fbH_ == kSafeH;
            const QImage srcImg = opaqueFastBlit
                ? QImage(fbMap_ + 16, fbW_, fbH_, fbW_ * 4, QImage::Format_RGB32)
                : fbCache_;
            if (!srcImg.isNull()) {
                bool fullBlit = fbNeedFullPaint_ || !fbDirtyValid_ || !opaqueFastBlit;
                if (!fullBlit && event && !event->region().isEmpty() &&
                    event->region().boundingRect().contains(rect())) fullBlit = true;
                if (fullBlit) {
                    p.fillRect(0, 0, kScreenW, kSafeTop, Qt::black);
                    p.fillRect(0, kSafeBot, kScreenW, kScreenH - kSafeBot, Qt::black);
                    if (opaqueFastBlit) {
                        p.setCompositionMode(QPainter::CompositionMode_Source);
                    } else {
                        p.fillRect(0, kSafeTop, kScreenW, kSafeH, Qt::black);
                    }
                    p.drawImage(0, kSafeTop, srcImg);
                    fbNeedFullPaint_ = false;
                    fbPendingDirty_ = QRegion();
                } else {
                    // Paint the exact region Qt scheduled (union of all coalesced
                    // dirty rects since the last paint) directly from zero-copy
                    // RGB32 mmap, then subtract it from fbPendingDirty_.
                    const QRegion scheduled = event ? event->region() : QRegion();
                    if (!scheduled.isEmpty()) {
                        const QRect br = scheduled.boundingRect();
                        if (br.top() < kSafeTop)
                            p.fillRect(0, 0, kScreenW, kSafeTop, Qt::black);
                        if (br.bottom() >= kSafeBot)
                            p.fillRect(0, kSafeBot, kScreenW, kScreenH - kSafeBot, Qt::black);
                    }
                    p.setCompositionMode(QPainter::CompositionMode_Source);
                    if (scheduled.isEmpty()) {
                        for (int i = 0; i < fbDirtyRects_.size(); ++i) {
                            const QRect r = fbDirtyRects_.at(i);
                            p.drawImage(QRect(r.x(), kSafeTop + r.y(), r.width(), r.height()),
                                        srcImg, r);
                        }
                        fbPendingDirty_ = QRegion();
                    } else {
                        const QRegion safe(0, kSafeTop, kScreenW, kSafeH);
                        const QVector<QRect> sq = scheduled.intersected(safe).rects();
                        for (int i = 0; i < sq.size(); ++i) {
                            const QRect &wr = sq.at(i);
                            const QRect src(wr.x(), wr.y() - kSafeTop,
                                            wr.width(), wr.height());
                            p.drawImage(wr, srcImg, src);
                        }
                        fbPendingDirty_ -= scheduled;
                    }
                }
                const qint64 tDraw = pt.nsecsElapsed();
                if (!profWindow_.isValid()) profWindow_.start();
                ++profPaints_;
                profBeginNs_ += tBegin;
                profReadNs_ += (tRead - tBegin);
                profDrawNs_ += (tDraw - tRead);
                if (profPaints_ >= 60) {
                    const qint64 winMs = profWindow_.restart();
                    logLine(QString::fromLatin1("[HK] prof paints=%1 upd=%2 ms=%3 begin_us=%4 read_us=%5 draw_us=%6 full=%7")
                            .arg(profPaints_).arg(profFbUpdates_).arg(winMs)
                            .arg(profBeginNs_ / (profPaints_ * 1000))
                            .arg(profReadNs_ / (profPaints_ * 1000))
                            .arg(profDrawNs_ / (profPaints_ * 1000))
                            .arg(int(fullBlit)));
                    profPaints_ = 0;
                    profFbUpdates_ = 0;
                    profBeginNs_ = 0;
                    profReadNs_ = 0;
                    profDrawNs_ = 0;
                }
                return;
            }
        }

        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);

        // Full black backing masks host-shell widgets while keeping [0..93] & [551..599] pure black.
        p.fillRect(rect(), QColor(0, 0, 0));

        const QString fontFamily = QString::fromUtf8("Alibaba PuHuiTi");
        const QFont titleFont(fontFamily, 22);
        const QFont midFont(fontFamily, 17);
        const QFont smallFont(fontFamily, 14);
        const QFont bodyFont(fontFamily, 13);
        const QFont hintFont(fontFamily, 12);
        const QColor sakura(235, 128, 158);

        // Safe-area frame lines (strictly within y = [94..550]).
        p.setPen(QColor(72, 74, 82));
        p.drawLine(0, kSafeTop, kListEnd, kSafeTop);
        p.drawLine(0, kSafeBot, kListEnd, kSafeBot);
        p.drawLine(kRailW, kSafeTop, kRailW, kSafeBot);

        p.drawImage(QRect(12, kSafeTop + 8, 32, 32), brandImg_);
        p.setPen(Qt::white);
        p.setFont(midFont);
        p.drawText(QRect(52, kSafeTop + 6, kRailW - 60, 36),
                   Qt::AlignLeft | Qt::AlignVCenter, QString::fromLatin1("HaruKaze"));
        p.setFont(hintFont);
        if (!pendingRebootVer_.isEmpty() && linkStatus_.startsWith(QString::fromUtf8("待重启"))) {
            p.setPen(QColor(255, 204, 77));
        } else {
            p.setPen(Qt::white);
        }
        p.drawText(QRect(12, kSafeTop + 42, kRailW - 24, 24),
                   Qt::AlignLeft | Qt::AlignVCenter, linkStatus_);

        p.setFont(midFont);
        const QFontMetrics fmMid(midFont);
        const int firstCategory = qMax(0, cat_ - 5);
        for (int i = firstCategory; i < catIds_.size() && i < firstCategory + 6; ++i) {
            const int itemTop = kSafeTop + 71 + (i - firstCategory) * 54;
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

        // 2. Middle List (Installed Apps or Inbox Packages, x = 216..616, y = 94..550)
        const QString curCat = catIds_.value(cat_);
        const bool isInbox = (curCat == QLatin1String("inbox"));
        const int totalVis = itemCountForCat(curCat);
        const bool inboxOverviewMode = isInbox && (zone_ == ZoneCategory || inbox_.isEmpty());

        p.setFont(smallFont);
        p.setPen(QColor(148, 150, 158));
        const int hdrTop = kSafeTop + 6;
        p.drawText(QRect(kRailW + 22, hdrTop, 36, 26), Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromLatin1("#"));
        p.drawText(QRect(kRailW + 64, hdrTop, 210, 26), Qt::AlignLeft | Qt::AlignVCenter,
                   isInbox ? QString::fromUtf8("安装包 (inbox)") : QString::fromUtf8("应用列表"));
        p.drawText(QRect(kListEnd - 124, hdrTop, 112, 26), Qt::AlignRight | Qt::AlignVCenter,
                   (!inboxOverviewMode && totalVis > kMaxVisibleRows)
                       ? QString::fromLatin1("%1/%2").arg(row_ + 1).arg(totalVis)
                       : QString::fromUtf8("状态"));

        if (totalVis == 0) {
            p.setFont(midFont);
            p.setPen(QColor(138, 140, 148));
            p.drawText(QRect(kRailW + 24, kSafeTop + 56, kListEnd - kRailW - 36, 44),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       isInbox ? QString::fromUtf8("（收件箱暂无 .hkp 安装包）")
                               : QString::fromUtf8("（该分类暂无已安装应用）"));
        } else {
            int firstRow = 0;
            if (!inboxOverviewMode && totalVis > kMaxVisibleRows) {
                firstRow = row_ - (kMaxVisibleRows / 2);
                if (firstRow < 0) firstRow = 0;
                if (firstRow > totalVis - kMaxVisibleRows)
                    firstRow = totalVis - kMaxVisibleRows;
            }
            const int endRow = qMin(totalVis, firstRow + kMaxVisibleRows);

            QList<int> catAppIndices;
            if (!isInbox) {
                for (int i = 0; i < apps_.size(); ++i)
                    if (apps_[i].category == curCat) catAppIndices.append(i);
            }

            for (int visIdx = firstRow; visIdx < endRow; ++visIdx) {
                const int slot = visIdx - firstRow;
                const int rowTop = kSafeTop + 38 + slot * 54;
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
                        if (app.exitStatus == kExitZeeLinkNoFrame)
                            stText = QString::fromUtf8("未进入画面");
                        else
                            stText = app.exitedOk ? QString::fromUtf8("已完成")
                                                  : QString::fromUtf8("异常(%1)").arg(app.exitStatus);
                    }
                }

                p.setFont(midFont);
                p.drawText(QRect(kRailW + 24, rowTop, 36, 46),
                           Qt::AlignLeft | Qt::AlignVCenter, QString::number(visIdx + 1));
                const QString elided = fmMid.elidedText(rowName, Qt::ElideRight, 214);
                p.drawText(QRect(kRailW + 64, rowTop, 218, 46),
                           Qt::AlignLeft | Qt::AlignVCenter, elided);

                if (!stText.isEmpty()) {
                    p.setFont(smallFont);
                    if (!activeFocus) {
                        if (stText == QString::fromUtf8("待重启") || stText == QString::fromUtf8("框架更新"))
                            p.setPen(QColor(255, 204, 77));
                        else
                            p.setPen(QColor(170, 174, 184));
                    }
                    p.drawText(QRect(kListEnd - 120, rowTop, 108, 46),
                               Qt::AlignRight | Qt::AlignVCenter, stText);
                }
            }
        }

        // 3. Right Application Info / Management / Inbox Overview Card (x = 624..1012, y = 94..550)
        const QRect cardRect(kCardX, kSafeTop, kCardW, kSafeH);
        if (inboxOverviewMode && zone_ != ZoneManage) {
            paintInboxOverviewCard(p, cardRect, titleFont, bodyFont, hintFont);
            return;
        }

        if (zone_ != ZoneManage && paintApplicationTheme(p, cardRect, isInbox, bodyFont))
            return;

        QPainterPath cardPath;
        cardPath.addRoundedRect(QRectF(cardRect), 10.0, 10.0);
        p.fillPath(cardPath, QColor(255, 255, 255));

        if (zone_ == ZoneManage) {
            paintManageCard(p, titleFont, midFont, bodyFont, hintFont, sakura);
        } else {
            paintDetailCard(p, isInbox, titleFont, bodyFont, hintFont, sakura);
        }
    }

private:
    void unmapFb()
    {
        if (fbMap_) {
            ::munmap(const_cast<uchar *>(fbMap_), fbMapSize_);
            fbMap_ = nullptr;
            fbMapSize_ = 0;
            fbMapId_.clear();
            fbMapPid_ = -1;
        }
    }

    void unmapDirty()
    {
        if (dirtyMap_) {
            ::munmap(const_cast<DirtyShm *>(dirtyMap_), dirtyMapSize_);
            dirtyMap_ = nullptr;
            dirtyMapSize_ = 0;
            dirtyMapId_.clear();
            dirtyMapPid_ = -1;
        }
    }

    // Release cached QImage and mmap mappings immediately on app exit to return ~1.86 MB RAM to the 50 MB budget.
    void resetFbCache()
    {
        unmapFb();
        unmapDirty();
        fbFrame_ = 0;
        fbCacheFrame_ = 0;
        fbW_ = 0;
        fbH_ = 0;
        fbDirtyValid_ = false;
        fbDirtyRects_.clear();
        fbNeedFullPaint_ = true;
        fbPendingDirty_ = QRegion();
        fbCache_ = QImage();
    }

    // Opt-in fast HKFB polling.  A raw-key app writes /tmp/hk-<id>.fps60 on
    // launch and removes it on exit; other apps keep the 33 ms default.
    bool foregroundFps60() const
    {
        const int i = rawKeyForeground();
        if (i < 0) return false;
        return QFile::exists(QString::fromLatin1("/tmp/hk-%1.fps60").arg(appIpcId(apps_[i].id)));
    }

    void syncTimerRate()
    {
        bool anyRunning = false;
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0) {
                anyRunning = true;
                break;
            }
        }
        const bool fps60 = foregroundFps60();
        const int target = fps60 ? kFps60TimerMs
                         : (rawKeyForeground() >= 0) ? kRawKeyTimerMs
                         : (anyRunning ? kActiveTimerMs : kIdleTimerMs);
        if (target != timerIntervalMs_) {
            if (timerId_) killTimer(timerId_);
            timerIntervalMs_ = target;
            timerId_ = startTimer(timerIntervalMs_);
            logLine(QString::fromLatin1("[HK] timer interval=%1ms fps60=%2")
                    .arg(timerIntervalMs_).arg(int(fps60)));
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

        // 1. Material Icons "Sledding" logo (112x112)
        const QRect logoRect(kCardX + (kCardW - 112) / 2, kSafeTop + 18, 112, 112);
        if (!sleddingImg_.isNull()) {
            p.drawImage(logoRect, sleddingImg_);
        }

        // 2. Title & subtitle
        p.setFont(titleFont);
        p.setPen(QColor(255, 255, 255));
        p.drawText(QRect(kCardX + 16, kSafeTop + 134, kCardW - 32, 34),
                   Qt::AlignHCenter | Qt::AlignVCenter,
                   QString::fromUtf8("应用安装"));

        p.setFont(hintFont);
        p.setPen(QColor(186, 190, 200));
        p.drawText(QRect(kCardX + 16, kSafeTop + 168, kCardW - 32, 22),
                   Qt::AlignHCenter | Qt::AlignVCenter,
                   QString::fromUtf8("HaruKaze v%1 · 收件箱 %2 项")
                       .arg(QLatin1String(kRuntimeVersion)).arg(inbox_.size()));

        // 3. Disk usage panel (userdata statvfs)
        const QRect diskBox(kCardX + 20, kSafeTop + 198, kCardW - 40, 76);
        QPainterPath diskPath;
        diskPath.addRoundedRect(QRectF(diskBox), 8.0, 8.0);
        p.fillPath(diskPath, QColor(18, 20, 26));
        p.setPen(QPen(QColor(96, 100, 112), 1.0));
        p.drawPath(diskPath);

        int pct = 0;
        if (diskTotal_ > 0) {
            pct = static_cast<int>((diskUsed_ * 100ULL + diskTotal_ / 2ULL) / diskTotal_);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
        }
        p.setFont(bodyFont);
        p.setPen(QColor(255, 255, 255));
        p.drawText(QRect(diskBox.left() + 14, diskBox.top() + 8, 130, 22),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromUtf8("磁盘空间"));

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
            int fillW = static_cast<int>((static_cast<double>(diskUsed_) / static_cast<double>(diskTotal_))
                                         * barTrack.width());
            if (fillW < 6) fillW = 6;
            if (fillW > barTrack.width()) fillW = barTrack.width();
            QPainterPath fillPath;
            fillPath.addRoundedRect(QRectF(barTrack.left(), barTrack.top(), fillW, barTrack.height()), 4.0, 4.0);
            p.fillPath(fillPath, pct >= 85 ? QColor(235, 76, 92) : QColor(255, 255, 255));
        }

        p.setFont(hintFont);
        p.setPen(QColor(174, 180, 192));
        const QString availLine = diskTotal_ > 0
            ? QString::fromUtf8("可用 %1 MB（占用 %2%）").arg(formatMb(diskAvail_)).arg(pct)
            : QString::fromUtf8("等待文件系统就绪");
        p.drawText(QRect(diskBox.left() + 14, diskBox.top() + 48, diskBox.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter, availLine);

        // 4. Wi-Fi Direct connection prompt panel
        const QRect wifiBox(kCardX + 20, kSafeTop + 284, kCardW - 40, 86);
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
                   QString::fromUtf8("手机连上车机 P2P 后由 JeeTerm 推送 .hkp"));

        p.setPen(QColor(170, 178, 192));
        p.drawText(QRect(wifiBox.left() + 14, wifiBox.top() + 56, wifiBox.width() - 28, 22),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromUtf8("专有通道：%1:%2（避开 SSH 22）").arg(p2pIp_).arg(int(kHkdPort)));

        // 5. Status / pending-reboot notice banner (dark-mode palette)
        const QString effNotice = !notice_.isEmpty()
            ? notice_
            : (!pendingRebootVer_.isEmpty()
                   ? QString::fromUtf8("框架更新 v%1 已就绪，请重启仪表应用更改").arg(pendingRebootVer_)
                   : QString());
        if (!effNotice.isEmpty()) {
            const bool isPendingHint = notice_.isEmpty() && !pendingRebootVer_.isEmpty();
            const QRect banner(kCardX + 20, kSafeBot - 70, kCardW - 40, 26);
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
            const QFontMetrics fmHint(hintFont);
            p.drawText(QRect(banner.left() + 10, banner.top(), banner.width() - 20, banner.height()),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       fmHint.elidedText(effNotice, Qt::ElideRight, banner.width() - 20));
        }

        // 6. Bottom operation hint
        p.setFont(hintFont);
        p.setPen(QColor(232, 234, 240));
        const QString footer = inbox_.isEmpty()
            ? QString::fromUtf8("等待无线推送 .hkp  Back返回仪表")
            : QString::fromUtf8("按下Set选择收件箱安装包  Back返回仪表");
        p.drawText(QRect(kCardX + 18, kSafeBot - 34, kCardW - 36, 24),
                   Qt::AlignLeft | Qt::AlignVCenter, footer);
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
                QFont monoFont(QString::fromUtf8("Alibaba PuHuiTi"),
                               iconRect.width() >= 120 ? 44 : 20);
                p.setFont(monoFont);
                p.setPen(QColor(255, 255, 255));
                p.drawText(iconRect, Qt::AlignCenter, fallbackTitle.left(1).toUpper());
            }
        }
    }

    QString detailNotice() const
    {
        return !notice_.isEmpty()
            ? notice_
            : (!pendingRebootVer_.isEmpty()
                   ? QString::fromUtf8("框架已更新至 v%1，请重启仪表应用更改").arg(pendingRebootVer_)
                   : QString());
    }

    QString detailFooter(bool isInbox) const
    {
        QString footer;
        if (zone_ == ZoneCategory) {
            footer = QString::fromUtf8("按下Set进入列表  Back返回仪表");
        } else if (isInbox) {
            const bool selRuntime = (row_ >= 0 && row_ < inbox_.size() && isRuntimePkg(inbox_.at(row_)));
            footer = selRuntime
                ? QString::fromUtf8("按下Set更新框架  长按Set管理  Back返回分类")
                : QString::fromUtf8("按下Set安装应用  长按Set管理  Back返回分类");
        } else {
            footer = QString::fromUtf8("按下Set进入  长按Set管理");
        }
        return footer;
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
        if (!notice_.isEmpty() && !noticeOk_) {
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
        const QRect iconRect(kCardX + (kCardW - 160) / 2, kSafeTop + 28, 160, 160);
        const QFontMetrics fmTitle(titleFont);

        if (isInbox) {
            if (row_ >= 0 && row_ < inbox_.size()) {
                const InboxPkg &pkg = inbox_.at(row_);
                const bool isRuntime = isRuntimePkg(pkg);
                paintAppIcon(p, iconRect, 28.0,
                             pkg.iconImg.isNull() && isRuntime ? brandImg_ : pkg.iconImg,
                             pkg.name, sakura);

                p.setFont(titleFont);
                p.setPen(QColor(0, 0, 0));
                p.drawText(QRect(kCardX + 16, kSafeTop + 202, kCardW - 32, 38),
                           Qt::AlignHCenter | Qt::AlignVCenter,
                           fmTitle.elidedText(pkg.name, Qt::ElideRight, kCardW - 32));

                p.setFont(bodyFont);
                p.setPen(QColor(34, 34, 34));
                const QString desc = !pkg.description.isEmpty()
                    ? pkg.description
                    : (isRuntime
                           ? QString::fromUtf8("HaruKaze 运行时框架更新包（当前运行 v%1，安装后重启仪表生效）")
                                 .arg(QLatin1String(kRuntimeVersion))
                           : QString::fromUtf8("待安装应用包：%1").arg(pkg.fileName));
                p.drawText(QRect(kCardX + 24, kSafeTop + 248, kCardW - 48, 52),
                           Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, desc);

                const QString verLine = isRuntime
                    ? QString::fromUtf8("目标版本: v%1 · 当前运行: v%2")
                          .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version)
                          .arg(QLatin1String(kRuntimeVersion))
                    : QString::fromUtf8("Version: %1 · %2")
                          .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version)
                          .arg(categoryDisplayName(pkg.category));
                p.drawText(QRect(kCardX + 20, kSafeTop + 304, kCardW - 40, 24),
                           Qt::AlignHCenter | Qt::AlignVCenter, verLine);

                p.setFont(hintFont);
                p.setPen(QColor(110, 112, 120));
                p.drawText(QRect(kCardX + 20, kSafeTop + 330, kCardW - 40, 22),
                           Qt::AlignHCenter | Qt::AlignVCenter, pkg.fileName);
            }
        } else {
            const int selIdx = selectedApp();
            if (selIdx >= 0) {
                const AppItem &app = apps_.at(selIdx);
                paintAppIcon(p, iconRect, 28.0, app.iconImg, app.name, sakura);

                p.setFont(titleFont);
                p.setPen(QColor(0, 0, 0));
                p.drawText(QRect(kCardX + 16, kSafeTop + 202, kCardW - 32, 38),
                           Qt::AlignHCenter | Qt::AlignVCenter,
                           fmTitle.elidedText(app.name, Qt::ElideRight, kCardW - 32));

                p.setFont(bodyFont);
                p.setPen(QColor(34, 34, 34));
                const QString desc = app.description.isEmpty()
                    ? QString::fromUtf8("暂无应用说明")
                    : app.description;
                p.drawText(QRect(kCardX + 24, kSafeTop + 248, kCardW - 48, 52),
                           Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, desc);

                const QString verText = QString::fromLatin1("Version: %1")
                    .arg(app.version.isEmpty() ? QString::fromLatin1("1.0") : app.version);
                p.drawText(QRect(kCardX + 24, kSafeTop + 304, kCardW - 48, 24),
                           Qt::AlignHCenter | Qt::AlignVCenter, verText);

                if (app.running || app.launched) {
                    p.setFont(hintFont);
                    if (app.running) {
                        p.setPen(QColor(16, 124, 65));
                        p.drawText(QRect(kCardX + 20, kSafeTop + 334, kCardW - 40, 22),
                                   Qt::AlignHCenter | Qt::AlignVCenter,
                                   QString::fromUtf8("正在运行 (PID %1)").arg(app.pid));
                    } else if (app.exitStatus == kExitZeeLinkNoFrame) {
                        p.setPen(QColor(200, 40, 40));
                        p.drawText(QRect(kCardX + 20, kSafeTop + 334, kCardW - 40, 22),
                                   Qt::AlignHCenter | Qt::AlignVCenter,
                                   QString::fromUtf8("未进入画面，请检查 ZeeLink 诊断日志"));
                    } else if (app.exitedOk) {
                        p.setPen(QColor(16, 124, 65));
                        p.drawText(QRect(kCardX + 20, kSafeTop + 334, kCardW - 40, 22),
                                   Qt::AlignHCenter | Qt::AlignVCenter,
                                   QString::fromUtf8("上次运行完成 (退出码 0)"));
                    } else {
                        p.setPen(QColor(200, 40, 40));
                        p.drawText(QRect(kCardX + 20, kSafeTop + 334, kCardW - 40, 22),
                                   Qt::AlignHCenter | Qt::AlignVCenter,
                                   QString::fromUtf8("上次运行异常 (退出码 %1)").arg(app.exitStatus));
                    }
                }
            } else {
                paintAppIcon(p, iconRect, 28.0, QImage(), QString::fromLatin1("H"), sakura);
                p.setFont(titleFont);
                p.setPen(QColor(0, 0, 0));
                p.drawText(QRect(kCardX + 16, kSafeTop + 202, kCardW - 32, 38),
                           Qt::AlignHCenter | Qt::AlignVCenter,
                           QString::fromLatin1("HaruKaze v") + QLatin1String(kRuntimeVersion));
                p.setFont(bodyFont);
                p.setPen(QColor(100, 100, 106));
                p.drawText(QRect(kCardX + 24, kSafeTop + 252, kCardW - 48, 52),
                           Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap,
                           QString::fromUtf8("当前分类暂无已安装应用，可前往「应用安装」推送或安装 .hkp 包。"));
            }
        }

        const QString effNotice = detailNotice();
        if (!effNotice.isEmpty()) {
            const bool isPendingHint = notice_.isEmpty() && !pendingRebootVer_.isEmpty();
            const QRect banner(kCardX + 20, kSafeBot - 72, kCardW - 40, 28);
            QPainterPath bp;
            bp.addRoundedRect(QRectF(banner), 6.0, 6.0);
            if (isPendingHint) {
                p.fillPath(bp, QColor(254, 243, 199));
                p.setPen(QColor(146, 64, 14));
            } else {
                p.fillPath(bp, noticeOk_ ? QColor(232, 247, 238) : QColor(253, 236, 238));
                p.setPen(noticeOk_ ? QColor(16, 118, 60) : QColor(196, 36, 48));
            }
            p.setFont(hintFont);
            const QFontMetrics fmHint(hintFont);
            p.drawText(QRect(banner.left() + 10, banner.top(), banner.width() - 20, banner.height()),
                       Qt::AlignHCenter | Qt::AlignVCenter,
                       fmHint.elidedText(effNotice, Qt::ElideRight, banner.width() - 20));
        }

        p.setFont(hintFont);
        p.setPen(QColor(24, 24, 28));
        p.drawText(QRect(kCardX + 18, kSafeBot - 34, kCardW - 36, 24),
                   Qt::AlignLeft | Qt::AlignVCenter, detailFooter(isInbox));
    }

    void paintManageCard(QPainter &p, const QFont &titleFont, const QFont &midFont,
                         const QFont &bodyFont, const QFont &hintFont, const QColor &sakura)
    {
        const bool isInbox = (catIds_.value(cat_) == QLatin1String("inbox"));
        QImage icon;
        QString title, sub;
        if (isInbox && row_ >= 0 && row_ < inbox_.size()) {
            const InboxPkg &pkg = inbox_.at(row_);
            icon = (pkg.iconImg.isNull() && isRuntimePkg(pkg)) ? brandImg_ : pkg.iconImg;
            title = pkg.name;
            sub = (isRuntimePkg(pkg) ? QString::fromUtf8("框架更新管理 · Version %1")
                                     : QString::fromUtf8("安装包管理 · Version %1"))
                      .arg(pkg.version.isEmpty() ? QString::fromLatin1("-") : pkg.version);
        } else {
            const int idx = selectedApp();
            if (idx >= 0) {
                const AppItem &app = apps_.at(idx);
                icon = app.iconImg;
                title = app.name;
                sub = QString::fromUtf8("应用管理 · Version %1").arg(app.version.isEmpty() ? QString::fromLatin1("1.0") : app.version);
            }
        }

        paintAppIcon(p, QRect(kCardX + 24, kSafeTop + 20, 56, 56), 12.0, icon, title, sakura);
        p.setFont(titleFont);
        p.setPen(QColor(0, 0, 0));
        const QFontMetrics fmTitle(titleFont);
        p.drawText(QRect(kCardX + 94, kSafeTop + 18, kCardW - 114, 34),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   fmTitle.elidedText(title, Qt::ElideRight, kCardW - 114));
        p.setFont(bodyFont);
        p.setPen(QColor(100, 102, 110));
        p.drawText(QRect(kCardX + 94, kSafeTop + 52, kCardW - 114, 24),
                   Qt::AlignLeft | Qt::AlignVCenter, sub);

        p.setPen(QColor(226, 228, 234));
        p.drawLine(kCardX + 20, kSafeTop + 92, kCardX + kCardW - 20, kSafeTop + 92);

        p.setFont(midFont);
        for (int i = 0; i < manageActions_.size(); ++i) {
            const ManageOption &opt = manageActions_.at(i);
            const QRect btn(kCardX + 24, kSafeTop + 112 + i * 58, kCardW - 48, 48);
            const bool sel = (i == manageIdx_);
            QPainterPath bp;
            bp.addRoundedRect(QRectF(btn), 8.0, 8.0);
            if (sel) {
                p.fillPath(bp, opt.destructive ? QColor(214, 48, 62) : QColor(24, 26, 34));
                if (!opt.destructive)
                    p.fillRect(QRect(btn.left(), btn.top() + 10, 5, btn.height() - 20), sakura);
                p.setPen(QColor(255, 255, 255));
            } else {
                p.fillPath(bp, QColor(242, 243, 247));
                p.setPen(opt.destructive ? QColor(196, 38, 52) : QColor(28, 30, 36));
            }
            p.drawText(QRect(btn.left() + 18, btn.top(), btn.width() - 36, btn.height()),
                       Qt::AlignLeft | Qt::AlignVCenter, opt.label);
        }

        p.setFont(hintFont);
        p.setPen(QColor(60, 62, 70));
        p.drawText(QRect(kCardX + 18, kSafeBot - 34, kCardW - 36, 24),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::fromUtf8("上/下选择  按下Set确认  Back取消"));
    }

    bool isRuntimePkg(const InboxPkg &pkg) const
    {
        return pkg.kind == QLatin1String("runtime") && pkg.id == QLatin1String(kRuntimeId);
    }

    QString inboxStatusLabel(const InboxPkg &pkg) const
    {
        if (!pkg.valid) return QString::fromUtf8("格式无效");
        if (isRuntimePkg(pkg)) {
            if (!pendingRebootVer_.isEmpty() && pendingRebootVer_ == pkg.version)
                return QString::fromUtf8("待重启");
            if (pkg.version == QLatin1String(kRuntimeVersion) && pendingRebootVer_.isEmpty())
                return QString::fromUtf8("当前版本");
            return QString::fromUtf8("框架更新");
        }
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].id == pkg.id) {
                if (apps_[i].version == pkg.version) return QString::fromUtf8("已安装");
                return QString::fromUtf8("可升级");
            }
        }
        return QString::fromUtf8("待安装");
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
            if (inbox_[i].valid && inbox_[i].id == appId)
                return inbox_[i].filePath;
        }
        return QString();
    }

    void refreshTelemetry()
    {
        queryUserdataDisk(diskTotal_, diskUsed_, diskAvail_);
        queryWifiDirectEndpoint(p2pIp_, p2pIface_);
    }

    void reloadAll()
    {
        const QString prevCatId = catIds_.value(cat_);
        loadManifest();
        scanInbox();

        // Build ordered category rail: canonical populated categories (always keeping tools), plus inbox.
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
            if (found >= 0) {
                cat_ = found;
            } else {
                cat_ = 0;
                row_ = 0;
                zone_ = ZoneCategory;
                manageActions_.clear();
            }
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
        // A remote update can replace the manifest entry while its receiver
        // still owns the shared FIFO, framebuffer and Bluetooth session.
        for (AppItem &app : old) {
            if (app.running && usesZeeLinkIpc(app.id)) terminateApp(app, false);
        }
    }

    void scanInbox()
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
            inspectPackageArchive(pkg);
            inbox_.append(pkg);
        }
    }

    void handleCategoryKey(KeyOp op)
    {
        if (catIds_.isEmpty()) return;
        if (op == OpUp) {
            cat_ = (cat_ + catIds_.size() - 1) % catIds_.size();
            row_ = 0;
            notice_.clear();
            if (catIds_.value(cat_) == QLatin1String("inbox")) refreshTelemetry();
        } else if (op == OpDown) {
            cat_ = (cat_ + 1) % catIds_.size();
            row_ = 0;
            notice_.clear();
            if (catIds_.value(cat_) == QLatin1String("inbox")) refreshTelemetry();
        } else if (op == OpSet || op == OpSetLong || op == OpRight) {
            if (catIds_.value(cat_) == QLatin1String("inbox")) {
                scanInbox();
                refreshTelemetry();
            }
            const int vis = itemCountForCat(catIds_.value(cat_));
            if (vis > 0) {
                row_ = 0;
                zone_ = ZoneList;
                notice_.clear();
                logLine(QString::fromLatin1("[HK] enter list cat=%1 items=%2")
                        .arg(catIds_.value(cat_)).arg(vis));
                if (op == OpSetLong) openManageMenu();
            } else {
                noticeOk_ = false;
                notice_ = catIds_.value(cat_) == QLatin1String("inbox")
                    ? QString::fromUtf8("收件箱暂无 .hkp 安装包，请通过 JeeTerm 推送")
                    : QString::fromUtf8("当前分类暂无可操作条目");
            }
        }
    }

    void handleListKey(KeyOp op)
    {
        const QString curCat = catIds_.value(cat_);
        const int vis = itemCountForCat(curCat);
        if (vis <= 0) {
            zone_ = ZoneCategory;
            return;
        }
        if (op == OpUp) {
            row_ = (row_ + vis - 1) % vis;
            notice_.clear();
        } else if (op == OpDown) {
            row_ = (row_ + 1) % vis;
            notice_.clear();
        } else if (op == OpSet) {
            if (curCat == QLatin1String("inbox")) {
                installInboxRow(row_, false);
            } else {
                launchSelected();
            }
        } else if (op == OpSetLong || op == OpRight) {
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
            const InboxPkg &pkg = inbox_.at(row_);
            const QString st = inboxStatusLabel(pkg);
            if (pkg.valid) {
                if (isRuntimePkg(pkg)) {
                    manageActions_.append(ManageOption(
                        ActInstallPkg,
                        (st == QString::fromUtf8("当前版本") || st == QString::fromUtf8("待重启"))
                            ? QString::fromUtf8("强制重装框架更新包")
                            : QString::fromUtf8("安装框架更新包")));
                } else {
                    manageActions_.append(ManageOption(
                        ActInstallPkg,
                        st == QString::fromUtf8("已安装")
                            ? QString::fromUtf8("重新安装应用包")
                            : QString::fromUtf8("安装此应用包")));
                }
            }
            manageActions_.append(ManageOption(ActDeletePkg, QString::fromUtf8("删除收件箱安装包"), true));
            manageActions_.append(ManageOption(ActCancel, QString::fromUtf8("取消返回")));
            zone_ = ZoneManage;
            logLine(QString::fromLatin1("[HK] manage open kind=pkg file=%1").arg(pkg.fileName));
        } else {
            const int idx = selectedApp();
            if (idx < 0) return;
            const AppItem &app = apps_.at(idx);
            if (app.running) {
                manageActions_.append(ManageOption(ActStop, QString::fromUtf8("终止正在运行的进程")));
            } else {
                manageActions_.append(ManageOption(ActLaunch, QString::fromUtf8("启动应用")));
            }
            if (!findMatchingInboxPkg(app.id).isEmpty()) {
                manageActions_.append(ManageOption(ActReinstallApp, QString::fromUtf8("从收件箱重新安装")));
            }
            manageActions_.append(ManageOption(ActUninstallApp, QString::fromUtf8("卸载应用"), true));
            manageActions_.append(ManageOption(ActCancel, QString::fromUtf8("取消返回")));
            zone_ = ZoneManage;
            logLine(QString::fromLatin1("[HK] manage open kind=app id=%1").arg(app.id));
        }
    }

    void handleManageKey(KeyOp op)
    {
        if (manageActions_.isEmpty()) {
            zone_ = ZoneList;
            return;
        }
        if (op == OpUp) {
            manageIdx_ = (manageIdx_ + manageActions_.size() - 1) % manageActions_.size();
            return;
        }
        if (op == OpDown) {
            manageIdx_ = (manageIdx_ + 1) % manageActions_.size();
            return;
        }
        if (op != OpSet && op != OpSetLong) return;

        const ManageActionKind act = manageActions_.at(manageIdx_).kind;
        zone_ = ZoneList;
        manageActions_.clear();

        if (act == ActCancel) {
            return;
        } else if (act == ActLaunch) {
            launchSelected();
        } else if (act == ActStop) {
            stopSelectedApp();
        } else if (act == ActInstallPkg) {
            installInboxRow(row_, true);
        } else if (act == ActReinstallApp) {
            const int idx = selectedApp();
            if (idx >= 0) {
                const QString pkgPath = findMatchingInboxPkg(apps_[idx].id);
                if (!pkgPath.isEmpty()) installPackagePath(pkgPath, true);
            }
        } else if (act == ActUninstallApp) {
            uninstallSelectedApp();
        } else if (act == ActDeletePkg) {
            deleteInboxRow(row_);
        }
    }

    void installInboxRow(int r, bool force)
    {
        if (r < 0 || r >= inbox_.size()) return;
        const InboxPkg pkg = inbox_.at(r);
        if (!pkg.valid) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("安装包清单无效，无法安装");
            return;
        }
        const QString st = inboxStatusLabel(pkg);
        const bool alreadySame = (st == QString::fromUtf8("已安装") ||
                                  st == QString::fromUtf8("当前版本") ||
                                  st == QString::fromUtf8("待重启"));
        installPackagePath(pkg.filePath, force || alreadySame);
    }

    void installPackagePath(const QString &pkgPath, bool force)
    {
        QString out;
        const int rc = force
            ? runInstallerCmd(QString::fromLatin1("--force"), pkgPath, out)
            : runInstallerCmd(pkgPath, QString(), out);
        logLine(QString::fromLatin1("[HK] install path=%1 force=%2 rc=%3 out=%4")
                .arg(pkgPath).arg(int(force)).arg(rc).arg(out));
        pendingRebootVer_ = queryPendingRebootVersion();
        reloadAll();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();
        bool hasIcon = false;
        for (int i = 0; i < apps_.size(); ++i) {
            if (out.contains(apps_[i].id) && !apps_[i].iconImg.isNull())
                hasIcon = true;
        }
        logLine(QString::fromLatin1("[HK] post-install apps=%1 icon_loaded=%2 reboot_ver=%3")
                .arg(apps_.size()).arg(int(hasIcon)).arg(pendingRebootVer_));
        if (rc == 0) {
            noticeOk_ = true;
            if (out.startsWith(QLatin1String("OK runtime ")) && !pendingRebootVer_.isEmpty()) {
                notice_ = QString::fromUtf8("框架已更新至 v%1，请重启仪表以应用更改").arg(pendingRebootVer_);
            } else {
                notice_ = QString::fromUtf8("安装成功：%1").arg(out.section(QLatin1Char('\n'), 0, 0));
            }
        } else {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("安装失败 (%1)").arg(out.section(QLatin1Char('\n'), 0, 0));
        }
    }

    void terminateApp(AppItem &app, bool setNotice)
    {
        if (!app.running || app.pid <= 0) return;
        const pid_t pid = app.pid;
        const bool zeeLink = usesZeeLinkIpc(app.id);
        // The ZeeLink launcher shuts down its receiver via its private socket.
        // Let that receiver close the RFCOMM session before forcing the group.
        if (!zeeLink) ::kill(-pid, SIGTERM);
        ::kill(pid, SIGTERM);
        int st = 0;
        bool reaped = false;
        const int graceMs = zeeLink ? kZeeLinkStopGraceMs : 200;
        for (int elapsed = 0; elapsed < graceMs; elapsed += 20) {
            const pid_t result = ::waitpid(pid, &st, WNOHANG);
            if (result == pid || (result < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            ::usleep(20000);
        }
        if (!reaped) {
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        cleanupAppIpc(app.id);
        if (zeeLink) setZeeLinkVideoPaint(false);
        logLine(QString::fromLatin1("[HK] stopped %1 pid=%2 forced=%3")
                .arg(app.id).arg(pid).arg(int(!reaped)));
        app.running = false;
        app.pid = -1;
        app.exitedOk = false;
        app.exitStatus = -15;
        if (setNotice) {
            noticeOk_ = true;
            notice_ = QString::fromUtf8("已终止运行：%1").arg(app.name);
        }
    }

    void stopSelectedApp()
    {
        const int idx = selectedApp();
        if (idx < 0) return;
        terminateApp(apps_[idx], true);
        resetFbCache();
        syncTimerRate();
    }

    void uninstallSelectedApp()
    {
        const int idx = selectedApp();
        if (idx < 0) return;
        if (apps_[idx].running) stopSelectedApp();
        const QString appId = apps_[idx].id;
        const QString appName = apps_[idx].name;
        QString out;
        const int rc = runInstallerCmd(QString::fromLatin1("--uninstall"), appId, out);
        logLine(QString::fromLatin1("[HK] uninstall id=%1 rc=%2 out=%3")
                .arg(appId).arg(rc).arg(out));
        reloadAll();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();
        const bool dirStillExists = QDir(QString::fromLatin1(kHaruKazeRoot)
                                         + QLatin1String("/apps/") + appId).exists();
        logLine(QString::fromLatin1("[HK] post-uninstall id=%1 apps=%2 dir_exists=%3")
                .arg(appId).arg(apps_.size()).arg(int(dirStillExists)));
        if (rc == 0) {
            noticeOk_ = true;
            notice_ = QString::fromUtf8("已卸载：%1").arg(appName);
        } else {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("卸载失败：%1").arg(out);
        }
    }

    void deleteInboxRow(int r)
    {
        if (r < 0 || r >= inbox_.size()) return;
        const QString fn = inbox_[r].fileName;
        const QString fp = inbox_[r].filePath;
        const bool ok = QFile::remove(fp);
        logLine(QString::fromLatin1("[HK] delete pkg=%1 ok=%2").arg(fn).arg(int(ok)));
        reloadAll();
        refreshTelemetry();
        watchSig_ = computeWatchSignature();
        noticeOk_ = ok;
        notice_ = ok ? QString::fromUtf8("已删除安装包：%1").arg(fn)
                     : QString::fromUtf8("删除失败：%1").arg(fn);
    }

    // HKFB: a foreground app without Qt/DirectFB renders ARGB32 into /tmp/hk-<id>.fb;
    // the host blits it into the safe area. Header (little-endian u32): magic 'HKFB', w, h, frame.
    static const quint32 kFbMagic = 0x42464b48u;
    static const quint32 kFbVideoFlag = 0x80000000u;

    // Optional app-written dirty-rect sidecar: /tmp/hk-<id>.dirty.
    // Keeps the HKFB pixel layout unchanged; old apps simply omit this file.
    static const quint32 kDirtyMagic = 0x52444b48u;   // 'HKDR'
    enum { kDirtyMaxRects = 32 };
    struct DirtyRec { quint16 x, y, w, h; };
    struct DirtyShm {
        quint32 magic, frame, flags, count;
        DirtyRec r[kDirtyMaxRects];
    };

    bool ensureFbMapped(const QString &id, pid_t pid)
    {
        if (fbMap_ && fbMapId_ == id && fbMapPid_ == pid) return true;
        unmapFb();
        if (id.isEmpty() || pid <= 0) return false;
        const QByteArray path = QString::fromLatin1("/tmp/hk-%1.fb").arg(id).toLatin1();
        const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16 ||
            st.st_size > 16 + qint64(kScreenW) * kSafeH * 4 + 4096) {
            ::close(fd);
            return false;
        }
        quint32 hdr[4];
        if (::pread(fd, hdr, sizeof hdr, 0) != ssize_t(sizeof hdr) || hdr[0] != kFbMagic) {
            ::close(fd);
            return false;
        }
        const quint32 w = hdr[1], h = hdr[2];
        if (w == 0 || h == 0 || w > kScreenW || h > kSafeH) {
            ::close(fd);
            return false;
        }
        const size_t minSize = 16 + size_t(w) * size_t(h) * 4;
        if (size_t(st.st_size) < minSize) {
            ::close(fd);
            return false;
        }
        const size_t mapLen = size_t(st.st_size);
        void *m = ::mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        fbMap_ = static_cast<const uchar *>(m);
        fbMapSize_ = mapLen;
        fbMapId_ = id;
        fbMapPid_ = pid;
        return true;
    }

    bool ensureDirtyMapped(const QString &id, pid_t pid)
    {
        if (dirtyMap_ && dirtyMapId_ == id && dirtyMapPid_ == pid) return true;
        unmapDirty();
        if (id.isEmpty() || pid <= 0) return false;
        const QByteArray path = QString::fromLatin1("/tmp/hk-%1.dirty").arg(id).toLatin1();
        const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            size_t(st.st_size) < sizeof(DirtyShm)) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, sizeof(DirtyShm), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        dirtyMap_ = static_cast<const DirtyShm *>(m);
        dirtyMapSize_ = sizeof(DirtyShm);
        dirtyMapId_ = id;
        dirtyMapPid_ = pid;
        return true;
    }

    // Returns true when a matching sidecar was read. fbDirtyValid_ == false
    // means "full repaint" (no sidecar, full-frame flag, or stale frame).
    bool loadDirtySidecar(const QString &id, pid_t pid, quint32 frame)
    {
        fbDirtyValid_ = false;
        fbDirtyRects_.clear();
        if (!ensureDirtyMapped(id, pid)) return false;
        DirtyShm d;
        __sync_synchronize();
        std::memcpy(&d, dirtyMap_, sizeof d);
        if (d.magic != kDirtyMagic || d.frame != frame) return false;
        if (d.flags & 1u) return true;   // explicit full-frame flag
        const int n = qMin<int>(d.count, kDirtyMaxRects);
        for (int i = 0; i < n; ++i) {
            const int x = d.r[i].x, y = d.r[i].y;
            const int w = d.r[i].w, h = d.r[i].h;
            if (w <= 0 || h <= 0 || x >= kScreenW || y >= kSafeH) continue;
            QRect r(x, y, qMin(w, kScreenW - x), qMin(h, kSafeH - y));
            if (!r.isEmpty()) fbDirtyRects_.push_back(r);
        }
        fbDirtyValid_ = true;
        return true;
    }

    int runningZeeLinkIndex() const
    {
        for (int i = 0; i < apps_.size(); ++i) {
            if (apps_[i].running && apps_[i].pid > 0 && usesZeeLinkIpc(apps_[i].id))
                return i;
        }
        return -1;
    }

    bool hasPublishedZeeLinkFrame() const
    {
        const int fd = ::open("/tmp/hk-zeelink-widget.fb", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        quint32 header[4] = {0, 0, 0, 0};
        const ssize_t bytes = ::pread(fd, header, sizeof(header), 0);
        const bool valid = ::fstat(fd, &st) == 0 &&
            S_ISREG(st.st_mode) && bytes == ssize_t(sizeof(header)) &&
            header[0] == kFbMagic && header[1] > 0 && header[1] <= kScreenW &&
            header[2] > 0 && header[2] <= kSafeH && header[3] != 0 &&
            st.st_size >= 16 &&
            st.st_size <= 16 + qint64(kScreenW) * kSafeH * 4 + 4096 &&
            quint64(st.st_size) >= 16 + quint64(header[1]) * quint64(header[2]) * 4;
        ::close(fd);
        return valid;
    }

    int foregroundFbApp() const
    {
        const int zeeLink = runningZeeLinkIndex();
        if (zeeLink >= 0) {
            return ::access("/tmp/hk-zeelink-widget.fb", F_OK) == 0 ? zeeLink : -1;
        }
        for (int i = 0; i < apps_.size(); ++i) {
            if (!apps_[i].running || apps_[i].pid <= 0) continue;
            if (fbMap_ && appIpcId(apps_[i].id) == fbMapId_ && apps_[i].pid == fbMapPid_) return i;
            const QByteArray p = QString::fromLatin1("/tmp/hk-%1.fb").arg(appIpcId(apps_[i].id)).toLatin1();
            if (::access(p.constData(), F_OK) == 0) return i;
        }
        return -1;
    }

    // Returns frame counter (0 = unavailable). When loadPixels=true, reuses fbCache_ in-place.
    // High-bit frame sentinel from zeelink-widget signals hardware video aperture mode.
    quint32 readForegroundFb(bool loadPixels, bool *videoAperture = 0)
    {
        if (videoAperture) *videoAperture = false;
        const int i = foregroundFbApp();
        if (i < 0) return 0;
        fbId_ = appIpcId(apps_[i].id);
        const pid_t pid = apps_[i].pid;
        if (!ensureFbMapped(fbId_, pid)) return 0;
        const volatile quint32 *hdr = reinterpret_cast<const volatile quint32 *>(fbMap_);
        const quint32 magic = hdr[0];
        const quint32 w = hdr[1], h = hdr[2];
        const quint32 rawFrame = hdr[3];
        __sync_synchronize();
        if (magic != kFbMagic || w == 0 || h == 0 || w > kScreenW || h > kSafeH) return 0;
        const size_t want = size_t(w) * size_t(h) * 4;
        if (fbMapSize_ < 16 + want) {
            unmapFb();
            return 0;
        }
        fbW_ = int(w);
        fbH_ = int(h);
        const quint32 frame = rawFrame ? rawFrame : 1;
        if (!videoAperture || !(frame & kFbVideoFlag))
            loadDirtySidecar(fbId_, pid, frame);
        if (videoAperture && (frame & kFbVideoFlag) &&
            w == kScreenW && h == kSafeH &&
            (usesZeeLinkIpc(apps_[i].id) || apps_[i].videoAperture)) {
            if (fbMapSize_ != 16 + want) return 0;
            *videoAperture = true;
            fbCacheFrame_ = 0;
            return frame;
        }
        if (loadPixels && (rawKeyForeground() >= 0) && w == kScreenW && h == kSafeH) {
            // Zero-copy RGB32 blit directly from fbMap_ + 16 in paintEvent.
            fbCacheFrame_ = frame;
            return frame;
        }
        if (loadPixels && (fbCacheFrame_ != frame || fbCache_.width() != int(w) || fbCache_.height() != int(h))) {
            if (fbCache_.width() != int(w) || fbCache_.height() != int(h) || fbCache_.format() != QImage::Format_ARGB32) {
                fbCache_ = QImage(int(w), int(h), QImage::Format_ARGB32);
            }
            const bool sizeChanged = fbCacheFrame_ == 0 || fbCache_
                .width() != int(w) || fbCache_.height() != int(h);
            // App publishes the union of the last 6 published frames in the
            // sidecar, so a short wake-up slip still allows a partial copy.
            const bool skippedFrames = fbCacheFrame_ && frame > fbCacheFrame_ + 6;
            const bool fullCopy = sizeChanged || skippedFrames || !fbDirtyValid_;
            const uchar *srcBase = fbMap_ + 16;
            if (fullCopy) {
                ++hkFbFullCopies;
                std::memcpy(fbCache_.bits(), srcBase, want);
            } else {
                ++hkFbPartialCopies;
                // Copy only changed rows directly from mmap; app guarantees these
                // cover every pixel written since the previous published frame.
                const size_t srcStride = size_t(w) * 4;
                const size_t dstStride = size_t(fbCache_.bytesPerLine());
                for (int k = 0; k < fbDirtyRects_.size(); ++k) {
                    const QRect r = fbDirtyRects_.at(k);
                    const size_t bytes = size_t(r.width()) * 4;
                    const uchar *src = srcBase + (size_t(r.y()) * size_t(w) + size_t(r.x())) * 4;
                    uchar *dst = fbCache_.bits() +
                        (size_t(r.y()) * dstStride + size_t(r.x()) * 4);
                    if (r.x() == 0 && r.width() == int(w) && srcStride == dstStride) {
                        std::memcpy(dst, src, bytes * size_t(r.height()));
                    } else {
                        for (int y = 0; y < r.height(); ++y) {
                            std::memcpy(dst + size_t(y) * dstStride,
                                        src + size_t(y) * srcStride, bytes);
                        }
                    }
                }
            }
            fbCacheFrame_ = frame;
            if ((hkFbPartialCopies + hkFbFullCopies) % 150 == 0) {
                logLine(QString::fromLatin1("[HK] hkfb copy partial=%1 full=%2")
                        .arg(hkFbPartialCopies).arg(hkFbFullCopies));
            }
        }
        return frame;
    }

    pid_t zeeLinkForeground() const
    {
        const int index = isVisible() ? foregroundFbApp() : -1;
        if (index >= 0 && usesZeeLinkIpc(apps_[index].id))
            return apps_[index].pid;
        return -1;
    }

    void stopZeeLinkKeyTimer()
    {
        if (keyHoldTimer_) killTimer(keyHoldTimer_);
        keyHoldTimer_ = 0;
        keyTargetPid_ = -1;
    }

    void sendZeeLinkKey(pid_t target, char command)
    {
        if (target <= 0 || zeeLinkForeground() != target) return;
        const int fd = ::open("/tmp/hk-zeelink-widget.key", O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return;
        struct stat st;
        if (::fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) && ::write(fd, &command, 1) == 1) {
            logLine(QString::fromLatin1("[HK] ZeeLink key %1").arg(QChar(command)));
        }
        ::close(fd);
    }

    int rawKeyForeground() const
    {
        const int index = isVisible() ? foregroundFbApp() : -1;
        if (index >= 0 &&
            QFile::exists(QString::fromLatin1("/tmp/hk-%1.rawkey").arg(appIpcId(apps_[index].id))))
            return index;
        return -1;
    }

    bool rawSetReleasePending_ = false;
    qint64 rawSetReleaseAtMs_ = 0;

    void stopRawExitTimer()
    {
        if (rawExitTimer_) killTimer(rawExitTimer_);
        rawExitTimer_ = 0;
        rawExitPid_ = -1;
    }

    void sendRawKey(const QString &appId, char ch)
    {
        if (appId.isEmpty()) return;
        const QByteArray fifo = QString::fromLatin1("/tmp/hk-%1.key").arg(appIpcId(appId)).toLatin1();
        const int fd = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return;
        struct stat st;
        if (::fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) {
            if (::write(fd, &ch, 1) < 0) {}
        }
        ::close(fd);
    }

    bool forwardToForegroundApp(KeyOp op)
    {
        const int zeeLink = runningZeeLinkIndex();
        if (zeeLink >= 0) {
            // Back is handled by the physical-key filter. Keep other apps
            // from receiving keys while ZeeLink sets up its own FIFO.
            if (op == OpUp) sendZeeLinkKey(apps_[zeeLink].pid, 'U');
            else if (op == OpDown) sendZeeLinkKey(apps_[zeeLink].pid, 'D');
            else if (op == OpSet) sendZeeLinkKey(apps_[zeeLink].pid, 'S');
            else if (op == OpSetLong) sendZeeLinkKey(apps_[zeeLink].pid, 'L');
            else if (op == OpLeft) sendZeeLinkKey(apps_[zeeLink].pid, '<');
            else if (op == OpRight) sendZeeLinkKey(apps_[zeeLink].pid, '>');
            return true;
        }
        const int rawIdx = rawKeyForeground();
        if (rawIdx >= 0) {
            // Real-vehicle thunk path: raw-key app consumes the vehicle key.
            // Sound is triggered by the app's game-event sidecar, not by keys.
            return true;
        }
        if (op == OpSet && rawSetReleasePending_) {
            const qint64 age = QDateTime::currentMSecsSinceEpoch() - rawSetReleaseAtMs_;
            rawSetReleasePending_ = false;
            // Consume only a callback arriving immediately after the raw Set release.
            if (age >= 0 && age <= kRawSetCallbackWindowMs) return true;
        }
        for (int i = 0; i < apps_.size(); ++i) {
            AppItem &a = apps_[i];
            if (!a.running || a.pid <= 0) continue;
            const QByteArray fifo = QString::fromLatin1("/tmp/hk-%1.key").arg(appIpcId(a.id)).toLatin1();
            struct stat st;
            if (::stat(fifo.constData(), &st) != 0 || !S_ISFIFO(st.st_mode)) continue;
            char ch = 0;
            if (op == OpUp) ch = 'U';
            else if (op == OpDown) ch = 'D';
            else if (op == OpSet) ch = 'S';
            else if (op == OpSetLong) ch = 'L';
            else if (op == OpBack) ch = 'B';
            else if (op == OpLeft) ch = '<';
            else if (op == OpRight) ch = '>';
            if (!ch) return false;
            int fd = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK);
            if (fd >= 0) { if (::write(fd, &ch, 1) < 0) {} ::close(fd); }
            logLine(QString::fromLatin1("[HK] fwd %1 -> %2").arg(QChar(ch)).arg(a.id));
            return true;
        }
        return false;
    }

    // Restore the pre-0.6.17 paint flags only while ZeeLink is running.  Its
    // AE5i video aperture relies on the old auto-filled child widget; the
    // opaque zero-copy mode hides the VPP plane on that platform.
    void setZeeLinkVideoPaint(bool on)
    {
        setAutoFillBackground(on);
        setAttribute(Qt::WA_OpaquePaintEvent, !on);
        if (on) update();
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
        const bool zeeLink = usesZeeLinkIpc(app.id);
        if (zeeLink && runningZeeLinkIndex() >= 0) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("请先退出正在运行的 ZeeLink");
            return;
        }
        if (!QFile::exists(app.execPath)) {
            noticeOk_ = false;
            notice_ = QString::fromUtf8("入口不存在，请刷新或重新安装");
            return;
        }

        // Remove any stale HKFB/FIFO left by a previously crashed run before spawning.
        cleanupAppIpc(app.id);
        resetFbCache();

        if (zeeLink) ensureZeeLinkReceiverAlias(app.execPath);

        const QByteArray path = app.execPath.toUtf8();
        const QByteArray workDir = QFileInfo(app.execPath).absolutePath().toUtf8();
        const QString ipcId = appIpcId(app.id);
        const QByteArray envAppId = (QString::fromLatin1("HK_APP_ID=") + ipcId).toUtf8();
        const QByteArray envAppDir = (QString::fromLatin1("HK_APP_DIR=") + app.appDir).toUtf8();
        const QByteArray envFbPath = QString::fromLatin1("HK_FB_PATH=/tmp/hk-%1.fb").arg(ipcId).toLatin1();
        const QByteArray envKeyFifo = QString::fromLatin1("HK_KEY_FIFO=/tmp/hk-%1.key").arg(ipcId).toLatin1();

        char *argv[2] = { const_cast<char *>(path.constData()), nullptr };

        // Firmware GUI environment (init.gui.rc / init.environ.rc) + HaruKaze HKFB context.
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
            0, 0, 0, 0, 0 };
        size_t envCount = sizeof(envp) / sizeof(envp[0]) - 5;

        int runLog = -1;
        if (app.videoAperture && !zeeLink)
            envp[envCount++] = const_cast<char*>("HK_VIDEO_APERTURE=1");
        if (zeeLink) {
            restrictZeeLinkConfigPermissions();
            logZeeLinkState();
            setZeeLinkVideoPaint(true);
            envp[envCount++] = const_cast<char*>("HK_VIDEO_APERTURE=1");
            // Keep ZeeLink diagnostics in its own data directory; do not create
            // a growing zeelink-widget.log in the HaruKaze root.
            envp[envCount++] = const_cast<char*>("ZEELINK_LOG=debug");
            runLog = openZeeLinkRunLog();
            if (runLog < 0) {
                logLine(QString::fromLatin1("[HK] ZeeLink run log open failed errno=%1").arg(errno));
            } else {
                const QByteArray marker = QString::fromLatin1("\n[HK] runtime=%1 launch id=%2 version=%3\n")
                    .arg(QString::fromLatin1(kRuntimeVersion), app.id, app.version).toUtf8();
                (void)::write(runLog, marker.constData(), marker.size());
            }
        }

        pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            if (runLog >= 0) {
                if (::dup2(runLog, STDOUT_FILENO) < 0 || ::dup2(runLog, STDERR_FILENO) < 0)
                    _exit(126);
            }
            for (int fd = 3; fd < 256; ++fd) ::close(fd);
            if (::chdir(workDir.constData()) != 0 && zeeLink) {
                const char message[] = "[HK] ZeeLink chdir failed\n";
                (void)::write(STDERR_FILENO, message, sizeof(message) - 1);
                _exit(126);
            }
            ::execve(path.constData(), argv, envp);
            if (zeeLink) {
                const char message[] = "[HK] ZeeLink execve failed\n";
                (void)::write(STDERR_FILENO, message, sizeof(message) - 1);
            }
            _exit(127);
        }
        const int forkError = errno;
        if (runLog >= 0) ::close(runLog);
        if (pid > 0) {
            app.running = true;
            app.launched = true;
            app.pid = pid;
            notice_.clear();
            syncTimerRate();
            logLine(QString::fromLatin1("[HK] launch %1 pid=%2 %3")
                    .arg(app.id).arg(pid).arg(app.execPath));
        } else {
            if (zeeLink) setZeeLinkVideoPaint(false);
            noticeOk_ = false;
            notice_ = QString::fromUtf8("启动失败 (errno=%1)").arg(forkError);
            logLine(QString::fromLatin1("[HK] launch failed %1 errno=%2")
                    .arg(app.id).arg(forkError));
        }
    }

    quint32 fbFrame_, fbCacheFrame_;
    QImage fbCache_;
    QString fbId_;
    const uchar *fbMap_ = nullptr;
    size_t fbMapSize_ = 0;
    QString fbMapId_;
    pid_t fbMapPid_ = -1;
    const DirtyShm *dirtyMap_ = nullptr;
    size_t dirtyMapSize_ = 0;
    QString dirtyMapId_;
    pid_t dirtyMapPid_ = -1;
    int fbW_ = 0;
    int fbH_ = 0;
    QVector<QRect> fbDirtyRects_;
    bool fbDirtyValid_ = false;
    bool fbNeedFullPaint_ = true;
    int startupPaintTimer_ = 0;
    int startupPaintStage_ = 0;
    qint64 lastFullRepaintMs_ = 0;
    QRegion fbPendingDirty_;
    QImage cardTheme_;
    QString cardThemePath_;
    QByteArray cardThemeHash_;
    qint64 cardThemeSize_ = -2;
    qint64 cardThemeStamp_ = 0;
    FocusZone zone_;
    QStringList catIds_, catNames_;
    QList<AppItem> apps_;
    QList<InboxPkg> inbox_;
    QList<ManageOption> manageActions_;
    QImage brandImg_, sleddingImg_;
    QString linkStatus_, pendingRebootVer_;
    int cat_, row_, manageIdx_, timerId_, timerIntervalMs_, bgAccumMs_, telemetryTick_, keys_;
    QString notice_;
    bool noticeOk_;
    quint64 diskTotal_, diskUsed_, diskAvail_;
    QString p2pIp_, p2pIface_;
    qint64 watchSig_;
    int keyHoldTimer_ = 0;
    QElapsedTimer keyElapsed_;
    pid_t keyTargetPid_ = -1;
    const ZeeLinkKey *heldKey_ = nullptr;
    int rawExitTimer_ = 0;
    pid_t rawExitPid_ = -1;
    QElapsedTimer profWindow_;
    int profPaints_ = 0;
    int profFbUpdates_ = 0;
    qint64 profBeginNs_ = 0;
    qint64 profReadNs_ = 0;
    qint64 profDrawNs_ = 0;
};

QPointer<HaruKazeView> g_view;

int routeOp(void *page, KeyOp op)
{
    HaruKazeView *v = g_view.data();
    if (!v || !v->isVisible() || v->parentWidget() != static_cast<QWidget *>(page)) return 0;
    return v->handleOperator(op) ? 1 : 0;
}

} // namespace

extern "C" int harukaze_key_up(void *page)                   { return routeOp(page, OpUp); }
extern "C" int harukaze_key_down(void *page)                 { return routeOp(page, OpDown); }
extern "C" int harukaze_key_enter(void *page, void *qsp)     { (void)qsp; return routeOp(page, OpSet); }
extern "C" int harukaze_key_enter_long(void *page, int ms)   { (void)ms; return routeOp(page, OpSetLong); }
extern "C" int harukaze_key_back(void *page)                 { return routeOp(page, OpBack); }
extern "C" int harukaze_key_back_long(void *page, int ms)
{
    (void)ms;
    HaruKazeView *v = g_view.data();
    if (!v || !v->isVisible() || v->parentWidget() != static_cast<QWidget *>(page)) return 0;
    return v->handleLongBack() ? 1 : 0;
}
extern "C" int harukaze_key_left(void *page)                 { return routeOp(page, OpLeft); }
extern "C" int harukaze_key_right(void *page)                { return routeOp(page, OpRight); }

extern "C" void *harukaze_create_widget(void *parent_widget)
{
    QWidget *parent = static_cast<QWidget *>(parent_widget);
    if (!g_view) {
        g_view = new HaruKazeView(parent);
    } else {
        logLine(QString::fromLatin1("[HK] view reused parent=%1").arg(quintptr(g_view->parentWidget())));
    }
    if (!g_view) return 0;
    g_view->show();
    g_view->raise();
    return g_view.data();
}
