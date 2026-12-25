// HaruKaze v0.8.0 — Ultra-thin zero-blocking Qt bridge loaded in-process inside Launcher.
// All heavy disk I/O, gzip/tar inspection, JSON parsing, PNG decoding, font layout,
// audio playback, and child app management now run out-of-process in `hk-shell`
// (`/media/flash/userdata/harukaze/bin/hk-install --shell`).
//
// C++11, no Q_OBJECT / moc / signals-slots, zero zlib/QJson/NAND I/O inside Launcher.
#include "harukaze_plugin.h"
#include "hk_bridge_shm.h"
#include "hk_wall_shm.h"
#include "hk_vehicle_collector.h"

#include <QtCore/qbytearray.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qpointer.h>
#include <QtCore/qrect.h>
#include <QtCore/qstring.h>
#include <QtCore/qvector.h>
#include <QtGui/qcolor.h>
#include <QtGui/qevent.h>
#include <QtGui/qfont.h>
#include <QtGui/qimage.h>
#include <QtGui/qpainter.h>
#include <QtGui/qregion.h>
#include <QtWidgets/qwidget.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Library-load auto-start: bind the 10 Hz vehicle collector to QCoreApplication
// as early as possible (safe no-op if QApplication is not constructed yet or
// dlopen happens off the GUI thread; harukaze_create_widget() re-checks).
__attribute__((constructor)) static void hkVehicleAutoStart()
{
    hk_veh::ensureStarted();
}

enum {
    kScreenW = 1024,
    kScreenH = 600,
    kSafeTop = 94,
    kSafeBot = 550,
    kSafeH   = kSafeBot - kSafeTop, // 456 px

    kBootTimerMs   = 33,            // Fast poll while waiting for hk-shell first frame
    kIdleTimerMs   = 100,
    kRawKeyTimerMs = 33,
    kFps60TimerMs  = 16,

    kStartupBlitMs    = 40,
    kStartupBlitCount = 4,
    kBootGraceMs      = 1200,       // Grace window before showing fault-isolation hint
    kSpawnCooldownMs  = 800,
    kVforkFallbackMs  = 150         // Fallback to vfork if hkd FIFO absent or busy
};

constexpr int kZeeLinkLongPressMs     = 2000;
constexpr int kZeeLinkExitHoldMs      = 5000;
constexpr int kRawExitHoldMs          = 5000;
constexpr int kRawSetCallbackWindowMs = 250;

static const char *kShellBinUser = "/media/flash/userdata/harukaze/bin/hk-shell";
static const char *kInstBinUser  = "/media/flash/userdata/harukaze/bin/hk-install";
static const char *kInstBinApp   = "/application/harukaze/bin/hk-install";

enum KeyOp {
    OpUp = 1,
    OpDown = 2,
    OpSet = 3,
    OpSetLong = 4,
    OpBack = 5,
    OpLeft = 6,
    OpRight = 7
};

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
    {0x110023e, '<', ','}, // AE7 joystick Left
    {0x110023c, '>', '.'}, // AE7 joystick Right
};

static const quint32 kFbMagic     = 0x42464b48u; // 'HKFB'
static const quint32 kFbVideoFlag = 0x80000000u;
static const quint32 kDirtyMagic  = 0x52444b48u; // 'HKDR'

enum { kDirtyMaxRects = 32 };
struct DirtyRec { quint16 x, y, w, h; };
struct DirtyShm {
    quint32 magic, frame, flags, count;
    DirtyRec r[kDirtyMaxRects];
};

