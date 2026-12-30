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
#include <QtCore/qmetaobject.h>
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
#include <QtWidgets/qapplication.h>
#include <QtWidgets/qgraphicsitem.h>
#include <QtWidgets/qgraphicsscene.h>
#include <QtWidgets/qgraphicsview.h>
#include <QtWidgets/qstyleoption.h>
#include <QtWidgets/qwidget.h>

#include <algorithm>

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

        bool wantVideo = false;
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
        bool videoAperture = false;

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
            pollTimer_ = startTimer(pollIntervalMs_,
                                    pollIntervalMs_ <= 20 ? Qt::PreciseTimer : Qt::CoarseTimer);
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
        // whose manifest declares "video_aperture": true. Require BOTH the
        // frame video-flag bit and permission flag so non-video UI frames are
        // never punched out.
        const bool isZeeLinkVideo = ((frame & kFbVideoFlag) != 0) &&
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

// ============================================================================
// System-Wide Theme Scene Compositor (v0.11.0, inside DashTheme01's 1024x600 QGraphicsScene)
//
// Three-layer single-scene architecture (zero ghosting, zero y=94 clipping):
//   - Layer 0 (z = -2..+6):    Native content (left info cards, speed, DrawSportMode,
//                              DrawToolMenu, DrawRadar, stock wallpaper/previews).
//                              Covered by Layer 1; heavy custom painters muted via opacity=0
//                              (preserving isVisible() so firmware state/FN7 stays intact).
//   - Layer 1 (z = +50.0):     HkThemeSceneItem (1024x600 opaque zero-copy RGB32 blit from
//                              /tmp/hk-theme.fb; legacy 1024x456 themes padded with #000000).
//   - Layer 2 (z = +101..115): Independent native status layer lifted above Layer 1:
//                              * ALWAYS forced: turn/beam/ABS/TCS/fault/tire/side-stand/BT/WiFi/sound
//                              * Configurable via status_layer mask: battery, weather, clock,
//                                mode, ready, cruise, gear (with optional reposition), radar.
//
// Zero key interception. 500 ms heartbeat fail-safe restores origZ/origPos/origOpacity in 1 frame.
// ============================================================================
class HkHomeThemeController;

enum HkSceneBucket : uint8_t {
    BKT_CONTENT = 0,
    BKT_PROTECT,
    BKT_WARNINGS,
    BKT_SOUND,
    BKT_SOC_BG,
    BKT_SOC_BAR,
    BKT_BATTERY_FG,
    BKT_WEATHER,
    BKT_CLOCK,
    BKT_MODE,
    BKT_READY,
    BKT_GEAR,
    BKT_CRUISE,
    BKT_RADAR,
    BKT_CAST_QR
};

class HkThemeSceneItem : public QGraphicsItem
{
public:
    HkThemeSceneItem()
    {
        setZValue(0.0f);
        setFlag(QGraphicsItem::ItemUsesExtendedStyleOption, true);
        setAcceptedMouseButtons(Qt::NoButton);
        setVisible(false);
    }

    QRectF boundingRect() const override
    {
        return QRectF(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
    }

    void setSource(const uchar *fbSlot0, const uchar *fbSlot1, int fbW, int fbH,
                   const HkBridgeShm *shm, bool doubleBuf)
    {
        fbSlot0_ = fbSlot0;
        fbSlot1_ = fbSlot1;
        fbW_ = fbW;
        fbH_ = fbH;
        shm_ = shm;
        doubleBuf_ = doubleBuf;
    }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *) override
    {
        if (onPaintDone_) onPaintDone_();
        if (!painter || !fbSlot0_ || (fbH_ != kScreenH && fbH_ != kSafeH) || fbW_ != kScreenW) return;

        // Ping-pong double-buffered FB: always read the last completed slot with ZERO
        // early-return skips (eliminating all flicker/bleed-through during riding).
        const uchar *px = fbSlot0_;
        if (doubleBuf_ && fbSlot1_ && shm_) {
            const uint8_t active = shm_->theme_fb_active_slot & 1u;
            __sync_synchronize();
            px = active ? fbSlot1_ : fbSlot0_;
        }

        const QImage src(px, fbW_, fbH_, fbW_ * 4, QImage::Format_RGB32);
        painter->setCompositionMode(QPainter::CompositionMode_Source);
        const QRectF exp = option ? option->exposedRect : boundingRect();
        const QRect dr = exp.toAlignedRect().intersected(QRect(0, 0, kScreenW, kScreenH));
        if (dr.isEmpty()) return;

        if (fbH_ == kScreenH) {
            painter->drawImage(dr, src, dr);
        } else {
            // Legacy schema-1 1024x456 theme: pure black top/bottom bands + centered canvas.
            if (dr.top() < kSafeTop) {
                painter->fillRect(QRect(dr.left(), dr.top(), dr.width(),
                                        std::min(dr.bottom() + 1, static_cast<int>(kSafeTop)) - dr.top()), Qt::black);
            }
            if (dr.bottom() >= kSafeBot) {
                const int y0 = std::max(dr.top(), static_cast<int>(kSafeBot));
                painter->fillRect(QRect(dr.left(), y0, dr.width(), dr.bottom() + 1 - y0), Qt::black);
            }
            const QRect mid = dr.intersected(QRect(0, kSafeTop, kScreenW, kSafeH));
            if (!mid.isEmpty()) {
                painter->drawImage(mid, src, QRect(mid.x(), mid.y() - kSafeTop, mid.width(), mid.height()));
            }
        }
    }

    void (*onPaintDone_)() = nullptr;

private:
    const uchar *fbSlot0_ = nullptr;
    const uchar *fbSlot1_ = nullptr;
    int fbW_ = 0;
    int fbH_ = 0;
    const HkBridgeShm *shm_ = nullptr;
    bool doubleBuf_ = false;
};

static bool g_themePaintInFlight = false;
static void markThemePaintDone() { g_themePaintInFlight = false; }

// Zero-moc Qt5 listener hooked to Api_BtPhone::m_signal_playingTime(QString).
// Uses raw QMetaObject::connect by signal index so libharukaze.so has zero link-time
// dependency on libspbluetooth / libdashclustormodule.so and runs on both AE5i & AE7.
class HkMusicTimeListener : public QObject
{
public:
    explicit HkMusicTimeListener(QObject *parent = nullptr) : QObject(parent) {}
    ~HkMusicTimeListener() override
    {
        if (conn_) QObject::disconnect(conn_);
    }

    bool tryAttach()
    {
        if (attached_) return true;
        typedef void *(*FnGetInst)();
        void *h = ::dlopen("/application/lib/module/libdashclustormodule.so", RTLD_LAZY | RTLD_NOLOAD);
        FnGetInst fnInst = nullptr;
        const QMetaObject *btMeta = nullptr;
        if (h) {
            fnInst = reinterpret_cast<FnGetInst>(::dlsym(h, "_ZN11Api_BtPhone11getInstanceEv"));
            btMeta = reinterpret_cast<const QMetaObject *>(::dlsym(h, "_ZN11Api_BtPhone16staticMetaObjectE"));
            ::dlclose(h);
        }
        if (!fnInst) fnInst = reinterpret_cast<FnGetInst>(::dlsym(RTLD_DEFAULT, "_ZN11Api_BtPhone11getInstanceEv"));
        if (!btMeta) btMeta = reinterpret_cast<const QMetaObject *>(::dlsym(RTLD_DEFAULT, "_ZN11Api_BtPhone16staticMetaObjectE"));
        if (!fnInst || !btMeta) return false;
        QObject *btObj = reinterpret_cast<QObject *>(fnInst());
        if (!btObj) return false;
        const int sigIdx = btMeta->indexOfSignal("m_signal_playingTime(QString)");
        if (sigIdx < 0) return false;
        const int slotIdx = QObject::staticMetaObject.methodCount();
        conn_ = QMetaObject::connect(btObj, sigIdx, this, slotIdx, Qt::AutoConnection, nullptr);
        attached_ = static_cast<bool>(conn_);
        if (attached_) {
            std::fprintf(stderr, "[HK-HOME] music_time_listener attached sig=%d slot=%d\n", sigIdx, slotIdx);
            std::fflush(stderr);
        }
        return attached_;
    }

    int qt_metacall(QMetaObject::Call c, int id, void **args) override
    {
        id = QObject::qt_metacall(c, id, args);
        if (id < 0) return id;
        if (c == QMetaObject::InvokeMetaMethod && id == 0 && args && args[1]) {
            parseTime(*reinterpret_cast<const QString *>(args[1]));
            return -1;
        }
        return id;
    }

    void reset()
    {
        curS_ = 0u;
        totS_ = 0u;
        hasTime_ = 0u;
    }

    uint32_t curS() const { return curS_; }
    uint32_t totS() const { return totS_; }
    uint8_t  hasTime() const { return hasTime_; }

private:
    static bool parsePartToSec(const QString &part, uint32_t &out, bool &isMsLike)
    {
        const QString p = part.trimmed();
        if (p.isEmpty()) return false;
        const int colon = p.indexOf(QLatin1Char(':'));
        if (colon > 0) {
            bool okM = false, okS = false;
            const int mm = p.left(colon).toInt(&okM);
            const int ss = p.mid(colon + 1).toInt(&okS);
            if (!okM || !okS || mm < 0 || ss < 0 || ss >= 60) return false;
            out = static_cast<uint32_t>(mm * 60 + ss);
            isMsLike = false;
            return true;
        }
        bool ok = false;
        const qlonglong v = p.toLongLong(&ok);
        if (!ok || v < 0) return false;
        out = static_cast<uint32_t>(v);
        isMsLike = (v >= 10000);
        return true;
    }

    void parseTime(const QString &raw)
    {
        const int sep = raw.indexOf(QLatin1Char('|')) >= 0
                      ? raw.indexOf(QLatin1Char('|'))
                      : raw.indexOf(QLatin1Char('/'));
        if (sep <= 0) return;
        uint32_t c = 0u, t = 0u;
        bool cms = false, tms = false;
        if (!parsePartToSec(raw.left(sep), c, cms) || !parsePartToSec(raw.mid(sep + 1), t, tms)) {
            return;
        }
        if (tms || cms || t >= 36000u) {
            c /= 1000u;
            t /= 1000u;
        }
        if (t > 0u && t <= 14400u) {
            curS_ = (c <= t) ? c : t;
            totS_ = t;
            hasTime_ = 1u;
        }
    }

    QMetaObject::Connection conn_;
    bool attached_ = false;
    volatile uint32_t curS_ = 0u;
    volatile uint32_t totS_ = 0u;
    volatile uint8_t  hasTime_ = 0u;
};

class HkHomeThemeController : public QObject
{
public:
    typedef int (*FnGetCurrentToolbar)(void *dashTheme01);

