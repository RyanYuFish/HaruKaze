#ifndef HK_WALL_SHM_H
#define HK_WALL_SHM_H

/*
 * Lightweight native wallpaper property bridge (v0.8.10+):
 * Keeps source compatibility with hk_bridge.cpp hooks while eliminating the 576 KB
 * status-bar margin SHM and leaving native BoardTopBar/BoardBottomBar untouched (#000000).
 * Top/bottom seamless fusion is handled via pre-baked #000000 quintic gradients in hk-shell.
 */

#define HK_WALL_NATIVE_PROP_PATH "/tmp/hk-native-wall.prop"

#ifdef QT_WIDGETS_LIB

#include <QtCore/qfile.h>
#include <QtCore/qrect.h>
#include <QtGui/qpainter.h>
#include <QtWidgets/qwidget.h>

#include <dlfcn.h>
#include <cstring>

namespace hk_wall {

class StatusBarWallHelper
{
public:
    void onShow(QWidget *bridge, const char *activeIpcId)
    {
        Q_UNUSED(bridge);
        Q_UNUSED(activeIpcId);
        syncNativePropToTmp();
    }

    void onHide(QWidget *bridge)
    {
        Q_UNUSED(bridge);
    }

    void onTick(QWidget *bridge, bool bridgeVisible, const char *activeIpcId, bool forceUpdate = false)
    {
        Q_UNUSED(bridge);
        Q_UNUSED(activeIpcId);
        if (!bridgeVisible && !forceUpdate) return;
        if (forceUpdate || ++propPollDiv_ >= 20) {
            propPollDiv_ = 0;
            syncNativePropToTmp();
        }
    }

    bool needsMarginPaint(const QRect &dirty) const
    {
        Q_UNUSED(dirty);
        return false;
    }

    void paintMargins(QPainter &p, const QRect &dirty, const char *activeIpcId)
    {
        Q_UNUSED(activeIpcId);
        const QRect topRc(0, 0, 1024, 94);
        const QRect botRc(0, 550, 1024, 50);
        if (dirty.intersects(topRc)) p.fillRect(topRc, Qt::black);
        if (dirty.intersects(botRc)) p.fillRect(botRc, Qt::black);
    }

private:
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

    bool propResolved_   = false;
    bool propSyncedOnce_ = false;
    int  propPollDiv_    = 20;
    int (*propGet_)(const char *, char *, const char *) = nullptr;
    char lastProp_[128]  = {};
};

inline StatusBarWallHelper &bridgeHelper()
{
    static StatusBarWallHelper inst;
    return inst;
}

} // namespace hk_wall

#endif /* QT_WIDGETS_LIB */
#endif /* HK_WALL_SHM_H */
