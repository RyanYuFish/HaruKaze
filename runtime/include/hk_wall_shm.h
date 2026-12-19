#ifndef HK_WALL_SHM_H
#define HK_WALL_SHM_H

#include <stdint.h>

#define HK_WALL_MARGIN_SHM_PATH  "/tmp/hk-wall-margin.shm"
#define HK_WALL_NATIVE_PROP_PATH "/tmp/hk-native-wall.prop"
#define HK_WALL_MARGIN_MAGIC     0x4d4c5748u /* 'HWLM' */
#define HK_WALL_MARGIN_VER       1u

#define HK_WALL_SCREEN_W  1024u
#define HK_WALL_TOP_H     94u   /* y = 0..93   BoardTopBar    */
#define HK_WALL_SAFE_H    456u  /* y = 94..549 HaruKaze Shell */
#define HK_WALL_BOT_H     50u   /* y = 550..599 BoardBottomBar */
#define HK_WALL_SCREEN_H  600u

struct HkWallMarginShm {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t seq;      /* Seqlock: odd=writing, even=stable */
    uint32_t active;            /* 1=wallpaper margins active, 0=pure black #000000 */
    uint32_t top_argb[HK_WALL_SCREEN_W * HK_WALL_TOP_H]; /* RGB32 1024x94 */
    uint32_t bot_argb[HK_WALL_SCREEN_W * HK_WALL_BOT_H]; /* RGB32 1024x50 */
};

#ifdef QT_WIDGETS_LIB

#include <QtCore/qfile.h>
#include <QtCore/qobject.h>
#include <QtCore/qpointer.h>
#include <QtCore/qrect.h>
#include <QtCore/qstring.h>
#include <QtCore/qvector.h>
#include <QtGui/qimage.h>
#include <QtGui/qpainter.h>
#include <QtWidgets/qwidget.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>

namespace hk_wall {

class StatusBarWallHelper
{
public:
    void onShow(QWidget *bridge, const char *activeIpcId)
    {
        syncNativePropToTmp();
        onTick(bridge, true, activeIpcId, /*forceUpdate=*/true);
    }

    void onHide(QWidget *bridge)
    {
        Q_UNUSED(bridge);
        lastShow_ = false;
        restoreNativeBars();
    }

    void onTick(QWidget *bridge, bool bridgeVisible, const char *activeIpcId, bool forceUpdate = false)
    {
        if (!bridge) return;
        if (++propPollDiv_ >= 20) {
            propPollDiv_ = 0;
            syncNativePropToTmp();
        }
        const bool want = bridgeVisible && isShellWallpaperActive(activeIpcId);
        const uint32_t curSeq = map_ ? map_->seq : 0u;
        if (forceUpdate || want != lastShow_ || (want && curSeq != lastSeq_)) {
            lastShow_ = want;
            lastSeq_  = curSeq;
            if (want) applyNativeBarsTransparent(bridge);
            else      restoreNativeBars();
            bridge->update(QRect(0, 0, int(HK_WALL_SCREEN_W), int(HK_WALL_TOP_H)));
            bridge->update(QRect(0, int(HK_WALL_TOP_H + HK_WALL_SAFE_H),
                                 int(HK_WALL_SCREEN_W), int(HK_WALL_BOT_H)));
        }
    }

    bool needsMarginPaint(const QRect &dirty) const
    {
        return dirty.top() < int(HK_WALL_TOP_H) ||
               dirty.bottom() >= int(HK_WALL_TOP_H + HK_WALL_SAFE_H);
    }

    void paintMargins(QPainter &p, const QRect &dirty, const char *activeIpcId)
    {
        const QRect topRc(0, 0, int(HK_WALL_SCREEN_W), int(HK_WALL_TOP_H));
        const QRect botRc(0, int(HK_WALL_TOP_H + HK_WALL_SAFE_H),
                          int(HK_WALL_SCREEN_W), int(HK_WALL_BOT_H));

        if (isShellWallpaperActive(activeIpcId)) {
            const uint32_t s1 = map_->seq;
            if ((s1 & 1u) == 0u) {
                if (dirty.intersects(topRc)) {
                    const QImage topImg(reinterpret_cast<const uchar *>(map_->top_argb),
                                        int(HK_WALL_SCREEN_W), int(HK_WALL_TOP_H),
                                        int(HK_WALL_SCREEN_W * 4u), QImage::Format_RGB32);
                    p.drawImage(0, 0, topImg);
                }
                if (dirty.intersects(botRc)) {
                    const QImage botImg(reinterpret_cast<const uchar *>(map_->bot_argb),
                                        int(HK_WALL_SCREEN_W), int(HK_WALL_BOT_H),
                                        int(HK_WALL_SCREEN_W * 4u), QImage::Format_RGB32);
                    p.drawImage(0, int(HK_WALL_TOP_H + HK_WALL_SAFE_H), botImg);
                }
                return;
            }
        }
        if (dirty.intersects(topRc)) p.fillRect(topRc, Qt::black);
        if (dirty.intersects(botRc)) p.fillRect(botRc, Qt::black);
    }

private:
    struct SavedBar {
        QPointer<QWidget> w;
        bool autoFill;
        bool noSysBg;
        bool opaquePaint;
        QString styleSheet;
        bool styleChanged;
    };