static bool sendCtlByte(char cmd)
{
    const int fd = ::open(HK_CTL_FIFO_PATH, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st;
    bool ok = false;
    if (::fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) {
        ok = (::write(fd, &cmd, 1) == 1);
    }
    ::close(fd);
    return ok;
}

static void writeKeyFifo(const char *ipcId, char ch)
{
    if (!ipcId || !ipcId[0] || !ch) return;
    char path[128];
    std::snprintf(path, sizeof(path), "/tmp/hk-%s.key", ipcId);
    const int fd = ::open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat st;
    if (::fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) {
        if (::write(fd, &ch, 1) < 0) {}
    }
    ::close(fd);
}

class HkBridgeWidget : public QWidget
{
public:
    explicit HkBridgeWidget(QWidget *parent)
        : QWidget(parent)
    {
        setGeometry(0, 0, kScreenW, kScreenH);
        setFocusPolicy(Qt::NoFocus);
        setAutoFillBackground(false);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        std::memset(&snap_, 0, sizeof(snap_));
    }

    ~HkBridgeWidget() override
    {
        teardownActiveSession(false);
        unmapBridgeShm();
    }

    bool handleOperator(KeyOp op)
    {
        if (!isVisible()) return false;
        refreshBridgeSnapshot();
        const bool healthy = isShellHealthy();

        if (!healthy) {
            if (op == OpBack) return false; // Immediate fail-safe exit to native cluster
            if (op == OpLeft) return true;
            if (op == OpSet || op == OpSetLong) {
                requestShellWake(true);
                update();
            }
            return true;
        }

        if (snap_.input_mode == HK_INPUT_ZEELINK) {
            if (op == OpUp) writeKeyFifo("zeelink-widget", 'U');
            else if (op == OpDown) writeKeyFifo("zeelink-widget", 'D');
            else if (op == OpSet) writeKeyFifo("zeelink-widget", 'S');
            else if (op == OpSetLong) writeKeyFifo("zeelink-widget", 'L');
            else if (op == OpLeft) writeKeyFifo("zeelink-widget", '<');
            else if (op == OpRight) writeKeyFifo("zeelink-widget", '>');
            return true;
        }

        if (snap_.input_mode == HK_INPUT_RAWKEY) {
            return true; // Consumed via raw key eventFilter
        }

        if (op == OpSet && rawSetReleasePending_) {
            const uint64_t age = hk_monotonic_ms() - rawSetReleaseAtMs_;
            rawSetReleasePending_ = false;
            if (age <= static_cast<uint64_t>(kRawSetCallbackWindowMs)) return true;
        }

        if (op == OpBack) {
            if (snap_.flags & HK_FLAG_AT_ROOT) {
                return false; // Wait-free synchronous exit to native instrument cluster
            }
            writeKeyFifo(activeTargetId(), 'B');
            return true;
        }

        if (op == OpLeft && (snap_.flags & HK_FLAG_AT_ROOT)) {
            return true; // Physical Left at root stays on HaruKaze
        }

        char ch = 0;
        if (op == OpUp) ch = 'U';
        else if (op == OpDown) ch = 'D';
        else if (op == OpSet) ch = 'S';
        else if (op == OpSetLong) ch = 'L';
        else if (op == OpLeft) ch = '<';
        else if (op == OpRight) ch = '>';
        if (ch) writeKeyFifo(activeTargetId(), ch);
        return true;
    }

    bool handleLongBack()
    {
        if (!isVisible()) return false;
        refreshBridgeSnapshot();
        if (isShellHealthy()) {
            if (snap_.input_mode == HK_INPUT_ZEELINK || snap_.input_mode == HK_INPUT_RAWKEY) {
                return true; // 5s hold handled by dedicated timers
            }
            if (snap_.flags & HK_FLAG_NO_LONGBACK_EXIT) {
                return true; // Foreground child app owns Back; never kill/exit on a 600 ms hold
            }
        }
        // Non-blocking async stop/reset notification; never wait in Launcher!
        if (!sendCtlByte('K') && snap_.shell_pid > 0) {
            ::kill(snap_.shell_pid, SIGUSR2);
        }
        return false; // Direct exit to native cluster
    }

protected:
    void showEvent(QShowEvent *) override
    {
        hk_wall::bridgeHelper().onShow(this, snap_.active_ipc_id);
        showAtMs_ = hk_monotonic_ms();
        faultShown_ = false;
        fbNeedFullPaint_ = true;

        if (!filterInstalled_ && QCoreApplication::instance()) {
            QCoreApplication::instance()->installEventFilter(this);
            filterInstalled_ = true;
        }

        refreshBridgeSnapshot();
        if (!isShellHealthy()) {
            requestShellWake(false);
        } else {
            if (sendCtlByte('S')) vforkAttempted_ = true; // hkd owns spawning
            if (snap_.shell_pid > 0) ::kill(snap_.shell_pid, SIGUSR1);
        }

        syncTimerRate();
        // Defer first paint to the event loop so Launcher's showEvent chain finishes
        // turning off top-bar warning lamps before the backing store is flushed.
        update(0, kSafeTop, kScreenW, kSafeH);

        startupStage_ = 0;
        if (startupTimer_) killTimer(startupTimer_);
        startupTimer_ = startTimer(kStartupBlitMs, Qt::PreciseTimer);
    }

    void hideEvent(QHideEvent *) override
    {
        hk_wall::bridgeHelper().onHide(this);
        teardownActiveSession(true);
    }

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::ApplicationDeactivate ||
            (watched == this && event->type() == QEvent::Hide)) {
            releaseHeldKeys();
            return QWidget::eventFilter(watched, event);
        }
        if (!isVisible() || (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease)) {
            return QWidget::eventFilter(watched, event);
        }
        if (!isShellHealthy()) {
            return QWidget::eventFilter(watched, event);
        }

        const QKeyEvent *key = static_cast<const QKeyEvent *>(event);
        if (snap_.input_mode == HK_INPUT_RAWKEY) {
            const RawKeyDef *rk = nullptr;
            for (size_t i = 0; i < sizeof(kRawKeys) / sizeof(kRawKeys[0]); ++i) {
                if (kRawKeys[i].qtKey == key->key()) { rk = &kRawKeys[i]; break; }
            }
            if (!rk) return QWidget::eventFilter(watched, event);
            if (!key->isAutoRepeat()) {
                const char *id = activeTargetId();
                if (event->type() == QEvent::KeyPress) {
                    if (rk->press == 'B') {
                        stopRawExitTimer();
                        rawExitPid_ = snap_.active_pid;
                        rawExitTimer_ = startTimer(kRawExitHoldMs, Qt::PreciseTimer);
                    }
                    writeKeyFifo(id, rk->press);
                } else {
                    if (rk->press == 'B') stopRawExitTimer();
                    if (rk->press == 'S') {
                        rawSetReleasePending_ = true;
                        rawSetReleaseAtMs_ = hk_monotonic_ms();
                    }
                    writeKeyFifo(id, rk->release);
                }
            }
            return true;
        }

        if (snap_.input_mode == HK_INPUT_ZEELINK) {
            const ZeeLinkKey *layout = nullptr;
            for (size_t i = 0; i < sizeof(kZeeLinkKeys) / sizeof(kZeeLinkKeys[0]); ++i) {
                if (kZeeLinkKeys[i].qtKey == key->key()) { layout = &kZeeLinkKeys[i]; break; }
            }
            if (!layout) return QWidget::eventFilter(watched, event);
            const int32_t target = snap_.active_pid;
            if (target <= 0 && !heldKey_) return QWidget::eventFilter(watched, event);
            if (!key->isAutoRepeat()) {
                if (event->type() == QEvent::KeyRelease && heldKey_ == layout) {
                    const qint64 dur = keyElapsed_.elapsed();
                    const char action = dur >= layout->holdMs ? layout->hold :
                        (layout->hold == 'X' && dur >= kZeeLinkLongPressMs) ? 'H' : layout->tap;
                    stopZeeLinkKeyTimer();
                    heldKey_ = nullptr;
                    writeKeyFifo("zeelink-widget", action);
                } else if (event->type() == QEvent::KeyPress && !heldKey_ && target > 0) {
                    heldKey_ = layout;
                    keyTargetPid_ = target;
                    keyElapsed_.start();
                    keyHoldTimer_ = startTimer(layout->holdMs, Qt::PreciseTimer);
                }
            }
            return true;
        }

        return QWidget::eventFilter(watched, event);
    }

    void timerEvent(QTimerEvent *event) override
    {
        reapVforkChild();

        if (event->timerId() == startupTimer_) {
            if (isVisible()) {
                refreshBridgeSnapshot();
        hk_wall::bridgeHelper().onTick(this, isVisible(), snap_.active_ipc_id);
                readActiveFb(false);
                fbNeedFullPaint_ = true;
                // Async central safe viewport update only; avoid synchronous backing-store
                // flush while Launcher top-bar lamps are still settling.
                update(0, kSafeTop, kScreenW, kSafeH);
                if (++startupStage_ < kStartupBlitCount) return;
            }
            killTimer(startupTimer_);
            startupTimer_ = 0;
            return;
        }

        if (event->timerId() == keyHoldTimer_) {
            const ZeeLinkKey *hk = heldKey_;
            const int32_t target = keyTargetPid_;
            stopZeeLinkKeyTimer();
            if (hk && isShellHealthy() && snap_.input_mode == HK_INPUT_ZEELINK && snap_.active_pid == target) {
                writeKeyFifo("zeelink-widget", hk->hold);
            }
            return;
        }

        if (event->timerId() == rawExitTimer_) {
            const int32_t target = rawExitPid_;
            stopRawExitTimer();
            if (isShellHealthy() && snap_.input_mode == HK_INPUT_RAWKEY && snap_.active_pid == target) {
                writeKeyFifo(activeTargetId(), '!');
                if (!sendCtlByte('K') && snap_.shell_pid > 0) ::kill(snap_.shell_pid, SIGUSR2);
            }
            return;
        }

        if (!isVisible()) return;

        refreshBridgeSnapshot();
        const uint64_t nowMs = hk_monotonic_ms();
        const bool healthy = isShellHealthy();

        if (!healthy) {
            if (videoPaintMode_) setVideoAperturePaint(false);
            resetFbCache();
            // Fallback spawn if hkd FIFO was busy or unavailable on showEvent
            if (!vforkAttempted_ && nowMs - showAtMs_ >= kVforkFallbackMs) {
                vforkAttempted_ = true;
                spawnShellVfork();
            }
            const bool shouldShowFault = (nowMs - showAtMs_ >= kBootGraceMs);
            if (shouldShowFault != faultShown_) {
                faultShown_ = shouldShowFault;
                fbNeedFullPaint_ = true;
                update();
            }
            syncTimerRate();
            return;
        }

        if (faultShown_) {
            faultShown_ = false;
            fbNeedFullPaint_ = true;
        }

        syncTimerRate();

        bool wantVideo = (snap_.flags & HK_FLAG_VIDEO_APERTURE) != 0;
        const quint32 frame = readActiveFb(false, &wantVideo);
        if (wantVideo != videoPaintMode_) {
            setVideoAperturePaint(wantVideo);
            fbNeedFullPaint_ = true;
            update();
            return;
        }

        bool fbChanged = false;
        if (frame != fbFrame_) {
            const bool firstOrJump = (fbFrame_ == 0) || (frame > fbFrame_ + 6) ||
                                     !fbDirtyValid_ || !(snap_.flags & HK_FLAG_OPAQUE_FAST_BLIT);
            fbFrame_ = frame;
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

        bool selfHeal = false;
        if (fbMap_ && (snap_.flags & HK_FLAG_OPAQUE_FAST_BLIT) &&
            fbW_ == kScreenW && fbH_ == kSafeH && nowMs - lastFullRepaintMs_ >= 1000ULL) {
            selfHeal = true;
            lastFullRepaintMs_ = nowMs;
        }

        if (selfHeal) {
            fbNeedFullPaint_ = true;
            schedulePaint(true, nowMs);
        } else if (fbChanged) {
            if (fbNeedFullPaint_) schedulePaint(true, nowMs);
            else if (!fbPendingDirty_.isEmpty()) schedulePaint(false, nowMs);
        } else if (paintDeferred_) {
            schedulePaint(fbNeedFullPaint_, nowMs);
        }
    }

    void paintEvent(QPaintEvent *hkPe) override
    {
        paintEventBody_(hkPe);
        const QRect hkDirty = hkPe ? hkPe->rect() : rect();
        if (hk_wall::bridgeHelper().needsMarginPaint(hkDirty)) {
            QPainter hkMp(this);
            hk_wall::bridgeHelper().paintMargins(hkMp, hkDirty, snap_.active_ipc_id);
        }
    }

    void paintEventBody_(QPaintEvent *event)
    {
        paintInFlight_ = false;
        if (isShellHealthy() && shellFrameBusy(activeTargetId())) {
            // Never blit a half-written shell frame (zero-copy path): keep the previous
            // backing-store content and repaint on the next poll.
            fbNeedFullPaint_ = true;
            paintDeferred_ = true;
            return;
        }
        QPainter p(this);
        bool videoAperture = (snap_.flags & HK_FLAG_VIDEO_APERTURE) != 0;

        if (isShellHealthy() && readActiveFb(true, &videoAperture)) {
            if (videoAperture) {
                p.fillRect(0, 0, kScreenW, kSafeTop, Qt::black);
                p.fillRect(0, kSafeBot, kScreenW, kScreenH - kSafeBot, Qt::black);
                p.setCompositionMode(QPainter::CompositionMode_Clear);
                p.fillRect(0, kSafeTop, kScreenW, kSafeH, Qt::transparent);
                return;
            }

            const bool opaqueFastBlit = fbMap_ && (snap_.flags & HK_FLAG_OPAQUE_FAST_BLIT) &&
                                        fbW_ == kScreenW && fbH_ == kSafeH;
            const QImage srcImg = opaqueFastBlit
                ? QImage(fbMap_ + 16, fbW_, fbH_, fbW_ * 4, QImage::Format_RGB32)
                : fbCache_;

            if (!srcImg.isNull()) {
                bool fullBlit = fbNeedFullPaint_ || !fbDirtyValid_ || !opaqueFastBlit;
                if (!fullBlit && event && !event->region().isEmpty() &&
                    event->region().boundingRect().contains(rect())) {
                    fullBlit = true;
                }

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
                    const QRegion scheduled = event ? event->region() : QRegion();
                    if (!scheduled.isEmpty()) {
                        const QRect br = scheduled.boundingRect();
                        if (br.top() < kSafeTop) p.fillRect(0, 0, kScreenW, kSafeTop, Qt::black);
                        if (br.bottom() >= kSafeBot) p.fillRect(0, kSafeBot, kScreenW, kScreenH - kSafeBot, Qt::black);
                    }
                    p.setCompositionMode(QPainter::CompositionMode_Source);
                    if (scheduled.isEmpty()) {
                        for (int i = 0; i < fbDirtyRects_.size(); ++i) {
                            const QRect &r = fbDirtyRects_.at(i);
                            p.drawImage(QRect(r.x(), kSafeTop + r.y(), r.width(), r.height()), srcImg, r);
                        }
                        fbPendingDirty_ = QRegion();
                    } else {
                        const QRegion safe(0, kSafeTop, kScreenW, kSafeH);
                        const QVector<QRect> sq = scheduled.intersected(safe).rects();
                        for (int i = 0; i < sq.size(); ++i) {
                            const QRect &wr = sq.at(i);
                            p.drawImage(wr, srcImg, QRect(wr.x(), wr.y() - kSafeTop, wr.width(), wr.height()));
                        }
                        fbPendingDirty_ -= scheduled;
                    }
                }
                return;
            }
        }

        // Fast pure-black backing (<0.15 ms) during ~15 ms cold start or isolated fault state
        p.fillRect(rect(), Qt::black);
        if (faultShown_) {
            p.setPen(QColor(180, 184, 194));
            QFont faultFont(QString::fromUtf8("Alibaba PuHuiTi"));
            faultFont.setPixelSize(14);
            p.setFont(faultFont);
            p.drawText(QRect(0, kSafeTop, kScreenW, kSafeH), Qt::AlignCenter,
                       QString::fromUtf8("HaruKaze 独立服务未就绪（已与仪表隔离） · 按 Set 启动 / 按 Back 返回仪表"));
        }
    }