    struct ItemEntry {
        QGraphicsItem *item = nullptr;
        QGraphicsItem *origParent = nullptr;
        Qt::TransformationMode origTransMode = Qt::SmoothTransformation;
        HkSceneBucket bucket = BKT_CONTENT;
        float origZ = 0.0f;
        qreal origScale = 1.0;
        QPointF origPos;
        QPointF lastStockPos;
        QPointF modePinPos;
        bool isGear = false;
        bool isPhoneIcon = false;
        bool inTheme = false;
        bool modified = false;
        bool modePinned = false;
    };

    explicit HkHomeThemeController(QWidget *dashTheme01)
        : QObject(dashTheme01), host_(dashTheme01)
    {
        std::memset(&snap_, 0, sizeof(snap_));
        std::memset(&ctx_, 0, sizeof(ctx_));
        resolveToolbarFn();
        initCtxShm();
        if (host_) {
            host_->installEventFilter(this);
        }
        ensureSceneAttached();
        syncPollRate(20);
        if (host_ && host_->isVisible()) {
            sendCtlByte('T');
        }
    }

    ~HkHomeThemeController() override
    {
        if (pollTimer_) { killTimer(pollTimer_); pollTimer_ = 0; }
        disconnectModeSignals();
        delete musicListener_;
        musicListener_ = nullptr;
        if (view_ && view_->viewport()) view_->viewport()->removeEventFilter(this);
        if (host_) host_->removeEventFilter(this);
        leaveThemeScene("dtor");
        if (themeScene_) {
            if (qrBgItem_) {
                if (qrBgItem_->scene() == themeScene_) themeScene_->removeItem(qrBgItem_);
                delete qrBgItem_;
                qrBgItem_ = nullptr;
            }
            if (sceneItem_) {
                if (sceneItem_->scene() == themeScene_) themeScene_->removeItem(sceneItem_);
                delete sceneItem_;
                sceneItem_ = nullptr;
            }
            delete themeScene_;
            themeScene_ = nullptr;
        }
        unmapThemeFb();
        unmapThemeDirty();
        unmapBridgeShm();
        unmapCtxShm();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (view_ && watched == view_->viewport() && event && event->type() == QEvent::Paint) {
            if (inThemeScene_) enforceModePins();
            return false;
        }
        if (watched == host_ && event) {
            if (event->type() == QEvent::Hide) {
                // Keep themeScene_ + fbMap_ attached while DashTheme01 is hidden behind
                // Settings/Music/HaruKaze/EasyConnect so pressing BACK renders 100% theme
                // on Frame #0 with zero stock Home flash! Only pause hk-theme CPU.
                pauseEngineKeepingScene();
            } else if (event->type() == QEvent::Show) {
                const uint64_t nowMs = hk_monotonic_ms();
                refreshThemeSnapshot();
                const bool wantStock = (snap_.theme_magic != HK_THEME_MAGIC) ||
                                       (snap_.theme_pid <= 0) ||
                                       (std::strcmp(snap_.active_theme_id, "stock") == 0) ||
                                       (snap_.active_theme_id[0] == '\0');
                if (wantStock) {
                    if (inThemeScene_) leaveThemeScene("stock_on_show");
                    unmapThemeFb();
                    unmapThemeDirty();
                    fbFrame_ = 0;
                } else {
                    if (fbPid_ != snap_.theme_pid) {
                        unmapThemeFb();
                        unmapThemeDirty();
                        fbFrame_ = 0;
                    }
                    if (ensureThemeFbMapped() && peekThemeFrame() > 0) {
                        sceneItem_->setSource(fbSlot0_, fbSlot1_, fbW_, fbH_, shmMap_, fbDoubleBuf_);
                        if (!inThemeScene_) {
                            classifySceneItems();
                            enterThemeScene();
                        } else {
                            syncThemeSceneMigration();
                        }
                        if (sceneItem_) sceneItem_->update(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
                    }
                }
                suspendedSent_ = false;
                wakeGraceUntilMs_ = nowMs + 700ULL;
                lastChargeCheckMs_ = 0;
                lastSubpageCheckMs_ = 0;
                lastLangCheckMs_ = 0;
                needFullBlit_ = true;
                sendCtlByte('T');
                syncPollRate(33);
            }
        }
        return false; // NEVER consume any event on Home!
    }

    void timerEvent(QTimerEvent *ev) override
    {
        if (!ev || ev->timerId() != pollTimer_) return;
        const uint64_t nowMs = hk_monotonic_ms();

        if (!ensureSceneAttached()) {
            const bool explicitStock = (snap_.theme_magic == HK_THEME_MAGIC) &&
                                       (std::strcmp(snap_.active_theme_id, "stock") == 0);
            const bool bootWait = !explicitStock && (nowMs < bootWaitUntilMs_);
            syncPollRate(bootWait ? 20 : 100);
            return;
        }

        // 1. Refresh theme metadata early so charging view opt-in is known before yielding.
        refreshThemeSnapshot();
        const int tb = queryHostToolbar();
        if (tb != lastToolbar_) {
            lastToolbar_ = tb;
            hk_veh::setHomeToolbarState(static_cast<uint8_t>(tb & 0xFF));
            lastChargeCheckMs_ = 0;
            lastSubpageCheckMs_ = 0;
        }
        const bool guardChg = hk_guard::isShowingCharge();
        if (guardChg) {
            cachedChargeVis_ = true;
            lastChargeCheckMs_ = nowMs;
        } else if (nowMs >= lastChargeCheckMs_ + 250ULL || lastChargeCheckMs_ == 0) {
            lastChargeCheckMs_ = nowMs;
            cachedChargeVis_ = isChargeActive();
        }
        const bool chargeVis = cachedChargeVis_;
        updateHomeContext(tb, chargeVis, nowMs);

        // 2. Parked ChargeWidget: yield to stock only if the active theme lacks a charging view.
        if (chargeVis && (snap_.theme_flags & HK_TFLAG_HAS_CHARGING) == 0u) {
            tabYielding_ = false;
            if (inThemeScene_) leaveThemeScene("charge");
            pauseEngineKeepingScene();
            syncPollRate(250);
            return;
        }

        // 3. Full-screen subpages (Settings/Music/HaruKaze/EasyConnect/PasswordUL/Dialog):
        //    keep themeScene_ attached & fbMap_ resident for 0 ms zero-flash BACK return,
        //    only pause hk-theme CPU. Small corner overlays (e.g. easter eggs) are ignored.
        if (nowMs >= lastSubpageCheckMs_ + 200ULL || lastSubpageCheckMs_ == 0) {
            lastSubpageCheckMs_ = nowMs;
            cachedSubpage_ = isSubpageCovering();
        }
        if (cachedSubpage_) {
            tabYielding_ = false;
            pauseEngineKeepingScene();
            syncPollRate(250);
            return;
        }

        // 4. Yield rules:
        //    - Active incoming / outgoing / in-call states (tb in 5..7): ALWAYS yield to stockScene_.
        //      Note: call_log browsing (tb == 4) stays inside the themed phone view.
        //    - Schema-2 themes (HK_TFLAG_KEEP_ON_TABS): STAY ACTIVE across Cast/Phone/CallLog/
        //      Music/Home/Settings/HaruKaze tabs so every tab renders its themed view!
        //    - Legacy schema-1 themes: yield on non-Home tabs unless custom_tab_bar opt-in.
        const bool isActiveCall = (tb == 5 || tb == 6 || tb == 7);
        const bool keepOnTabs = (snap_.theme_flags & HK_TFLAG_KEEP_ON_TABS) != 0u;
        const bool customTabOptIn = (snap_.theme_flags & HK_TFLAG_CUSTOM_TAB_BAR) != 0u;
        const bool needYield = isActiveCall ||
                               (!keepOnTabs && ((tb == 10) || (tb != 12 && !customTabOptIn)));

        if (needYield) {
            if (inThemeScene_) leaveThemeScene("yield_call_or_tab");
            if (!tabYielding_) {
                tabYielding_ = true;
                tabYieldAtMs_ = nowMs;
                std::fprintf(stderr, "[HK-HOME] yield toolbar=%d\n", tb);
                std::fflush(stderr);
            }
            if (nowMs - tabYieldAtMs_ >= 1500ULL) {
                pauseEngineKeepingScene();
                syncPollRate(100);
            } else {
                syncPollRate(33);
            }
            return;
        }

        if (tabYielding_) {
            tabYielding_ = false;
            needFullBlit_ = true;
            std::fprintf(stderr, "[HK-HOME] resume toolbar=%d\n", tb);
            std::fflush(stderr);
        }

        if (suspendedSent_) {
            suspendedSent_ = false;
            wakeGraceUntilMs_ = nowMs + 700ULL;
            needFullBlit_ = true;
            sendCtlByte('T');
        }

        const bool healthy = isThemeHealthy(nowMs);
        if (!healthy) {
            if (inThemeScene_) {
                std::fprintf(stderr, "[HK-HOME] fail-safe restore stock (theme stale/stopped)\n");
                std::fflush(stderr);
                leaveThemeScene("failsafe");
            }
            unmapThemeFb();
            unmapThemeDirty();
            fbFrame_ = 0;
            needFullBlit_ = true;
            const bool explicitStock = (snap_.theme_magic == HK_THEME_MAGIC) &&
                                       (std::strcmp(snap_.active_theme_id, "stock") == 0);
            const bool bootWait = !explicitStock && (nowMs < bootWaitUntilMs_);
            syncPollRate(bootWait ? 20 : 100);
            return;
        }

        const int wantMs = (snap_.theme_poll_ms >= 33 && snap_.theme_poll_ms <= 250)
                         ? static_cast<int>(snap_.theme_poll_ms)
                         : 33;
        syncPollRate(wantMs);

        const quint32 frame = peekThemeFrame();
        if (frame == 0) {
            if (inThemeScene_) leaveThemeScene("no_fb");
            return;
        }

        // Throttle expensive QGraphicsScene::items() allocations to 500 ms cadence.
        if (!inThemeScene_ || nowMs >= lastClassifyMs_ + 500ULL) {
            lastClassifyMs_ = nowMs;
            const int curTotal = (stockScene_ ? stockScene_->items().size() : 0) +
                                 (themeScene_ ? themeScene_->items().size() : 0);
            if (!inThemeScene_ || ((++tickDiv_ % 2u) == 0u) || (curTotal != lastSceneCount_)) {
                classifySceneItems();
            }
            if (inThemeScene_) syncThemeSceneMigration();
        }

        if (!inThemeScene_) {
            sceneItem_->setSource(fbSlot0_, fbSlot1_, fbW_, fbH_, shmMap_, fbDoubleBuf_);
            enterThemeScene();
            needFullBlit_ = true;
            fbFrame_ = frame;
            scheduleThemePaint(true, nowMs);
            return;
        }

        sceneItem_->setSource(fbSlot0_, fbSlot1_, fbW_, fbH_, shmMap_, fbDoubleBuf_);

        if (frame != fbFrame_) {
            const bool jump = (fbFrame_ == 0) || (frame > fbFrame_ + 6) || !loadThemeDirty(frame);
            fbFrame_ = frame;
            if (jump) {
                needFullBlit_ = true;
                scheduleThemePaint(true, nowMs);
            } else {
                for (int i = 0; i < dirtyRects_.size(); ++i) {
                    pendingDirty_ += dirtyRects_.at(i);
                }
                if (!pendingDirty_.isEmpty()) scheduleThemePaint(false, nowMs);
            }
        } else if (paintDeferred_) {
            scheduleThemePaint(needFullBlit_, nowMs);
        }
    }

private:
    bool ensureSceneAttached()
    {
        if (stockScene_ && themeScene_ && sceneItem_ && view_) return true;
        if (!host_) return false;
        const QList<QGraphicsView *> views = host_->findChildren<QGraphicsView *>();
        QGraphicsView *bestView = nullptr;
        int bestCount = -1;
        for (int i = 0; i < views.size(); ++i) {
            QGraphicsView *v = views.at(i);
            if (!v || !v->scene()) continue;
            if (v->width() < kScreenW || v->height() < kScreenH) continue;
            const int cnt = v->scene()->items().size();
            if (cnt > bestCount) {
                bestCount = cnt;
                bestView = v;
            }
        }
        if (!bestView) return false;
        view_ = bestView;
        stockScene_ = bestView->scene();
        themeScene_ = new QGraphicsScene(0.0f, 0.0f, static_cast<float>(kScreenW),
                                         static_cast<float>(kScreenH));
        themeScene_->setBackgroundBrush(Qt::black);
        sceneItem_ = new HkThemeSceneItem();
        sceneItem_->onPaintDone_ = &markThemePaintDone;
        themeScene_->addItem(sceneItem_);
        qrBgItem_ = new QGraphicsRectItem();
        qrBgItem_->setBrush(Qt::white);
        qrBgItem_->setPen(Qt::NoPen);
        qrBgItem_->setZValue(15.5);
        qrBgItem_->setVisible(false);
        themeScene_->addItem(qrBgItem_);
        if (view_->viewport()) {
            view_->viewport()->installEventFilter(this);
        }
        classifySceneItems();
        std::fprintf(stderr, "[HK-HOME] scene_attached view=%p stockScene=%p themeScene=%p items=%d\n",
                     static_cast<void *>(view_.data()), static_cast<void *>(stockScene_.data()),
                     static_cast<void *>(themeScene_), bestCount);
        std::fflush(stderr);
        return true;
    }

    static bool isClipTextClass(const char *cn)
    {
        return cn && std::strstr(cn, "ClipQGraphicsTextItem") != nullptr;
    }

    HkSceneBucket classifyOne(QGraphicsItem *it, const char *cn, bool &isGear, bool &isPhone) const
    {
        isGear = false;
        isPhone = false;
        if (!it) return BKT_CONTENT;

        // 1. Named QGraphicsObject subclasses (zero fragile binary offsets; shared by AE5i & AE7)
        if (cn && cn[0]) {
            if (std::strstr(cn, "ChargeWidget"))        return BKT_PROTECT;
            if (std::strstr(cn, "DrawSOCBackground"))   return BKT_SOC_BG;
            if (std::strstr(cn, "DrawSOCProgressbar"))  return BKT_SOC_BAR;
            if (std::strstr(cn, "DrawSound"))           return BKT_SOUND;
            if (std::strstr(cn, "DrawRadar"))           return BKT_RADAR;
            if (std::strstr(cn, "DrawSportMode"))       return BKT_CONTENT;
            if (std::strstr(cn, "DrawRechargeBar"))     return BKT_CONTENT;
            if (std::strstr(cn, "DrawToolMenu"))        return BKT_CONTENT;
            if (std::strstr(cn, "ClipQGraphicsTextItem")) return BKT_CONTENT;
        }

        const QPointF p = it->pos();
        const QRectF br = it->sceneBoundingRect();
        const qreal px = br.isEmpty() ? p.x() : br.left();
        const qreal py = br.isEmpty() ? p.y() : br.top();
        const qreal bw = br.width();
        const qreal bh = br.height();

        // 1b. DrawSOCProgressbar & DrawSOCBackground omit Q_OBJECT on both AE5i 1.01.15 & AE7 1.00.61,
        //     so metaObject()->className() is "QGraphicsObject" with type() == UserType (65536).
        //     Exact verified boundingRects:
        //       - DrawSOCProgressbar: (0, 550, 315, 50)
        //       - DrawSOCBackground : (319, 557, 88, 30)
        if (it->type() >= QGraphicsItem::UserType && cn && std::strcmp(cn, "QGraphicsObject") == 0 &&
            py >= 540.0f && bh > 10.0f && bh <= 65.0f) {
            if (px <= 20.0f && bw >= 220.0f && bw <= 380.0f) return BKT_SOC_BAR;
            if (px >= 280.0f && px <= 380.0f && bw >= 40.0f && bw <= 140.0f) return BKT_SOC_BG;
        }

        // 2. Pixmap items (warnings, battery bolt, weather icon, mode icon, cruise icon vs wallpaper/tabs/park anim)
        // Verified on both AE5i (1.01.15) and AE7 (1.00.61) DashTheme01 scenes:
        //   - Every real top/bottom warning icon (8 top + 4 bottom) sits at z==0.0 and <= 96x96.
        //   - platformtheme::AnimationObj_Creat() park/unpark items (incl. 134x135 / 137x137 front wheel
        //     and (0,0)/(338,30) animation placeholders) all sit at origZ >= 1.0 (1.0/2.0/3.0).
        if (it->type() == QGraphicsPixmapItem::Type) {
            // Native EasyConnect Cast QR code (DashTheme01::drawNavigationbar @0x0b665e):
            //   - AE5i 1.01.15 parents this+0x678 under this+0x648 with z=2.0 and pos=(147.44, 214.44);
            //     raw CreateQRCode() QImage is square (typically 29..65 px or scaled up to 200 px).
            //   - Keep strict zValue/position match so park/unpark wheels (134x135) are never grabbed.
            const qreal qrZ = it->zValue();
            const QPointF sp = it->scenePos();
            const bool qrNearPos =
                (std::fabs(p.x() - 147.44) <= 38.0 && std::fabs(p.y() - 214.44) <= 38.0) ||
                (sp.x() >= 110.0 && sp.x() <= 220.0 && sp.y() >= 175.0 && sp.y() <= 265.0);
            if (it->parentItem() != nullptr) {
                if (qrNearPos && std::fabs(qrZ - 2.0) <= 0.3 &&
                    bw >= 20.0f && bh >= 20.0f && bw <= 260.0f && bh <= 260.0f &&
                    std::fabs(bw - bh) <= 24.0f) {
                    return BKT_CAST_QR;
                }
                return BKT_CONTENT;
            }
            if ((qrNearPos && std::fabs(qrZ - 2.0) <= 0.3 &&
                 bw >= 20.0f && bh >= 20.0f && bw <= 260.0f && bh <= 260.0f &&
                 std::fabs(bw - bh) <= 24.0f) ||
                (bw >= 150.0f && bh >= 150.0f && bw <= 260.0f && bh <= 260.0f &&
                 std::fabs(bw - bh) <= 24.0f &&
                 px >= 80.0f && px <= 260.0f && py >= 120.0f && py <= 310.0f)) {
                return BKT_CAST_QR;
            }
            if (bw > 96.0f || bh > 96.0f) return BKT_CONTENT;
            if (std::fabs(it->zValue()) >= 0.5f && (py < 60.0f || py >= 515.0f)) return BKT_CONTENT;
            if (it->zValue() < 0.0f) return BKT_CONTENT;

            if (py < 60.0f) {
                if (px >= 540.0f && px <= 635.0f) return BKT_MODE;
                return BKT_WARNINGS;
            }
            // READY-state hot-attach fallback: DashUiSheet() moves mode icon (this+0x7c)
            // down from top bar to (389, 86.5) [theme-4: (784, 70.5)].
            if (std::fabs(it->zValue()) < 0.5f && bw > 8.0f && bw <= 64.0f && bh > 8.0f && bh <= 64.0f &&
                py >= 65.0f && py <= 115.0f &&
                ((px >= 375.0f && px <= 415.0f) || (px >= 770.0f && px <= 810.0f))) {
                return BKT_MODE;
            }
            if (py >= 515.0f) {
                if (px >= 305.0f && px <= 355.0f) return BKT_BATTERY_FG; // charging bolt (325,563)
                if (px >= 755.0f && px <= 835.0f) return BKT_WEATHER;    // weather icon (789,544)
                if (px >= 625.0f && px <= 665.0f && py >= 535.0f) isPhone = true;
                return BKT_WARNINGS; // fault (522), tire (578), bt (634), side-stand (861,520), wifi
            }
            if (px >= 395.0f && px <= 470.0f && py >= 410.0f && py <= 475.0f) {
                return BKT_CRUISE;
            }
            return BKT_CONTENT;
        }

        // 3. Text items (non-ClipQGraphicsTextItem)
        if (it->type() == QGraphicsTextItem::Type) {
            const QGraphicsTextItem *ti = static_cast<const QGraphicsTextItem *>(it);
            const QString txt = ti->toPlainText().trimmed();
            const int fpx = ti->font().pixelSize();

            if (py < 60.0f) {
                if (txt == QLatin1String("READY") || (px >= 420.0f && px <= 540.0f)) {
                    return BKT_READY;
                }
                if (px >= 610.0f && px <= 790.0f) {
                    return BKT_MODE;
                }
                if (px >= 800.0f) return BKT_CLOCK;
                return BKT_WARNINGS;
            }
            // READY-state hot-attach fallback: DashUiSheet() moves mode text (this+0xd4)
            // down from top bar to (449, 92.0) [theme-4: (844, 76.0)].
            if (py >= 65.0f && py <= 115.0f &&
                (txt == QLatin1String("ECO") || txt == QLatin1String("STREET") ||
                 txt == QLatin1String("SPORT") || txt == QLatin1String("ASSIST") ||
                 txt == QLatin1String("Eco") || txt == QLatin1String("Street") ||
                 txt == QLatin1String("Sport") || txt == QLatin1String("Assist"))) {
                return BKT_MODE;
            }
            if (py >= 530.0f) {
                if (px >= 300.0f && px < 405.0f) return BKT_BATTERY_FG; // SOC % (346,552)
                if (px >= 405.0f && px < 560.0f) return BKT_BATTERY_FG; // range km (415,547)
                if (px >= 820.0f && px < 910.0f) return BKT_WEATHER;    // ambient temp (849,547)
                if (px >= 905.0f)                return BKT_CLOCK;      // clock (929,547)
                return BKT_CLOCK;
            }
            if (px >= 450.0f && px <= 580.0f && py >= 420.0f && py <= 475.0f) {
                return BKT_CRUISE;
            }
            const bool isGearStr = (txt == QLatin1String("P") || txt == QLatin1String("H") ||
                                    txt == QLatin1String("D") || txt == QLatin1String("R") ||
                                    txt == QLatin1String("N"));
            if ((isGearStr && py >= 70.0f && py <= 200.0f) ||
                (py >= 80.0f && py <= 112.0f && px >= 440.0f && px <= 580.0f && fpx >= 40 && fpx <= 76)) {
                isGear = true;
                return BKT_GEAR;
            }
            return BKT_CONTENT;
        }

        return BKT_CONTENT;
    }

    int findEntryIdx(QGraphicsItem *it) const
    {
        for (int i = 0; i < entries_.size(); ++i) {
            if (entries_.at(i).item == it) return i;
        }
        return -1;
    }

    void classifySceneItems()
    {
        if (!stockScene_) return;
        QList<QGraphicsItem *> all = stockScene_->items();
        if (themeScene_) {
            const QList<QGraphicsItem *> thItems = themeScene_->items();
            for (int i = 0; i < thItems.size(); ++i) {
                if (thItems.at(i) != sceneItem_ && thItems.at(i) != qrBgItem_) all.append(thItems.at(i));
            }
        }
        lastSceneCount_ = (stockScene_ ? stockScene_->items().size() : 0) +
                          (themeScene_ ? themeScene_->items().size() : 0);

        for (int i = entries_.size() - 1; i >= 0; --i) {
            if (!all.contains(entries_.at(i).item)) {
                entries_.removeAt(i);
            }
        }

        int counts[15] = {};
        for (int i = 0; i < all.size(); ++i) {
            QGraphicsItem *it = all.at(i);
            if (!it || it == sceneItem_ || it == qrBgItem_) continue;

            int idx = findEntryIdx(it);
            if (idx >= 0) {
                counts[entries_.at(idx).bucket]++;
                continue;
            }

            if (it->parentItem() != nullptr) {
                // Only inspect parented QGraphicsPixmapItems for DashTheme01's native Cast QR item
                // (AE5i this+0x678 is parented under this+0x648); ignore all other child items.
                if (it->type() != QGraphicsPixmapItem::Type) continue;
                bool dummyG = false, dummyP = false;
                if (classifyOne(it, "", dummyG, dummyP) != BKT_CAST_QR) continue;
                ItemEntry e;
                e.item = it;
                e.origParent = it->parentItem();
                e.origTransMode = static_cast<QGraphicsPixmapItem *>(it)->transformationMode();
                e.bucket = BKT_CAST_QR;
                e.origZ = it->zValue();
                e.origScale = it->scale();
                e.origPos = it->pos();
                e.lastStockPos = e.origPos;
                e.inTheme = (themeScene_ && it->scene() == themeScene_);
                entries_.push_back(e);
                counts[BKT_CAST_QR]++;
                std::fprintf(stderr, "[HK-HOME] cast_qr_found parented=1 pos=(%.1f,%.1f) z=%.2f rect=%.0fx%.0f\n",
                             static_cast<double>(e.origPos.x()), static_cast<double>(e.origPos.y()),
                             static_cast<double>(e.origZ),
                             static_cast<double>(it->boundingRect().width()),
                             static_cast<double>(it->boundingRect().height()));
                std::fflush(stderr);
                continue;
            }

            QGraphicsObject *go = it->toGraphicsObject();
            const char *cn = (go && go->metaObject()) ? go->metaObject()->className() : "";
            bool isGear = false, isPhone = false;
            const HkSceneBucket bkt = classifyOne(it, cn, isGear, isPhone);

            ItemEntry e;
            e.item = it;
            e.origParent = nullptr;
            if (it->type() == QGraphicsPixmapItem::Type) {
                e.origTransMode = static_cast<QGraphicsPixmapItem *>(it)->transformationMode();
            }
            e.bucket = bkt;
            e.origZ = it->zValue();
            e.origScale = it->scale();
            e.origPos = it->pos();
            e.lastStockPos = e.origPos;
            if (bkt == BKT_MODE) {
                if (e.origPos.y() < 60.0f) {
                    e.modePinPos = e.origPos;
                } else {
                    e.modePinPos = (it->type() == QGraphicsTextItem::Type)
                        ? QPointF(638.0f, 12.0f)
                        : QPointF(580.0f, 12.0f);
                }
            }
            e.isGear = isGear;
            e.isPhoneIcon = isPhone;
            e.inTheme = (themeScene_ && it->scene() == themeScene_);
            entries_.push_back(e);
            counts[bkt]++;
        }

        if (!loggedClassify_ || lastLoggedCount_ != lastSceneCount_) {
            loggedClassify_ = true;
            lastLoggedCount_ = lastSceneCount_;
            std::fprintf(stderr,
                "[HK-HOME] scene_classified items=%d status(warn=%d sound=%d batt=%d weather=%d clock=%d mode=%d ready=%d gear=%d cruise=%d radar=%d) content_isolated=%d\n",
                all.size(), counts[BKT_WARNINGS], counts[BKT_SOUND],
                counts[BKT_SOC_BG] + counts[BKT_SOC_BAR] + counts[BKT_BATTERY_FG],
                counts[BKT_WEATHER], counts[BKT_CLOCK], counts[BKT_MODE],
                counts[BKT_READY], counts[BKT_GEAR], counts[BKT_CRUISE],
                counts[BKT_RADAR], counts[BKT_CONTENT]);
            std::fflush(stderr);
        }
    }

    float targetZForBucket(HkSceneBucket b, uint32_t mask, bool &liftToL2) const
    {
        liftToL2 = false;
        switch (b) {
            case BKT_WARNINGS:   liftToL2 = true; return 20.0f;
            case BKT_SOUND:      liftToL2 = true; return 25.0f;
            case BKT_SOC_BG:     liftToL2 = (mask & HK_SLAYER_BATTERY) != 0u; return 11.0f;
            case BKT_SOC_BAR:    liftToL2 = (mask & HK_SLAYER_BATTERY) != 0u; return 11.5f;
            case BKT_BATTERY_FG: liftToL2 = (mask & HK_SLAYER_BATTERY) != 0u; return 12.5f;
            case BKT_WEATHER:    liftToL2 = (mask & HK_SLAYER_WEATHER) != 0u; return 12.5f;
            case BKT_CLOCK:      liftToL2 = (mask & HK_SLAYER_CLOCK)   != 0u; return 12.5f;
            case BKT_RADAR:      liftToL2 = (mask & HK_SLAYER_RADAR)   != 0u; return 13.0f;
            case BKT_MODE:       liftToL2 = (mask & HK_SLAYER_MODE)    != 0u; return 14.0f;
            case BKT_READY:      liftToL2 = (mask & HK_SLAYER_READY)   != 0u; return 14.0f;
            case BKT_GEAR:       liftToL2 = (mask & HK_SLAYER_GEAR)    != 0u; return 14.0f;
            case BKT_CRUISE:     liftToL2 = (mask & HK_SLAYER_CRUISE)  != 0u; return 14.0f;
            case BKT_CAST_QR:    liftToL2 = (lastToolbar_ == 1);              return 16.0f;
            case BKT_PROTECT:    return 0.0f;
            case BKT_CONTENT:
            default:             return 0.0f;
        }
    }

    void disconnectModeSignals()
    {
        for (int i = 0; i < modeConns_.size(); ++i) {
            QObject::disconnect(modeConns_.at(i));
        }
        modeConns_.clear();
    }

    void connectModeSignals()
    {
        disconnectModeSignals();
        for (int i = 0; i < entries_.size(); ++i) {
            ItemEntry &e = entries_[i];
            if (!e.item || e.bucket != BKT_MODE || !e.inTheme) continue;
            if (QGraphicsObject *go = e.item->toGraphicsObject()) {
                modeConns_.push_back(QObject::connect(
                    go, &QGraphicsObject::xChanged, this,
                    [this]() { enforceModePins(); }));
                modeConns_.push_back(QObject::connect(
                    go, &QGraphicsObject::yChanged, this,
                    [this]() { enforceModePins(); }));
            }
        }
    }

    void enforceModePins()
    {
        if (!inThemeScene_ || pinningMode_) return;
        pinningMode_ = true;
        for (int i = 0; i < entries_.size(); ++i) {
            ItemEntry &e = entries_[i];
            if (!e.item || e.bucket != BKT_MODE || !e.inTheme) continue;
            const QPointF cur = e.item->pos();
            if (std::fabs(cur.x() - e.modePinPos.x()) > 0.5f ||
                std::fabs(cur.y() - e.modePinPos.y()) > 0.5f) {
                e.lastStockPos = cur;
                e.item->setPos(e.modePinPos);
                e.modified = true;
                if (cur.y() >= 60.0f && !e.modePinned) {
                    e.modePinned = true;
                    std::fprintf(stderr,
                                 "[HK-HOME] mode_pinned idx=%d from=(%.1f,%.1f) to=(%.1f,%.1f)\n",
                                 i, static_cast<double>(cur.x()), static_cast<double>(cur.y()),
                                 static_cast<double>(e.modePinPos.x()), static_cast<double>(e.modePinPos.y()));
                    std::fflush(stderr);
                }
            }
        }
        pinningMode_ = false;
    }

    int syncThemeSceneMigration()
    {
        if (!stockScene_ || !themeScene_) return 0;
        const uint32_t mask = (snap_.theme_canvas_h == kScreenH || snap_.theme_status_mask != 0u)
                            ? snap_.theme_status_mask
                            : HK_SLAYER_DEFAULT_MASK;
        const bool gearMove = ((mask & HK_SLAYER_GEAR) != 0u) &&
                              snap_.theme_gear_x >= 0 && snap_.theme_gear_y >= 0;

        int migrated = 0;
        bool modeChanged = false;
        bool showQrBg = false;
        const bool isVboxTheme = (std::strstr(snap_.active_theme_id, "vbox") != nullptr);
        for (int i = 0; i < entries_.size(); ++i) {
            ItemEntry &e = entries_[i];
            if (!e.item || e.bucket == BKT_PROTECT) continue;

            bool wantL2 = false;
            const float tz = targetZForBucket(e.bucket, mask, wantL2);
            if (e.bucket == BKT_CAST_QR && !e.item->isVisible()) {
                wantL2 = false;
            }
            if (wantL2 && e.bucket == BKT_WARNINGS && e.item->type() == QGraphicsPixmapItem::Type) {
                const QRectF br = e.item->sceneBoundingRect();
                if (br.width() > 96.0f || br.height() > 96.0f) wantL2 = false;
            }

            if (wantL2) {
                bool moved = false;
                if (e.item->scene() != themeScene_) {
                    if (e.bucket == BKT_CAST_QR && e.item->parentItem() != nullptr) {
                        e.item->setParentItem(nullptr);
                    }
                    if (e.item->scene() == stockScene_.data()) stockScene_->removeItem(e.item);
                    themeScene_->addItem(e.item);
                    e.inTheme = true;
                    moved = true;
                    if (e.bucket == BKT_MODE) modeChanged = true;
                }
                if (e.item->zValue() != tz) {
                    e.item->setZValue(tz);
                    e.modified = true;
                    moved = true;
                }
                if (moved) e.item->update();
                if (e.bucket == BKT_MODE) {
                    const QPointF cur = e.item->pos();
                    if (std::fabs(cur.x() - e.modePinPos.x()) > 0.5f ||
                        std::fabs(cur.y() - e.modePinPos.y()) > 0.5f) {
                        e.lastStockPos = cur;
                        pinningMode_ = true;
                        e.item->setPos(e.modePinPos);
                        pinningMode_ = false;
                        e.modified = true;
                        if (cur.y() >= 60.0f && !e.modePinned) {
                            e.modePinned = true;
                            std::fprintf(stderr,
                                         "[HK-HOME] mode_pinned idx=%d from=(%.1f,%.1f) to=(%.1f,%.1f)\n",
                                         i, static_cast<double>(cur.x()), static_cast<double>(cur.y()),
                                         static_cast<double>(e.modePinPos.x()), static_cast<double>(e.modePinPos.y()));
                            std::fflush(stderr);
                        }
                    }
                }
                if (e.isGear && gearMove) {
                    const QPointF tp(static_cast<float>(snap_.theme_gear_x),
                                     static_cast<float>(snap_.theme_gear_y));
                    if (e.item->pos() != tp) {
                        e.item->setPos(tp);
                        e.modified = true;
                    }
                }
                if (e.bucket == BKT_CAST_QR) {
                    static_cast<QGraphicsPixmapItem *>(e.item)->setTransformationMode(Qt::FastTransformation);
                    const QRectF lb = e.item->boundingRect();
                    const qreal side = std::max(lb.width(), lb.height());
                    const qreal targetSide = isVboxTheme ? 156.0 : 136.0;
                    const qreal wantScale = (side > 1.0) ? (targetSide / side) : 1.0;
                    const qreal wantX = isVboxTheme ? 156.0 : 211.0;
                    const qreal wantY = isVboxTheme ? 122.0 : 290.0;
                    const QPointF wantPos(wantX - lb.left() * wantScale, wantY - lb.top() * wantScale);
                    if (std::fabs(e.item->scale() - wantScale) > 0.005) {
                        e.item->setScale(wantScale);
                        e.modified = true;
                    }
                    if (std::fabs(e.item->pos().x() - wantPos.x()) > 0.5 ||
                        std::fabs(e.item->pos().y() - wantPos.y()) > 0.5) {
                        e.item->setPos(wantPos);
                        e.modified = true;
                    }
                    if (qrBgItem_) {
                        qrBgItem_->setRect(wantX - 8.0, wantY - 8.0, targetSide + 16.0, targetSide + 16.0);
                        showQrBg = true;
                    }
                }
                ++migrated;
            } else if (e.inTheme || e.item->scene() == themeScene_) {
                if (e.bucket == BKT_MODE) {
                    disconnectModeSignals();
                    modeChanged = true;
                }
                if (e.item->scene() == themeScene_) themeScene_->removeItem(e.item);
                if (e.origParent && stockScene_ && stockScene_->items().contains(e.origParent)) {
                    e.item->setParentItem(e.origParent);
                } else if (e.item->scene() != stockScene_.data()) {
                    stockScene_->addItem(e.item);
                }
                e.item->setZValue(e.origZ);
                if (e.bucket == BKT_CAST_QR) {
                    static_cast<QGraphicsPixmapItem *>(e.item)->setTransformationMode(e.origTransMode);
                    e.item->setScale(e.origScale);
                    e.item->setPos(e.origPos);
                }
                if (e.isGear) e.item->setPos(e.origPos);
                if (e.bucket == BKT_MODE) {
                    e.item->setPos(e.lastStockPos);
                    e.modePinned = false;
                }
                e.inTheme = false;
                e.modified = false;
            }
        }
        if (qrBgItem_) qrBgItem_->setVisible(showQrBg);
        if (modeChanged || (inThemeScene_ && modeConns_.isEmpty())) {
            connectModeSignals();
        }
        return migrated;
    }

    void enterThemeScene()
    {
        if (!view_ || !stockScene_ || !themeScene_ || !sceneItem_) return;
        const int migrated = syncThemeSceneMigration();
        sceneItem_->setZValue(0.0f);
        sceneItem_->setVisible(true);
        view_->setScene(themeScene_);
        view_->setSceneRect(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
        inThemeScene_ = true;
        activeLayering_ = true;
        connectModeSignals();
        enforceModePins();
        std::fprintf(stderr, "[HK-HOME] scene_swapped to=theme migrated=%d stock_detached=%d\n",
                     migrated, stockScene_->items().size());
        std::fflush(stderr);
    }

    void leaveThemeScene(const char *reason)
    {
        disconnectModeSignals();
        if (themeScene_) {
            for (int i = 0; i < entries_.size(); ++i) {
                ItemEntry &e = entries_[i];
                if (!e.item) continue;
                if (e.inTheme || e.item->scene() == themeScene_) {
                    if (e.item->scene() == themeScene_) themeScene_->removeItem(e.item);
                    if (stockScene_) {
                        const bool isDtor = (reason && std::strcmp(reason, "dtor") == 0);
                        if (!isDtor && e.origParent && stockScene_->items().contains(e.origParent)) {
                            e.item->setParentItem(e.origParent);
                        } else if (e.item->scene() != stockScene_.data()) {
                            stockScene_->addItem(e.item);
                        }
                        e.item->setZValue(e.origZ);
                        if (e.bucket == BKT_CAST_QR) {
                            static_cast<QGraphicsPixmapItem *>(e.item)->setTransformationMode(e.origTransMode);
                            e.item->setScale(e.origScale);
                            e.item->setPos(e.origPos);
                        }
                        if (e.isGear) e.item->setPos(e.origPos);
                        if (e.bucket == BKT_MODE) e.item->setPos(e.lastStockPos);
                    }
                    e.inTheme = false;
                    e.modified = false;
                    e.modePinned = false;
                }
            }
        }
        if (qrBgItem_) qrBgItem_->setVisible(false);
        if (sceneItem_) sceneItem_->setVisible(false);
        const bool wasTheme = inThemeScene_;
        inThemeScene_ = false;
        activeLayering_ = false;
        if (view_ && stockScene_ && view_->scene() != stockScene_.data()) {
            view_->setScene(stockScene_.data());
            view_->setSceneRect(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
            stockScene_->update(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
        }
        if (wasTheme) {
            std::fprintf(stderr, "[HK-HOME] scene_swapped to=stock reason=%s\n", reason ? reason : "?");
            std::fflush(stderr);
        }
    }

    void initCtxShm()
    {
        const int fd = ::open(HK_HOME_CTX_SHM_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return;
        struct stat st;
        if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(HkHomeCtxShm)) {
            if (::ftruncate(fd, sizeof(HkHomeCtxShm)) != 0) { ::close(fd); return; }
        }
        void *m = ::mmap(nullptr, sizeof(HkHomeCtxShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return;
        ctxMap_ = static_cast<HkHomeCtxShm *>(m);
        if (ctxMap_->magic != HK_HOME_CTX_MAGIC) {
            std::memset(ctxMap_, 0, sizeof(*ctxMap_));
            ctxMap_->magic = HK_HOME_CTX_MAGIC;
            ctxMap_->version = HK_HOME_CTX_VERSION;
            ctxMap_->toolbar_state = 12u;
            __sync_synchronize();
            ctxMap_->seq = 2u;
        }
    }

    void unmapCtxShm()
    {
        if (ctxMap_) {
            ::munmap(ctxMap_, sizeof(HkHomeCtxShm));
            ctxMap_ = nullptr;
        }
    }

    static bool isPlaceholderDashText(const QString &s)
    {
        return s.isEmpty() || s.contains(QString::fromUtf8("骑行获得")) ||
               s.contains(QString::fromUtf8("按「SET」")) || s == QLatin1String("Press");
    }

    static void copyUtf8(char *dst, size_t cap, const QString &s)
    {
        if (!dst || cap == 0) return;
        const QByteArray b = s.toUtf8();
        const size_t n = std::min(cap - 1, static_cast<size_t>(b.size()));
        if (n > 0) std::memcpy(dst, b.constData(), n);
        dst[n] = '\0';
    }

    static uint8_t detectHostLangEn()
    {
        static const char *kKeys[3] = {
            "\xE5\x8D\x95\xE6\xAC\xA1\xE9\x87\x8C\xE7\xA8\x8B", // 单次里程
            "\xE4\xBB\x8A\xE6\x97\xA5\xE9\x87\x8C\xE7\xA8\x8B", // 今日里程
            "\xE8\xAE\xBE\xE7\xBD\xAE"                          // 设置
        };
        for (int i = 0; i < 3; ++i) {
            const QString src = QString::fromUtf8(kKeys[i]);
            const QString tr = QCoreApplication::translate("TrMenu", kKeys[i]);
            if (!tr.isEmpty() && tr != src) {
                bool hasAsciiLetter = false;
                for (int c = 0; c < tr.size(); ++c) {
                    const ushort u = tr.at(c).unicode();
                    if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z')) {
                        hasAsciiLetter = true;
                        break;
                    }
                }
                if (hasAsciiLetter) return 1u;
            }
        }
        return 0u;
    }

    static bool isTireUnitText(const QString &t)
    {
        return t.contains(QLatin1String("kpa"), Qt::CaseInsensitive) ||
               t.contains(QLatin1String("bar"), Qt::CaseInsensitive) ||
               t.contains(QLatin1String("psi"), Qt::CaseInsensitive) ||
               t.contains(QString::fromUtf8("°C")) ||
               t.contains(QString::fromUtf8("°F")) ||
               t.contains(QString::fromUtf8("℃")) ||
               t.contains(QString::fromUtf8("℉")) ||
               t.contains(QString::fromUtf8("胎压")) ||
               t.contains(QString::fromUtf8("胎温"));
    }

    static bool isPureDigitsText(const QString &t)
    {
        if (t.isEmpty()) return false;
        for (int i = 0; i < t.size(); ++i) {
            if (!t.at(i).isDigit()) return false;
        }
        return true;
    }

    void updateHomeContext(int tb, bool chargeVis, uint64_t nowMs)
    {
        HkHomeCtxShm next = ctx_;
        next.toolbar_state = static_cast<uint8_t>(tb & 0xFF);
        next.music_playing = (tb == 10) ? 1u : 0u;
        next.cast_connected = (tb == 2) ? 1u : 0u;
        next.reserved[0] = chargeVis ? 1u : 0u;
        if (nowMs >= lastLangCheckMs_ + 1000ULL || lastLangCheckMs_ == 0) {
            lastLangCheckMs_ = nowMs;
            cachedHostLangEn_ = detectHostLangEn();
        }
        next.reserved[1] = cachedHostLangEn_;
        if (next.reserved[2] < 1u || next.reserved[2] > 3u) next.reserved[2] = 2u; /* kPa default */

        auto scrubPoisoned = [](char *buf) {
            if (buf && buf[0] &&
                (std::strstr(buf, "kPa") || std::strstr(buf, "kpa") ||
                 std::strstr(buf, "bar") || std::strstr(buf, "BAR") ||
                 std::strstr(buf, "psi") || std::strstr(buf, "PSI") ||
                 std::strstr(buf, "\xC2\xB0""C") || std::strstr(buf, "\xC2\xB0""F"))) {
                buf[0] = '\0';
            }
        };
        scrubPoisoned(next.today_trip_str);
        scrubPoisoned(next.today_energy_str);
        scrubPoisoned(next.today_avg_str);
        scrubPoisoned(next.today_time_str);
        scrubPoisoned(next.trip1_str);
        scrubPoisoned(next.odo_str);

        if (!musicListener_) musicListener_ = new HkMusicTimeListener(this);
        if (nowMs >= lastBtTryMs_ + 2000ULL) {
            lastBtTryMs_ = nowMs;
            (void)musicListener_->tryAttach();
        }
        if (stockScene_ && (nowMs >= lastCtxScanMs_ + 300ULL || tb != ctx_.toolbar_state)) {
            lastCtxScanMs_ = nowMs;
            int foundGroup = -1;
            qreal foundGroupY = 1e9;
            QString foundGroupTxt;
            bool phoneVis = false;
            uint8_t detectedTireUnit = 0u;
            uint8_t detectedTempF = 0u;
            bool sawTempUnit = false;
            struct TextSnap { QString text; qreal py; };
            QVector<TextSnap> musicSnaps;
            QString foundTodayKm, foundTodayKwh, foundTodayAvg, foundTodayTime, foundTrip1, foundOdo, foundCruiseStr;

            // Check phone icon & native cruise target-speed text across top-level entries
            for (int i = 0; i < entries_.size(); ++i) {
                const ItemEntry &en = entries_.at(i);
                if (!en.item || !en.item->isVisible()) continue;
                if (en.isPhoneIcon) phoneVis = true;
                if (en.bucket == BKT_CRUISE && en.item->type() == QGraphicsTextItem::Type) {
                    const QString ct = static_cast<const QGraphicsTextItem *>(en.item)->toPlainText().trimmed();
                    if (!ct.isEmpty()) foundCruiseStr = ct;
                }
            }

            // Scan ALL items in stockScene_ INCLUDING child items (parentItem() != nullptr),
            // where DashTheme01's 24 ClipQGraphicsTextItem left-panel telemetry labels live!
            struct ClipSnap { QString text; qreal py; };
            QVector<ClipSnap> clips;
            const QList<QGraphicsItem *> allStock = stockScene_->items();
            for (int i = 0; i < allStock.size(); ++i) {
                QGraphicsItem *it = allStock.at(i);
                if (!it || !it->isVisible() || it->opacity() <= 0.01f) continue;
                QGraphicsObject *go = it->toGraphicsObject();
                const char *cn = (go && go->metaObject()) ? go->metaObject()->className() : "";

                if (isClipTextClass(cn) || it->type() == QGraphicsTextItem::Type) {
                    const QGraphicsTextItem *ti = static_cast<const QGraphicsTextItem *>(it);
                    const QString t = ti->toPlainText().trimmed();
                    if (t.isEmpty()) continue;
                    const QRectF br = it->sceneBoundingRect();
                    const qreal px = br.isEmpty() ? it->scenePos().x() : br.left();
                    const qreal py = br.isEmpty() ? it->scenePos().y() : br.top();

                    if (px < 360.0f && py >= 90.0f && py <= 320.0f) {
                        int gCand = -1;
                        if (t.contains(QString::fromUtf8("今日里程")) ||
                            t.contains(QLatin1String("Today Range"), Qt::CaseInsensitive) ||
                            t.contains(QLatin1String("Today dist"), Qt::CaseInsensitive))
                            gCand = 1;
                        else if (t.contains(QString::fromUtf8("前轮胎压")) ||
                                 t.contains(QLatin1String("TPMS Front"), Qt::CaseInsensitive) ||
                                 t.contains(QLatin1String("Front pressure"), Qt::CaseInsensitive) ||
                                 t.contains(QLatin1String("Front Tire"), Qt::CaseInsensitive))
                            gCand = 2;
                        else if (t.contains(QString::fromUtf8("单次里程")) ||
                                 t.compare(QLatin1String("Trip"), Qt::CaseInsensitive) == 0 ||
                                 t.startsWith(QLatin1String("Trip "), Qt::CaseInsensitive))
                            gCand = 0;
                        if (gCand >= 0 && py < foundGroupY) {
                            foundGroup = gCand;
                            foundGroupY = py;
                            foundGroupTxt = t;
                        }
                    }

                    if (isClipTextClass(cn)) {
                        const bool hasDig = !t.isEmpty() && t[0].isDigit();
                        if (hasDig && detectedTireUnit == 0u) {
                            if (t.contains(QLatin1String("kpa"), Qt::CaseInsensitive)) detectedTireUnit = 2u;
                            else if (t.contains(QLatin1String("psi"), Qt::CaseInsensitive)) detectedTireUnit = 3u;
                            else if (t.contains(QLatin1String("bar"), Qt::CaseInsensitive)) detectedTireUnit = 1u;
                        }
                        if (!sawTempUnit) {
                            if (t.contains(QString::fromUtf8("°F")) || t.contains(QString::fromUtf8("℉"))) {
                                detectedTempF = 1u; sawTempUnit = true;
                            } else if (t.contains(QString::fromUtf8("°C")) || t.contains(QString::fromUtf8("℃"))) {
                                detectedTempF = 0u; sawTempUnit = true;
                            }
                        }
                        clips.push_back({ t, py });
                    } else if (tb == 9 || tb == 10) {
                        const qreal cx = br.isEmpty() ? it->scenePos().x() : br.center().x();
                        if (cx >= 40.0f && cx <= 420.0f && py >= 325.0f && py <= 435.0f &&
                            !isPlaceholderDashText(t) &&
                            t != QString::fromUtf8("音乐") && t != QLatin1String("Music") &&
                            t != QString::fromUtf8("蓝牙未连接") && t != QString::fromUtf8("未连接") &&
                            t != QString::fromUtf8("请连接手机") && t != QString::fromUtf8("请连接手机蓝牙") &&
                            !t.contains(QLatin1String("Bluetooth"), Qt::CaseInsensitive) &&
                            t.compare(QLatin1String("Disconnected"), Qt::CaseInsensitive) != 0) {
                            musicSnaps.push_back({ t, py });
                        }
                    }
                }
            }
            for (int i = 0; i < clips.size(); ++i) {
                const QString &t = clips.at(i).text;
                const qreal py = clips.at(i).py;
                if (isPlaceholderDashText(t) || isTireUnitText(t)) continue;
                const bool hasKm  = t.contains(QLatin1String("km"), Qt::CaseInsensitive) ||
                                    t.contains(QLatin1String("mi"), Qt::CaseInsensitive);
                const bool hasWh  = t.contains(QLatin1String("wh"), Qt::CaseInsensitive);
                const bool hasKwh = t.contains(QLatin1String("kwh"), Qt::CaseInsensitive);
                const bool hasSlash = t.contains(QLatin1Char('/'));
                const bool hasTime  = t.contains(QLatin1String("min"), Qt::CaseInsensitive) ||
                                      t.contains(QLatin1Char('h')) || t.contains(QLatin1Char('H')) ||
                                      t.contains(QLatin1Char(':'));
                const bool isDist = hasKm && !hasWh && !t.contains(QLatin1String("min"), Qt::CaseInsensitive) &&
                                    !t.contains(QLatin1Char(':'));
                const bool isEnergyTot = hasKwh || (hasWh && !hasSlash);
                const bool isEnergyAvg = (hasWh && hasSlash) || t.contains(QLatin1String("kw/"), Qt::CaseInsensitive);
                const bool isDur = (hasTime || isPureDigitsText(t)) && !hasKm && !hasWh;

                if (foundGroup == 1) {
                    if (py >= 145.0f && py < 215.0f && isDist) foundTodayKm = t;
                    else if (py >= 225.0f && py < 295.0f && isEnergyTot) foundTodayKwh = t;
                    else if (py >= 305.0f && py < 375.0f && isEnergyAvg) foundTodayAvg = t;
                    else if (py >= 385.0f && py < 455.0f && isDur) foundTodayTime = t;
                } else if (foundGroup == 0) {
                    if (py >= 145.0f && py < 215.0f && isDist) foundTrip1 = t;
                    else if (py >= 385.0f && py < 455.0f && isDist) foundOdo = t;
                }
            }
            if (detectedTireUnit != 0u) next.reserved[2] = detectedTireUnit;
            if (sawTempUnit) next.reserved[3] = detectedTempF;

            if (foundGroup >= 0 && foundGroup != static_cast<int>(next.info_group)) {
                std::fprintf(stderr, "[HK-HOME] info_group=%d->%d label=%s\n",
                             static_cast<int>(next.info_group), foundGroup,
                             foundGroupTxt.toUtf8().constData());
                std::fflush(stderr);
                next.info_group = static_cast<uint8_t>(foundGroup);
                hk_veh::setHomeInfoGroup(next.info_group);
            }
            next.phone_connected = phoneVis ? 1u : 0u;
            if (!foundTodayKm.isEmpty())   copyUtf8(next.today_trip_str, sizeof(next.today_trip_str), foundTodayKm);
            if (!foundTodayKwh.isEmpty())  copyUtf8(next.today_energy_str, sizeof(next.today_energy_str), foundTodayKwh);
            if (!foundTodayAvg.isEmpty())  copyUtf8(next.today_avg_str, sizeof(next.today_avg_str), foundTodayAvg);
            if (!foundTodayTime.isEmpty()) copyUtf8(next.today_time_str, sizeof(next.today_time_str), foundTodayTime);
            if (!foundTrip1.isEmpty())     copyUtf8(next.trip1_str, sizeof(next.trip1_str), foundTrip1);
            if (!foundOdo.isEmpty())       copyUtf8(next.odo_str, sizeof(next.odo_str), foundOdo);
            if (tb == 9 || tb == 10) {
                // QGraphicsScene::items() returns equal-Z children in reverse insertion order, so
                // DashTheme01's artist (0x698, constructed second, y=397) always precedes title
                // (0x690, constructed first, y=357). Match by Y-band (title: 330..382, artist: 382..432)
                // so track-skip transitions or long centered titles (left < 80px) never swap them.
                QString foundMusicTitle, foundMusicArtist;
                for (int i = 0; i < musicSnaps.size(); ++i) {
                    const TextSnap &ms = musicSnaps.at(i);
                    if (ms.py >= 330.0 && ms.py < 382.0) {
                        if (foundMusicTitle.isEmpty()) foundMusicTitle = ms.text;
                    } else if (ms.py >= 382.0 && ms.py <= 435.0) {
                        if (foundMusicArtist.isEmpty()) foundMusicArtist = ms.text;
                    }
                }
                if (foundMusicTitle.isEmpty() && foundMusicArtist.isEmpty() && musicSnaps.size() >= 2) {
                    QVector<TextSnap> sorted = musicSnaps;
                    std::sort(sorted.begin(), sorted.end(), [](const TextSnap &a, const TextSnap &b) {
                        return a.py < b.py;
                    });
                    foundMusicTitle = sorted.at(0).text;
                    foundMusicArtist = sorted.at(1).text;
                }
                if (!foundMusicTitle.isEmpty()) {
                    const bool titleChanged = (std::strncmp(next.music_title, foundMusicTitle.toUtf8().constData(),
                                                            sizeof(next.music_title) - 1) != 0);
                    copyUtf8(next.music_title, sizeof(next.music_title), foundMusicTitle);
                    if (!foundMusicArtist.isEmpty()) {
                        copyUtf8(next.music_artist, sizeof(next.music_artist), foundMusicArtist);
                    } else if (titleChanged) {
                        next.music_artist[0] = '\0';
                    }
                    if (titleChanged && musicListener_) musicListener_->reset();
                } else if (!foundMusicArtist.isEmpty()) {
                    // Mid-skip transient frame with artist only: never copy artist into music_title.
                    copyUtf8(next.music_artist, sizeof(next.music_artist), foundMusicArtist);
                } else {
                    next.music_title[0] = '\0';
                    next.music_artist[0] = '\0';
                    if (musicListener_) musicListener_->reset();
                }
            }
            if (!foundCruiseStr.isEmpty()) copyUtf8(next.cruise_str, sizeof(next.cruise_str), foundCruiseStr);
            else next.cruise_str[0] = '\0';
        }
        if (musicListener_ && musicListener_->hasTime()) {
            next.music_cur_s    = musicListener_->curS();
            next.music_tot_s    = musicListener_->totS();
            next.music_has_time = 1u;
        } else if (!next.music_title[0]) {
            next.music_cur_s    = 0u;
            next.music_tot_s    = 0u;
            next.music_has_time = 0u;
        }

        if (std::memcmp(&next.toolbar_state, &ctx_.toolbar_state, sizeof(ctx_) - 12u) != 0) {
            ctx_ = next;
            if (ctxMap_) {
                const uint32_t s = (ctxMap_->seq + 1u) | 1u;
                ctxMap_->seq = s;
                __sync_synchronize();
                ctxMap_->magic = HK_HOME_CTX_MAGIC;
                ctxMap_->version = HK_HOME_CTX_VERSION;
                ctxMap_->toolbar_state = ctx_.toolbar_state;
                ctxMap_->info_group = ctx_.info_group;
                ctxMap_->music_playing = ctx_.music_playing;
                ctxMap_->phone_connected = ctx_.phone_connected;
                ctxMap_->cast_connected = ctx_.cast_connected;
                ctxMap_->reserved[0] = ctx_.reserved[0];
                ctxMap_->reserved[1] = ctx_.reserved[1];
                ctxMap_->reserved[2] = ctx_.reserved[2];
                ctxMap_->reserved[3] = ctx_.reserved[3];
                ctxMap_->mono_ms = nowMs;
                std::memcpy(ctxMap_->music_title, ctx_.music_title, sizeof(ctx_.music_title));
                std::memcpy(ctxMap_->music_artist, ctx_.music_artist, sizeof(ctx_.music_artist));
                std::memcpy(ctxMap_->today_trip_str, ctx_.today_trip_str, sizeof(ctx_.today_trip_str));
                std::memcpy(ctxMap_->today_energy_str, ctx_.today_energy_str, sizeof(ctx_.today_energy_str));
                std::memcpy(ctxMap_->today_avg_str, ctx_.today_avg_str, sizeof(ctx_.today_avg_str));
                std::memcpy(ctxMap_->today_time_str, ctx_.today_time_str, sizeof(ctx_.today_time_str));
                std::memcpy(ctxMap_->trip1_str, ctx_.trip1_str, sizeof(ctx_.trip1_str));
                std::memcpy(ctxMap_->odo_str, ctx_.odo_str, sizeof(ctx_.odo_str));
                ctxMap_->music_cur_s    = ctx_.music_cur_s;
                ctxMap_->music_tot_s    = ctx_.music_tot_s;
                ctxMap_->music_has_time = ctx_.music_has_time;
                std::memcpy(ctxMap_->cruise_str, ctx_.cruise_str, sizeof(ctx_.cruise_str));
                __sync_synchronize();
                ctxMap_->seq = s + 1u;
            }
        }
    }

    void resolveToolbarFn()
    {
        static const char *kSym = "_ZN11DashTheme0117getCurrentToolbarEv";
        const char *kPaths[] = {
            "/application/lib/activity/default/libdashclustoractivity.so",
            "libdashclustoractivity.so"
        };
        for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]) && !fnGetCurrentToolbar_; ++i) {
            void *h = ::dlopen(kPaths[i], RTLD_LAZY | RTLD_NOLOAD);
            if (h) {
                fnGetCurrentToolbar_ = reinterpret_cast<FnGetCurrentToolbar>(::dlsym(h, kSym));
                ::dlclose(h);
            }
        }
        if (!fnGetCurrentToolbar_) {
            fnGetCurrentToolbar_ = reinterpret_cast<FnGetCurrentToolbar>(::dlsym(RTLD_DEFAULT, kSym));
        }
    }

    int queryHostToolbar() const
    {
        if (host_ && fnGetCurrentToolbar_) {
            return fnGetCurrentToolbar_(host_.data());
        }
        return 12;
    }

    void pauseEngineKeepingScene()
    {
        if (!suspendedSent_) {
            suspendedSent_ = true;
            sendCtlByte('P');
            if (inThemeScene_) {
                std::fprintf(stderr, "[HK-HOME] pause_only (keeping themeScene attached)\n");
                std::fflush(stderr);
            }
        }
    }

    bool isChargeActive() const
    {
        if (hk_guard::isShowingCharge()) return true;
        if (stockScene_) {
            const QList<QGraphicsItem *> all = stockScene_->items();
            for (int i = 0; i < all.size(); ++i) {
                QGraphicsItem *it = all.at(i);
                if (!it || !it->isVisible() || it->zValue() < 0.0f) continue;
                QGraphicsObject *go = it->toGraphicsObject();
                const char *cn = (go && go->metaObject()) ? go->metaObject()->className() : "";
                if (std::strstr(cn, "ChargeWidget")) return true;
            }
        }
        if (host_) {
            QWidget *top = host_->window();
            if (top && top != host_) {
                const QObjectList &kids = top->children();
                for (int i = 0; i < kids.size(); ++i) {
                    QWidget *w = qobject_cast<QWidget *>(kids.at(i));
                    if (!w || w == host_ || !w->isVisible()) continue;
                    const char *cn = w->metaObject() ? w->metaObject()->className() : "";
                    if (std::strstr(cn, "Charge")) return true;
                }
            }
        }
        return false;
    }

    static bool isSmallCornerOverlay(const QWidget *w, const char *cn)
    {
        if (cn && std::strstr(cn, "Egg")) return true;
        // Interactive easter-egg dialog is 304x260 @(720,0); never treat small overlays as blocking subpages.
        if (w && cn && std::strstr(cn, "DialogControl") && w->width() <= 400 && w->height() <= 340) {
            return true;
        }
        return false;
    }

    bool isSubpageCovering() const
    {
        if (!host_ || !host_->isVisible()) return true;
        QWidget *top = host_->window();
        if (top && top != host_) {
            const QObjectList &kids = top->children();
            for (int i = 0; i < kids.size(); ++i) {
                QWidget *w = qobject_cast<QWidget *>(kids.at(i));
                if (!w || w == host_ || !w->isVisible()) continue;
                const char *cn = w->metaObject() ? w->metaObject()->className() : "";
                if (isSmallCornerOverlay(w, cn)) continue;
                if (std::strstr(cn, "PasswordUL") || std::strstr(cn, "DialogControl") ||
                    std::strstr(cn, "Menu")) {
                    return true;
                }
            }
        }
        const QWidgetList tops = QApplication::topLevelWidgets();
        for (int i = 0; i < tops.size(); ++i) {
            QWidget *w = tops.at(i);
            if (!w || w == top || !w->isVisible()) continue;
            const char *cn = w->metaObject() ? w->metaObject()->className() : "";
            if (isSmallCornerOverlay(w, cn)) continue;
            if (std::strstr(cn, "PasswordUL") || std::strstr(cn, "DialogControl") ||
                std::strstr(cn, "Charge")) {
                return true;
            }
        }
        return false;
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

    void refreshThemeSnapshot()
    {
        if (!ensureBridgeShmMapped()) {
            std::memset(&snap_, 0, sizeof(snap_));
            return;
        }
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint32_t s1 = shmMap_->theme_state_seq;
            __sync_synchronize();
            if (s1 & 1u) continue;
            HkBridgeShm tmp;
            std::memcpy(&tmp, shmMap_, sizeof(tmp));
            __sync_synchronize();
            if (tmp.theme_state_seq == s1) {
                tmp.active_theme_id[sizeof(tmp.active_theme_id) - 1] = '\0';
                snap_ = tmp;
                return;
            }
        }
    }

    bool isThemeHealthy(uint64_t nowMs) const
    {
        if (snap_.theme_magic != HK_THEME_MAGIC) return false;
        if ((snap_.theme_flags & (HK_TFLAG_ACTIVE | HK_TFLAG_READY)) != (HK_TFLAG_ACTIVE | HK_TFLAG_READY)) return false;
        if ((snap_.theme_flags & HK_TFLAG_SUSPENDED) != 0u && nowMs >= wakeGraceUntilMs_) return false;
        if (snap_.theme_pid <= 0) return false;
        if (std::strcmp(snap_.active_theme_id, "stock") == 0 || snap_.active_theme_id[0] == '\0') return false;
        // Two-tier liveness:
        //  1) Process exit/crash (kill(pid,0) == ESRCH) -> instant fail-safe on next 33 ms tick.
        //  2) Live process hang -> 2500 ms grace (prevents false-positive stock UI flash when
        //     nice +2 hk-theme is momentarily preempted by BT/Audio/Launcher bursts).
        if (::kill(snap_.theme_pid, 0) != 0 && errno == ESRCH) return false;
        static const uint64_t kAliveHangMs = 2500ULL;
        if (nowMs >= wakeGraceUntilMs_ &&
            nowMs > snap_.theme_heartbeat_ms &&
            (nowMs - snap_.theme_heartbeat_ms) > kAliveHangMs) {
            return false;
        }
        return true;
    }

    bool ensureThemeFbMapped()
    {
        if (fbMap_ && fbPid_ == snap_.theme_pid) return true;
        unmapThemeFb();
        const int fd = ::open(HK_THEME_FB_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16) {
            ::close(fd);
            return false;
        }
        quint32 hdr[4];
        if (::pread(fd, hdr, sizeof(hdr), 0) != static_cast<ssize_t>(sizeof(hdr)) || hdr[0] != kFbMagic) {
            ::close(fd);
            return false;
        }
        const int w = static_cast<int>(hdr[1]);
        const int h = static_cast<int>(hdr[2]);
        if (w != kScreenW || (h != kScreenH && h != kSafeH)) {
            ::close(fd);
            return false;
        }
        const size_t slotBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        const bool isDbl = ((snap_.theme_flags & HK_TFLAG_DOUBLE_BUF) != 0u) &&
                           (static_cast<size_t>(st.st_size) >= 16u + slotBytes * 2u);
        const size_t want = 16u + (isDbl ? slotBytes * 2u : slotBytes);
        if (static_cast<size_t>(st.st_size) < want) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, want, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        fbMap_ = static_cast<const uchar *>(m);
        fbMapSize_ = want;
        fbSlot0_ = fbMap_ + 16;
        fbSlot1_ = isDbl ? (fbMap_ + 16 + slotBytes) : nullptr;
        fbDoubleBuf_ = isDbl;
        fbW_ = w;
        fbH_ = h;
        fbPid_ = snap_.theme_pid;
        return true;
    }

    void unmapThemeFb()
    {
        if (sceneItem_) sceneItem_->setSource(nullptr, nullptr, 0, 0, nullptr, false);
        if (fbMap_) {
            ::munmap(const_cast<uchar *>(fbMap_), fbMapSize_);
            fbMap_ = nullptr;
            fbSlot0_ = nullptr;
            fbSlot1_ = nullptr;
            fbDoubleBuf_ = false;
            fbMapSize_ = 0;
            fbW_ = 0;
            fbH_ = 0;
            fbPid_ = -1;
        }
    }

    bool ensureThemeDirtyMapped(uint64_t nowMs)
    {
        if (dirtyMap_ && dirtyPid_ == snap_.theme_pid) return true;
        unmapThemeDirty();
        if (nowMs < dirtyMissUntilMs_) return false;
        const int fd = ::open(HK_THEME_DIRTY_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT) dirtyMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<size_t>(st.st_size) < sizeof(DirtyShm)) {
            ::close(fd);
            return false;
        }
        void *m = ::mmap(nullptr, sizeof(DirtyShm), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        dirtyMap_ = static_cast<const DirtyShm *>(m);
        dirtyPid_ = snap_.theme_pid;
        return true;
    }

    void unmapThemeDirty()
    {
        if (dirtyMap_) {
            ::munmap(const_cast<DirtyShm *>(dirtyMap_), sizeof(DirtyShm));
            dirtyMap_ = nullptr;
            dirtyPid_ = -1;
        }
    }

    quint32 peekThemeFrame()
    {
        if (!fbDoubleBuf_ && shmMap_ && (shmMap_->theme_fb_write_seq & 1u) != 0u) return fbFrame_;
        if (!ensureThemeFbMapped()) return 0;
        const volatile quint32 *hdr = reinterpret_cast<const volatile quint32 *>(fbMap_);
        const quint32 magic = hdr[0], w = hdr[1], h = hdr[2], frame = hdr[3];
        __sync_synchronize();
        if (magic != kFbMagic || static_cast<int>(w) != kScreenW ||
            (static_cast<int>(h) != kScreenH && static_cast<int>(h) != kSafeH) || frame == 0) {
            return 0;
        }
        if (static_cast<int>(h) != fbH_) {
            unmapThemeFb();
            if (!ensureThemeFbMapped()) return 0;
        }
        return frame;
    }

    bool loadThemeDirty(quint32 frame)
    {
        dirtyRects_.clear();
        if (!ensureThemeDirtyMapped(hk_monotonic_ms())) return false;
        DirtyShm d;
        __sync_synchronize();
        std::memcpy(&d, dirtyMap_, sizeof(d));
        if (d.magic != kDirtyMagic || d.frame != frame || (d.flags & 1u) != 0) return false;
        const int yOff = (fbH_ == kSafeH) ? kSafeTop : 0;
        const int n = d.count < kDirtyMaxRects ? int(d.count) : int(kDirtyMaxRects);
        for (int i = 0; i < n; ++i) {
            const int x = d.r[i].x, y = d.r[i].y, w = d.r[i].w, h = d.r[i].h;
            if (w <= 0 || h <= 0 || x >= kScreenW || y >= fbH_) continue;
            dirtyRects_.push_back(QRect(x, yOff + y, std::min(w, kScreenW - x), std::min(h, fbH_ - y)));
        }
        return !dirtyRects_.isEmpty();
    }

    void scheduleThemePaint(bool full, uint64_t nowMs)
    {
        if (!sceneItem_) return;
        if (g_themePaintInFlight && nowMs - paintReqMs_ < 200ULL) {
            paintDeferred_ = true;
            return;
        }
        g_themePaintInFlight = true;
        paintReqMs_ = nowMs;
        paintDeferred_ = false;
        if (full || pendingDirty_.isEmpty()) {
            sceneItem_->update(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH));
            pendingDirty_ = QRegion();
            needFullBlit_ = false;
        } else {
            const QVector<QRect> rects = pendingDirty_.rects();
            for (int i = 0; i < rects.size(); ++i) {
                sceneItem_->update(QRectF(rects.at(i)));
            }
            pendingDirty_ = QRegion();
        }
    }

    void syncPollRate(int ms)
    {
        if (ms != pollMs_ || !pollTimer_) {
            if (pollTimer_) killTimer(pollTimer_);
            pollMs_ = ms;
            pollTimer_ = startTimer(pollMs_,
                                    pollMs_ <= 20 ? Qt::PreciseTimer : Qt::CoarseTimer);
        }
    }

    QPointer<QWidget> host_;
    QPointer<QGraphicsView> view_;
    QPointer<QGraphicsScene> stockScene_;
    QGraphicsScene *themeScene_ = nullptr;
    HkThemeSceneItem *sceneItem_ = nullptr;
    QGraphicsRectItem *qrBgItem_ = nullptr;
    QVector<ItemEntry> entries_;
    QVector<QMetaObject::Connection> modeConns_;
    bool pinningMode_ = false;
    int lastSceneCount_ = -1;
    int lastLoggedCount_ = -1;
    bool loggedClassify_ = false;
    bool inThemeScene_ = false;
    bool activeLayering_ = false;
    uint32_t tickDiv_ = 0;

    FnGetCurrentToolbar fnGetCurrentToolbar_ = nullptr;
    const HkBridgeShm *shmMap_ = nullptr;
    HkBridgeShm snap_;
    HkHomeCtxShm *ctxMap_ = nullptr;
    HkHomeCtxShm ctx_;
    uint64_t lastCtxScanMs_ = 0;
    uint64_t lastClassifyMs_ = 0;
    uint64_t lastChargeCheckMs_ = 0;
    uint64_t lastSubpageCheckMs_ = 0;
    uint64_t lastLangCheckMs_ = 0;
    bool cachedChargeVis_ = false;
    bool cachedSubpage_ = false;
    uint8_t cachedHostLangEn_ = 0;
    uint64_t lastBtTryMs_ = 0;
    HkMusicTimeListener *musicListener_ = nullptr;

    const uchar *fbMap_ = nullptr;
    const uchar *fbSlot0_ = nullptr;
    const uchar *fbSlot1_ = nullptr;
    bool fbDoubleBuf_ = false;
    size_t fbMapSize_ = 0;
    int fbW_ = 0;
    int fbH_ = 0;
    int32_t fbPid_ = -1;
    const DirtyShm *dirtyMap_ = nullptr;
    int32_t dirtyPid_ = -1;
    uint64_t dirtyMissUntilMs_ = 0;

    quint32 fbFrame_ = 0;
    QVector<QRect> dirtyRects_;
    QRegion pendingDirty_;
    bool needFullBlit_ = true;
    bool paintDeferred_ = false;
    bool suspendedSent_ = false;
    uint64_t wakeGraceUntilMs_ = 0;
    bool tabYielding_ = false;
    uint64_t tabYieldAtMs_ = 0;
    int lastToolbar_ = -1;
    uint64_t paintReqMs_ = 0;
    uint64_t bootWaitUntilMs_ = hk_monotonic_ms() + 15000ULL;
    int pollTimer_ = 0;
    int pollMs_ = 0;
};

QPointer<HkBridgeWidget> g_bridge;
QPointer<HkHomeThemeController> g_homeCtrl;

QWidget *findDashTheme01Recursive(QObject *obj)
{
    if (!obj) return nullptr;
    QWidget *w = qobject_cast<QWidget *>(obj);
    if (w && w->metaObject() && std::strstr(w->metaObject()->className(), "DashTheme01")) {
        return w;
    }
    const QObjectList &kids = obj->children();
    for (int i = 0; i < kids.size(); ++i) {
        if (QWidget *hit = findDashTheme01Recursive(kids.at(i))) return hit;
    }
    return nullptr;
}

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

extern "C" void harukaze_on_home_ready(void *dash_theme01_widget)
{
    QElapsedTimer et;
    et.start();
    hk_veh::ensureStarted();
    QWidget *dash = static_cast<QWidget *>(dash_theme01_widget);
    if (dash && !g_homeCtrl) {
        g_homeCtrl = new HkHomeThemeController(dash);
    }
    std::fprintf(stderr, "[HK-HOME] on_home_ready dash=%p ctrl=%p elapsed_us=%lld\n",
                 dash_theme01_widget, static_cast<void *>(g_homeCtrl.data()),
                 static_cast<long long>(et.nsecsElapsed() / 1000LL));
    std::fflush(stderr);
}

extern "C" void *harukaze_create_widget(void *parent_widget)
{
    hk_veh::ensureStarted();
    // Legacy-firmware fallback: discover DashTheme01 once HaruKaze Tab is opened
    if (!g_homeCtrl) {
        const QWidgetList tops = QApplication::topLevelWidgets();
        for (int i = 0; i < tops.size(); ++i) {
            if (QWidget *dash = findDashTheme01Recursive(tops.at(i))) {
                harukaze_on_home_ready(dash);
                break;
            }
        }
    }
    QWidget *parent = static_cast<QWidget *>(parent_widget);
    if (!g_bridge) {
        g_bridge = new HkBridgeWidget(parent);
    }
    if (!g_bridge) return nullptr;
    g_bridge->show();
    g_bridge->raise();
    return g_bridge.data();
}