    bool ensureMapped()
    {
        if (map_) return true;
        const int fd = ::open(HK_WALL_MARGIN_SHM_PATH, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        void *m = ::mmap(nullptr, sizeof(HkWallMarginShm), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        map_ = static_cast<const HkWallMarginShm *>(m);
        return true;
    }

    bool isShellWallpaperActive(const char *activeIpcId)
    {
        const bool atShell = (!activeIpcId || activeIpcId[0] == '\0' ||
                              std::strcmp(activeIpcId, "shell") == 0);
        if (!atShell || !ensureMapped()) return false;
        if (map_->magic != HK_WALL_MARGIN_MAGIC) return false;
        const uint32_t s = map_->seq;
        return ((s & 1u) == 0u) && (map_->active != 0u);
    }

    void syncNativePropToTmp()
    {
        typedef int (*PropGetFn)(const char *, char *, const char *);
        if (!propResolved_) {
            propGet_ = reinterpret_cast<PropGetFn>(::dlsym(RTLD_DEFAULT, "property_get"));
            propResolved_ = true;
        }
        if (!propGet_) return;
        char buf[128] = {};
        if (propGet_("persist.sys.wallpapername", buf, "") <= 0) buf[0] = '\0';
        if (std::strncmp(buf, lastProp_, sizeof(lastProp_) - 1) == 0 && propSyncedOnce_) return;
        std::strncpy(lastProp_, buf, sizeof(lastProp_) - 1);
        lastProp_[sizeof(lastProp_) - 1] = '\0';
        propSyncedOnce_ = true;

        QFile f(QString::fromLatin1(HK_WALL_NATIVE_PROP_PATH));
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(lastProp_, qstrlen(lastProp_));
            f.close();
        }
    }

    void applyNativeBarsTransparent(QWidget *bridge)
    {
        if (!savedBars_.isEmpty()) return;
        QWidget *topWin = bridge->window();
        if (!topWin) return;
        const QList<QWidget *> all = topWin->findChildren<QWidget *>();
        for (int i = 0; i < all.size(); ++i) {
            QWidget *w = all.at(i);
            if (!w || w == bridge || bridge->isAncestorOf(w) || w->isAncestorOf(bridge)) continue;
            const QPoint gp = w->mapTo(topWin, QPoint(0, 0));
            const QRect  gr(gp, w->size());
            const char *cls = w->metaObject()->className();
            const bool isTopBar = (gr.y() >= 0 && gr.bottom() <= 102 && gr.width() >= 900) ||
                                  (std::strstr(cls, "BoardTopBar") != nullptr);
            const bool isBotBar = (gr.y() >= 540 && gr.bottom() <= 605 && gr.width() >= 900) ||
                                  (std::strstr(cls, "BoardBottomBar") != nullptr);
            if (!isTopBar && !isBotBar) continue;

            SavedBar sb;
            sb.w            = w;
            sb.autoFill     = w->autoFillBackground();
            sb.noSysBg      = w->testAttribute(Qt::WA_NoSystemBackground);
            sb.opaquePaint  = w->testAttribute(Qt::WA_OpaquePaintEvent);
            sb.styleSheet   = w->styleSheet();
            sb.styleChanged = false;

            w->setAutoFillBackground(false);
            w->setAttribute(Qt::WA_OpaquePaintEvent, false);
            w->setAttribute(Qt::WA_NoSystemBackground, true);
            if (!sb.styleSheet.isEmpty() &&
                (sb.styleSheet.contains(QLatin1String("black"), Qt::CaseInsensitive) ||
                 sb.styleSheet.contains(QLatin1String("#000")))) {
                QString ss = sb.styleSheet;
                ss.replace(QLatin1String("#000000"), QLatin1String("transparent"), Qt::CaseInsensitive);
                ss.replace(QLatin1String("#000"), QLatin1String("transparent"), Qt::CaseInsensitive);
                ss.replace(QLatin1String("black"), QLatin1String("transparent"), Qt::CaseInsensitive);
                w->setStyleSheet(ss);
                sb.styleChanged = true;
            }
            savedBars_.append(sb);
            w->update();
        }
    }

    void restoreNativeBars()
    {
        for (int i = 0; i < savedBars_.size(); ++i) {
            QWidget *w = savedBars_[i].w.data();
            if (!w) continue;
            if (savedBars_[i].styleChanged) w->setStyleSheet(savedBars_[i].styleSheet);
            w->setAutoFillBackground(savedBars_[i].autoFill);
            w->setAttribute(Qt::WA_NoSystemBackground, savedBars_[i].noSysBg);
            w->setAttribute(Qt::WA_OpaquePaintEvent, savedBars_[i].opaquePaint);
            w->update();
        }
        savedBars_.clear();
    }

    const HkWallMarginShm *map_ = nullptr;
    uint32_t lastSeq_        = 0;
    bool     lastShow_       = false;
    bool     propResolved_   = false;
    bool     propSyncedOnce_ = false;
    int      propPollDiv_    = 20;
    int    (*propGet_)(const char *, char *, const char *) = nullptr;
    char     lastProp_[128]  = {};
    QVector<SavedBar> savedBars_;
};

inline StatusBarWallHelper &bridgeHelper()
{
    static StatusBarWallHelper inst;
    return inst;
}

} // namespace hk_wall

#endif /* QT_WIDGETS_LIB */
#endif /* HK_WALL_SHM_H */