private:
    const char *activeTargetId() const
    {
        return snap_.active_ipc_id[0] ? snap_.active_ipc_id : HK_SHELL_IPC_ID;
    }

    bool ensureBridgeShmMapped()
    {
        if (shmMap_) return true;
        const int fd = ::open(HK_BRIDGE_SHM_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            static_cast<size_t>(st.st_size) < sizeof(HkBridgeShm)) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, sizeof(HkBridgeShm), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        shmMap_ = static_cast<const HkBridgeShm *>(m);
        return true;
    }

    void unmapBridgeShm()
    {
        if (shmMap_) {
            ::munmap(const_cast<HkBridgeShm *>(shmMap_), sizeof(HkBridgeShm));
            shmMap_ = nullptr;
        }
    }

    void refreshBridgeSnapshot()
    {
        if (!ensureBridgeShmMapped()) {
            std::memset(&snap_, 0, sizeof(snap_));
            return;
        }
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint32_t seq1 = shmMap_->state_seq;
            __sync_synchronize();
            if (seq1 & 1u) continue;
            HkBridgeShm tmp;
            std::memcpy(&tmp, shmMap_, sizeof(tmp));
            __sync_synchronize();
            if (tmp.state_seq == seq1) {
                if (tmp.magic == HK_BRIDGE_MAGIC && tmp.version == HK_BRIDGE_VERSION) {
                    tmp.active_ipc_id[sizeof(tmp.active_ipc_id) - 1] = '\0';
                    snap_ = tmp;
                } else {
                    std::memset(&snap_, 0, sizeof(snap_));
                }
                return;
            }
        }
    }

    bool isShellHealthy() const
    {
        if (snap_.magic != HK_BRIDGE_MAGIC || !(snap_.flags & HK_FLAG_SHELL_READY)) return false;
        if (snap_.shell_pid <= 0) return false;
        if (::kill(snap_.shell_pid, 0) != 0 && errno == ESRCH) return false;
        const uint64_t now = hk_monotonic_ms();
        if (now > snap_.heartbeat_ms && (now - snap_.heartbeat_ms) > HK_HEARTBEAT_STALE_MS) {
            return false;
        }
        return true;
    }

    void requestShellWake(bool manualRetry)
    {
        const uint64_t now = hk_monotonic_ms();
        if (manualRetry && (now - lastWakeReqMs_ < kSpawnCooldownMs)) return;
        lastWakeReqMs_ = now;
        unmapBridgeShm();
        if (sendCtlByte('S')) {
            vforkAttempted_ = true; // hkd accepted: never vfork-race it from the 150 ms timer
        } else {
            vforkAttempted_ = true;
            spawnShellVfork();
        }
    }

    // Zero-page-table-copy fallback when hkd FIFO is absent or busy mid-upload.
    void spawnShellVfork()
    {
        reapVforkChild();
        const char *bin = nullptr;
        bool standalone = false;
        if (::access(kShellBinUser, X_OK) == 0) {
            bin = kShellBinUser;
            standalone = true;
        } else if (::access(kInstBinUser, X_OK) == 0) {
            bin = kInstBinUser;
        } else if (::access(kInstBinApp, X_OK) == 0) {
            bin = kInstBinApp;
        } else {
            return;
        }

        const char *arg0 = bin;
        const char *arg1 = standalone ? "--daemon" : "--shell";
        const char *arg2 = standalone ? nullptr : "--daemon";
        char *const argv[] = {
            const_cast<char *>(arg0),
            const_cast<char *>(arg1),
            const_cast<char *>(arg2),
            nullptr
        };
        char *const envp[] = {
            const_cast<char *>("PATH=/usr/local/bin:/bin:/sbin:/usr/bin:/usr/sbin:/application/bin"),
            const_cast<char *>("LD_LIBRARY_PATH=/usr/local/lib:/usr/local/qt/lib:/lib:/usr/lib:/application/lib"),
            const_cast<char *>("HOME=/tmp"),
            const_cast<char *>("QT_QPA_PLATFORM=offscreen"),
            const_cast<char *>("QT_QPA_PLATFORM_PLUGIN_PATH=/usr/local/qt/plugins"),
            const_cast<char *>("QT_QPA_FONTDIR=/application/fonts"),
            const_cast<char *>("HARUKAZE_ROOT=/media/flash/userdata/harukaze"),
            nullptr
        };

        const int maxFd = hk_max_open_fd();
        const pid_t pid = ::vfork();
        if (pid == 0) {
            for (int fd = 3; fd < maxFd; ++fd) ::close(fd);
            ::execve(bin, argv, envp);
            ::_exit(127);
        }
        if (pid > 0) {
            vforkPid_ = pid;
        }
    }

    void reapVforkChild()
    {
        if (vforkPid_ > 0) {
            int st = 0;
            const pid_t r = ::waitpid(vforkPid_, &st, WNOHANG);
            if (r == vforkPid_ || (r < 0 && errno == ECHILD)) {
                vforkPid_ = -1;
            }
        }
    }

    void releaseHeldKeys()
    {
        stopZeeLinkKeyTimer();
        heldKey_ = nullptr;
        rawSetReleasePending_ = false;
        rawSetReleaseAtMs_ = 0;
        stopRawExitTimer();
        if (snap_.input_mode == HK_INPUT_RAWKEY && snap_.active_ipc_id[0]) {
            writeKeyFifo(snap_.active_ipc_id, '!');
        }
    }

    void teardownActiveSession(bool notifyShellHide)
    {
        releaseHeldKeys();
        if (startupTimer_) { killTimer(startupTimer_); startupTimer_ = 0; }
        if (pollTimer_) { killTimer(pollTimer_); pollTimer_ = 0; pollIntervalMs_ = 0; }
        if (filterInstalled_ && QCoreApplication::instance()) {
            QCoreApplication::instance()->removeEventFilter(this);
            filterInstalled_ = false;
        }
        if (videoPaintMode_) setVideoAperturePaint(false);
        resetFbCache(); // Return ~1.86 MB mmap immediately while riding
        if (notifyShellHide) {
            sendCtlByte('H');
        }
    }

    void setVideoAperturePaint(bool on)
    {
        videoPaintMode_ = on;
        setAutoFillBackground(on);
        setAttribute(Qt::WA_OpaquePaintEvent, !on);
    }

    void stopZeeLinkKeyTimer()
    {
        if (keyHoldTimer_) { killTimer(keyHoldTimer_); keyHoldTimer_ = 0; }
        keyTargetPid_ = -1;
    }

    void stopRawExitTimer()
    {
        if (rawExitTimer_) { killTimer(rawExitTimer_); rawExitTimer_ = 0; }
        rawExitPid_ = -1;
    }

    void syncTimerRate()
    {
        int target = kBootTimerMs;
        if (isShellHealthy()) {
            if (snap_.flags & HK_FLAG_FPS60) target = kFps60TimerMs;
            else if (snap_.input_mode == HK_INPUT_RAWKEY) target = kRawKeyTimerMs;
            else if (snap_.poll_interval_ms >= 16 && snap_.poll_interval_ms <= 500)
                target = static_cast<int>(snap_.poll_interval_ms);
            else target = kIdleTimerMs;
        }
        if (target != pollIntervalMs_ || !pollTimer_) {
            if (pollTimer_) killTimer(pollTimer_);
            pollIntervalMs_ = target;
            pollTimer_ = startTimer(pollIntervalMs_);
        }
    }

    void unmapFb()
    {
        if (fbMap_) {
            ::munmap(const_cast<uchar *>(fbMap_), fbMapSize_);
            fbMap_ = nullptr;
            fbMapSize_ = 0;
            fbMapId_[0] = '\0';
            fbMapPid_ = -1;
        }
    }

    void unmapDirty()
    {
        if (dirtyMap_) {
            ::munmap(const_cast<DirtyShm *>(dirtyMap_), sizeof(DirtyShm));
            dirtyMap_ = nullptr;
            dirtyMapId_[0] = '\0';
            dirtyMapPid_ = -1;
        }
    }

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

    bool ensureFbMapped(const char *id, int32_t pid)
    {
        if (fbMap_ && fbMapPid_ == pid && std::strcmp(fbMapId_, id) == 0) return true;
        unmapFb();
        if (!id || !id[0] || pid <= 0) return false;
        char path[128];
        std::snprintf(path, sizeof(path), "/tmp/hk-%s.fb", id);
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16 ||
            st.st_size > 16 + qint64(kScreenW) * kSafeH * 4 + 4096) {
            ::close(fd);
            return false;
        }
        quint32 hdr[4];
        if (::pread(fd, hdr, sizeof(hdr), 0) != ssize_t(sizeof(hdr)) || hdr[0] != kFbMagic) {
            ::close(fd);
            return false;
        }
        const quint32 w = hdr[1], h = hdr[2];
        if (w == 0 || h == 0 || w > kScreenW || h > kSafeH ||
            size_t(st.st_size) < 16 + size_t(w) * size_t(h) * 4) {
            ::close(fd);
            return false;
        }
        const size_t mapLen = size_t(st.st_size);
        void *m = ::mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        fbMap_ = static_cast<const uchar *>(m);
        fbMapSize_ = mapLen;
        std::snprintf(fbMapId_, sizeof(fbMapId_), "%s", id);
        fbMapPid_ = pid;
        return true;
    }

    bool ensureDirtyMapped(const char *id, int32_t pid)
    {
        if (dirtyMap_ && dirtyMapPid_ == pid && std::strcmp(dirtyMapId_, id) == 0) return true;
        unmapDirty();
        if (!id || !id[0] || pid <= 0) return false;
        const uint64_t nowMs = hk_monotonic_ms();
        if (nowMs < dirtyMissUntilMs_ && std::strcmp(dirtyMissId_, id) == 0) return false;
        char path[128];
        std::snprintf(path, sizeof(path), "/tmp/hk-%s.dirty", id);
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT) { // negative cache: avoid an open() syscall on every poll
                dirtyMissUntilMs_ = nowMs + 500ULL;
                std::snprintf(dirtyMissId_, sizeof(dirtyMissId_), "%s", id);
            }
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || size_t(st.st_size) < sizeof(DirtyShm)) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, sizeof(DirtyShm), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        dirtyMap_ = static_cast<const DirtyShm *>(m);
        std::snprintf(dirtyMapId_, sizeof(dirtyMapId_), "%s", id);
        dirtyMapPid_ = pid;
        return true;
    }

    void loadDirtySidecar(const char *id, int32_t pid, quint32 frame)
    {
        fbDirtyValid_ = false;
        fbDirtyRects_.clear();
        if (!ensureDirtyMapped(id, pid)) return;
        DirtyShm d;
        __sync_synchronize();
        std::memcpy(&d, dirtyMap_, sizeof(d));
        if (d.magic != kDirtyMagic || d.frame != frame) return;
        if (d.flags & 1u) return; // Explicit full-frame flag
        const int n = d.count < kDirtyMaxRects ? int(d.count) : int(kDirtyMaxRects);
        for (int i = 0; i < n; ++i) {
            const int x = d.r[i].x, y = d.r[i].y, w = d.r[i].w, h = d.r[i].h;
            if (w <= 0 || h <= 0 || x >= kScreenW || y >= kSafeH) continue;
            const int cw = (w < kScreenW - x) ? w : (kScreenW - x);
            const int ch = (h < kSafeH - y) ? h : (kSafeH - y);
            fbDirtyRects_.push_back(QRect(x, y, cw, ch));
        }
        fbDirtyValid_ = true;
    }

    // True while hk-shell copies a finished frame into /tmp/hk-shell.fb (odd write seq).
    bool shellFrameBusy(const char *id) const
    {
        return shmMap_ && id && std::strcmp(id, HK_SHELL_IPC_ID) == 0 &&
               (shmMap_->fb_write_seq & 1u) != 0;
    }

    // Back-pressure: at most one outstanding repaint request (200 ms safety timeout).
    void schedulePaint(bool full, uint64_t nowMs)
    {
        if (paintInFlight_ && nowMs - paintReqMs_ < 200ULL) {
            paintDeferred_ = true; // dirty rects keep accumulating in fbPendingDirty_
            return;
        }
        paintInFlight_ = true;
        paintReqMs_ = nowMs;
        paintDeferred_ = false;
        if (full || fbPendingDirty_.isEmpty()) update();
        else update(fbPendingDirty_);
    }

    quint32 readActiveFb(bool loadPixels, bool *videoAperture = nullptr)
    {
        const char *id = activeTargetId();
        const int32_t pid = snap_.active_pid > 0 ? snap_.active_pid : snap_.shell_pid;
        if (shellFrameBusy(id)) return fbFrame_; // hk-shell is mid-copy: keep the previous frame
        if (!ensureFbMapped(id, pid)) return 0;

        const volatile quint32 *hdr = reinterpret_cast<const volatile quint32 *>(fbMap_);
        const quint32 magic = hdr[0], w = hdr[1], h = hdr[2], rawFrame = hdr[3];
        __sync_synchronize();
        if (magic != kFbMagic || w == 0 || h == 0 || w > kScreenW || h > kSafeH) return 0;
        const size_t want = size_t(w) * size_t(h) * 4;
        if (fbMapSize_ < 16 + want) { unmapFb(); return 0; }

        fbW_ = int(w);
        fbH_ = int(h);
        const quint32 frame = rawFrame ? rawFrame : 1;

        // Shell sets HK_FLAG_VIDEO_APERTURE only for ZeeLink and for apps
        // whose manifest declares "video_aperture": true.
        const bool isZeeLinkVideo = ((frame & kFbVideoFlag) || (snap_.flags & HK_FLAG_VIDEO_APERTURE)) &&
                                    w == kScreenW && h == kSafeH &&
                                    (snap_.flags & HK_FLAG_VIDEO_APERTURE) != 0;
        if (videoAperture) *videoAperture = isZeeLinkVideo;
        if (isZeeLinkVideo) {
            if (fbMapSize_ != 16 + want) return 0;
            fbCacheFrame_ = 0;
            return frame;
        }

        loadDirtySidecar(id, pid, frame);

        if (loadPixels && (snap_.flags & HK_FLAG_OPAQUE_FAST_BLIT) && w == kScreenW && h == kSafeH) {
            fbCacheFrame_ = frame;
            return frame; // Zero-copy RGB32 directly from fbMap_ + 16
        }

        if (loadPixels && (fbCacheFrame_ != frame || fbCache_.width() != int(w) || fbCache_.height() != int(h))) {
            const bool sizeChanged = (fbCacheFrame_ == 0) || fbCache_.width() != int(w) ||
                                     fbCache_.height() != int(h) || fbCache_.format() != QImage::Format_ARGB32;
            if (sizeChanged) fbCache_ = QImage(int(w), int(h), QImage::Format_ARGB32);
            const bool skipped = fbCacheFrame_ && (frame > fbCacheFrame_ + 6);
            const uchar *srcBase = fbMap_ + 16;
            if (sizeChanged || skipped || !fbDirtyValid_) {
                std::memcpy(fbCache_.bits(), srcBase, want);
            } else {
                const size_t srcStride = size_t(w) * 4;
                const size_t dstStride = size_t(fbCache_.bytesPerLine());
                for (int k = 0; k < fbDirtyRects_.size(); ++k) {
                    const QRect &r = fbDirtyRects_.at(k);
                    const size_t bytes = size_t(r.width()) * 4;
                    const uchar *src = srcBase + (size_t(r.y()) * size_t(w) + size_t(r.x())) * 4;
                    uchar *dst = fbCache_.bits() + (size_t(r.y()) * dstStride + size_t(r.x()) * 4);
                    if (r.x() == 0 && r.width() == int(w) && srcStride == dstStride) {
                        std::memcpy(dst, src, bytes * size_t(r.height()));
                    } else {
                        for (int y = 0; y < r.height(); ++y)
                            std::memcpy(dst + size_t(y) * dstStride, src + size_t(y) * srcStride, bytes);
                    }
                }
            }
            fbCacheFrame_ = frame;
        }
        return frame;
    }

    const HkBridgeShm *shmMap_ = nullptr;
    HkBridgeShm snap_;

    const uchar *fbMap_ = nullptr;
    size_t fbMapSize_ = 0;
    char fbMapId_[64] = {0};
    int32_t fbMapPid_ = -1;

    const DirtyShm *dirtyMap_ = nullptr;
    char dirtyMapId_[64] = {0};
    int32_t dirtyMapPid_ = -1;

    quint32 fbFrame_ = 0;
    quint32 fbCacheFrame_ = 0;
    int fbW_ = 0;
    int fbH_ = 0;
    QImage fbCache_;
    QVector<QRect> fbDirtyRects_;
    QRegion fbPendingDirty_;
    bool fbDirtyValid_ = false;
    bool fbNeedFullPaint_ = true;
    bool videoPaintMode_ = false;
    bool filterInstalled_ = false;
    bool faultShown_ = false;
    bool vforkAttempted_ = false;
    bool paintInFlight_ = false;
    bool paintDeferred_ = false;
    uint64_t paintReqMs_ = 0;
    uint64_t dirtyMissUntilMs_ = 0;
    char dirtyMissId_[64] = {0};

    int pollTimer_ = 0;
    int pollIntervalMs_ = 0;
    int startupTimer_ = 0;
    int startupStage_ = 0;

    uint64_t showAtMs_ = 0;
    uint64_t lastWakeReqMs_ = 0;
    uint64_t lastFullRepaintMs_ = 0;
    pid_t vforkPid_ = -1;

    bool rawSetReleasePending_ = false;
    uint64_t rawSetReleaseAtMs_ = 0;
    int rawExitTimer_ = 0;
    int32_t rawExitPid_ = -1;

    int keyHoldTimer_ = 0;
    int32_t keyTargetPid_ = -1;
    const ZeeLinkKey *heldKey_ = nullptr;
    QElapsedTimer keyElapsed_;
};

QPointer<HkBridgeWidget> g_bridge;

int routeOp(void *page, KeyOp op)
{
    HkBridgeWidget *w = g_bridge.data();
    if (!w || !w->isVisible() || w->parentWidget() != static_cast<QWidget *>(page)) return 0;
    return w->handleOperator(op) ? 1 : 0;
}

} // namespace

extern "C" int harukaze_key_up(void *page)                 { return routeOp(page, OpUp); }
extern "C" int harukaze_key_down(void *page)               { return routeOp(page, OpDown); }
extern "C" int harukaze_key_enter(void *page, void *qsp)   { (void)qsp; return routeOp(page, OpSet); }
extern "C" int harukaze_key_enter_long(void *page, int ms) { (void)ms; return routeOp(page, OpSetLong); }
extern "C" int harukaze_key_back(void *page)               { return routeOp(page, OpBack); }
extern "C" int harukaze_key_back_long(void *page, int ms)
{
    (void)ms;
    HkBridgeWidget *w = g_bridge.data();
    if (!w || !w->isVisible() || w->parentWidget() != static_cast<QWidget *>(page)) return 0;
    return w->handleLongBack() ? 1 : 0;
}
extern "C" int harukaze_key_left(void *page)               { return routeOp(page, OpLeft); }
extern "C" int harukaze_key_right(void *page)              { return routeOp(page, OpRight); }

extern "C" void *harukaze_create_widget(void *parent_widget)
{
    hk_veh::ensureStarted();
    QWidget *parent = static_cast<QWidget *>(parent_widget);
    if (!g_bridge) {
        g_bridge = new HkBridgeWidget(parent);
    }
    if (!g_bridge) return nullptr;
    g_bridge->show();
    g_bridge->raise();
    return g_bridge.data();
}