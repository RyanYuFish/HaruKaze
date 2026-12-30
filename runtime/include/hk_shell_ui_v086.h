#ifndef HK_SHELL_UI_V086_H
#define HK_SHELL_UI_V086_H

/*
 * HaruKaze Shell Visual Specification (see docs/UI-DESIGN-SPEC.md):
 * 1. Pure Black Borderless Base (#000000) when wallpaper is disabled.
 * 2. Neutral Grayscale Column Hierarchy: #000000 (left) -> #121212 (center) -> #1E1E1E (right).
 * 3. Right App Info Card Aspect Ratio: Full 388x456 (QRect(624, 0, 388, 456)).
 * 4. Wallpaper Mode: Pre-baked soft-blurred backdrop with top (108px) & bottom (100px)
 *    quintic smoothstep #000000 gradients + 2x2 Bayer dithering to fuse seamlessly into
 *    the native black top/bottom status bars without touching native status-bar widgets.
 */

#include "hk_vehicle_shm.h"
#include "hk_wall_shm.h"
#include <time.h>

#include <QtCore/qdatetime.h>
#include <QtCore/qdir.h>
#include <QtCore/qdiriterator.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qrect.h>
#include <QtCore/qstring.h>
#include <QtCore/qstringlist.h>
#include <QtGui/qcolor.h>
#include <QtGui/qfont.h>
#include <QtGui/qfontmetrics.h>
#include <QtGui/qimage.h>
#include <QtGui/qimagereader.h>
#include <QtGui/qpainter.h>
#include <QtGui/qpainterpath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace hk_ui086 {

static const int kFullScreenW = 1024;
static const int kFullScreenH = 600;
static const int kViewportW   = 1024;
static const int kViewportH   = 456;
static const int kSafeOffsetY = 94;
static const int kContentMaxY = 414;
static const int kCenterX     = 212;
static const int kCenterW     = 404; // 212..616
static const int kCenterH     = 408; // y=4..412
static const int kRightCardX  = 624;
static const int kRightCardW  = 388; // Locked 388x456 native aspect ratio
static const int kRightCardH  = 456;
static const int kFooterY     = 416;
static const int kFooterH     = 40;
static const int kFooterMaxW  = 616; // Never intrudes into x=624..1012 right card

inline QRect rightCardRect()   { return QRect(kRightCardX, 0, kRightCardW, kRightCardH); }
inline QRect centerPanelRect() { return QRect(kCenterX, 4, kCenterW, kCenterH); }

inline QFont pxFont(const QString &family, int px, bool bold = false)
{
    QFont f(family);
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}

struct MonetPalette {
    int    hue;
    QColor bgBase;
    QColor centerSurface;
    QColor surfaceCard;
    QColor surfaceTile;
    QColor focusFill;
    QColor focusText;
    QColor focusSubText;
    QColor inactiveSelFill;
    QColor inactiveSelText;
    QColor switchTrackOn;
    QColor switchThumbOn;
    QColor switchTrackOff;
    QColor switchThumbOff;
    QColor accent;
    QColor onAccent;
    QColor accentBorder;
};

inline MonetPalette buildMonetFromHue(int hue, bool glassMode)
{
    if (hue < 0 || hue >= 360) hue = 210;
    MonetPalette p;
    p.hue    = hue;
    p.bgBase = QColor(0, 0, 0);

    if (glassMode) {
        p.centerSurface   = QColor(18, 18, 22, 114);
        p.surfaceCard     = QColor(28, 28, 34, 152);
        p.surfaceTile     = QColor(44, 44, 52, 146);
        p.focusFill       = QColor::fromHsl(hue, 130, 148, 118);
        p.focusText       = QColor(250, 252, 255);
        p.focusSubText    = QColor::fromHsl(hue, 58, 222);
        p.inactiveSelFill = QColor(255, 255, 255, 38);
        p.inactiveSelText = QColor(238, 242, 248);
        p.accent          = QColor::fromHsl(hue, 148, 196);
        p.onAccent        = QColor::fromHsl(hue, 60, 18);
        p.accentBorder    = QColor::fromHsl(hue, 160, 194, 182);
        p.switchTrackOn   = QColor::fromHsl(hue, 142, 184);
        p.switchThumbOn   = QColor::fromHsl(hue, 60, 18);
        p.switchTrackOff  = QColor(64, 66, 74, 192);
        p.switchThumbOff  = QColor(180, 184, 192);
    } else {
        p.centerSurface   = QColor(18, 18, 18);
        p.surfaceCard     = QColor(30, 30, 30);
        p.surfaceTile     = QColor(42, 42, 42);
        p.focusFill       = QColor(242, 242, 242);
        p.focusText       = QColor(12, 12, 12);
        p.focusSubText    = QColor(74, 74, 74);
        p.inactiveSelFill = QColor(38, 38, 38);
        p.inactiveSelText = QColor(238, 238, 238);
        p.accent          = QColor(234, 234, 234);
        p.onAccent        = QColor(16, 16, 16);
        p.accentBorder    = QColor(88, 88, 88);
        p.switchTrackOn   = QColor(236, 236, 236);
        p.switchThumbOn   = QColor(16, 16, 16);
        p.switchTrackOff  = QColor(54, 54, 54);
        p.switchThumbOff  = QColor(158, 158, 158);
    }
    return p;
}

inline void boxBlurRgb32InPlace(QImage &img, int radius, int passes)
{
    const int w = img.width(), h = img.height();
    if (w <= radius * 2 + 1 || h <= radius * 2 + 1 || radius < 1) return;
    QImage tmp(w, h, QImage::Format_RGB32);
    const int win = radius * 2 + 1;

    for (int pass = 0; pass < passes; ++pass) {
        for (int y = 0; y < h; ++y) {
            const QRgb *src = reinterpret_cast<const QRgb *>(img.constScanLine(y));
            QRgb *dst = reinterpret_cast<QRgb *>(tmp.scanLine(y));
            int sr = 0, sg = 0, sb = 0;
            for (int i = -radius; i <= radius; ++i) {
                const QRgb px = src[(i < 0) ? 0 : ((i >= w) ? (w - 1) : i)];
                sr += qRed(px); sg += qGreen(px); sb += qBlue(px);
            }
            for (int x = 0; x < w; ++x) {
                dst[x] = qRgb(sr / win, sg / win, sb / win);
                const QRgb pOut = src[std::max(0, x - radius)];
                const QRgb pIn  = src[std::min(w - 1, x + radius + 1)];
                sr += qRed(pIn) - qRed(pOut);
                sg += qGreen(pIn) - qGreen(pOut);
                sb += qBlue(pIn) - qBlue(pOut);
            }
        }
        for (int x = 0; x < w; ++x) {
            int sr = 0, sg = 0, sb = 0;
            for (int i = -radius; i <= radius; ++i) {
                const QRgb px = reinterpret_cast<const QRgb *>(
                    tmp.constScanLine((i < 0) ? 0 : ((i >= h) ? (h - 1) : i)))[x];
                sr += qRed(px); sg += qGreen(px); sb += qBlue(px);
            }
            for (int y = 0; y < h; ++y) {
                reinterpret_cast<QRgb *>(img.scanLine(y))[x] = qRgb(sr / win, sg / win, sb / win);
                const QRgb pOut = reinterpret_cast<const QRgb *>(tmp.constScanLine(std::max(0, y - radius)))[x];
                const QRgb pIn  = reinterpret_cast<const QRgb *>(tmp.constScanLine(std::min(h - 1, y + radius + 1)))[x];
                sr += qRed(pIn) - qRed(pOut);
                sg += qGreen(pIn) - qGreen(pOut);
                sb += qBlue(pIn) - qBlue(pOut);
            }
        }
    }
}

// Quintic smoothstep (C2 continuous) #000000 vertical fade + 2x2 Bayer dithering (anti-banding)
inline void applyVerticalBlackVignette(QImage &img, int topFadeH, int botFadeH)
{
    const int w = img.width();
    const int h = img.height();
    if (w <= 0 || h <= 0) return;
    static const int kBayer2x2[4] = { 0, 128, 192, 64 };

    for (int y = 0; y < h; ++y) {
        float f = 1.0f;
        if (y < topFadeH && topFadeH > 6) {
            if (y <= 3) {
                f = 0.0f;
            } else {
                const float t = static_cast<float>(y - 3) / static_cast<float>(topFadeH - 3);
                f = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            }
        }
        if (y >= h - botFadeH && botFadeH > 6) {
            if (y >= h - 4) {
                f = 0.0f;
            } else {
                const float t = static_cast<float>((h - 4) - y) / static_cast<float>(botFadeH - 4);
                const float fb = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
                if (fb < f) f = fb;
            }
        }
        if (f >= 0.999f) continue;

        const int scale255 = std::max(0, std::min(255, static_cast<int>(f * 256.0f)));
        QRgb *row = reinterpret_cast<QRgb *>(img.scanLine(y));
        if (scale255 == 0) {
            for (int x = 0; x < w; ++x) row[x] = qRgb(0, 0, 0);
            continue;
        }
        const int bRow = (y & 1) << 1;
        for (int x = 0; x < w; ++x) {
            const int dither = kBayer2x2[bRow | (x & 1)];
            const QRgb px = row[x];
            const int r = (qRed(px)   * scale255 + dither) >> 8;
            const int g = (qGreen(px) * scale255 + dither) >> 8;
            const int b = (qBlue(px)  * scale255 + dither) >> 8;
            row[x] = qRgb(r, g, b);
        }
    }
}

inline int extractDominantHue(const QImage &img)
{
    double bucketW[12] = {}, bucketS[12] = {}, bucketC[12] = {};
    const int w = img.width(), h = img.height();
    if (w <= 0 || h <= 0) return 210;
    const int stepX = std::max(1, w / 32), stepY = std::max(1, h / 18);
    for (int y = stepY / 2; y < h; y += stepY) {
        const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = stepX / 2; x < w; x += stepX) {
            int hue = 0, sat = 0, val = 0;
            QColor(row[x]).getHsv(&hue, &sat, &val);
            if (hue < 0 || sat < 40 || val < 32 || val > 246) continue;
            const int b = (hue / 30) % 12;
            const double wt = (sat / 255.0) * (0.5 + 0.5 * (val / 255.0));
            const double rad = hue * 3.14159265358979323846 / 180.0;
            bucketW[b] += wt;
            bucketS[b] += std::sin(rad) * wt;
            bucketC[b] += std::cos(rad) * wt;
        }
    }
    int best = -1;
    double bestW = 0.22;
    for (int i = 0; i < 12; ++i) {
        if (bucketW[i] > bestW) { bestW = bucketW[i]; best = i; }
    }
    if (best < 0) return 210;
    double deg = std::atan2(bucketS[best], bucketC[best]) * 180.0 / 3.14159265358979323846;
    if (deg < 0.0) deg += 360.0;
    return static_cast<int>(std::lround(deg)) % 360;
}

inline QString readNativeWallpaperProp()
{
    static const char *kPropFiles[] = {
        HK_WALL_NATIVE_PROP_PATH,
        "/data/property/persist.sys.wallpapername",
        "/media/flash/userdata/property/persist.sys.wallpapername"
    };
    for (size_t i = 0; i < sizeof(kPropFiles) / sizeof(kPropFiles[0]); ++i) {
        QFile f(QString::fromLatin1(kPropFiles[i]));
        if (f.open(QIODevice::ReadOnly)) {
            const QString val = QString::fromUtf8(f.read(128)).trimmed();
            if (!val.isEmpty() && val != QLatin1String("exit") && val != QLatin1String("null")) {
                return val;
            }
        }
    }
    return QString();
}

inline QString pickBestBgImageInDir(const QString &dirPath, const QString &preferToken = QString())
{
    QDir dir(dirPath);
    if (!dir.exists()) return QString();

    QString bestMatch;
    qint64  bestScore = -1;

    QDirIterator it(dirPath, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString fp = it.next();
        const QString lower = fp.toLower();
        if (!lower.endsWith(QLatin1String(".png")) &&
            !lower.endsWith(QLatin1String(".jpg")) &&
            !lower.endsWith(QLatin1String(".jpeg")) &&
            !lower.endsWith(QLatin1String(".bmp"))) {
            continue;
        }
        if (lower.contains(QLatin1String("card")) ||
            lower.contains(QLatin1String("thumb")) ||
            lower.contains(QLatin1String("_top.")) ||
            lower.contains(QLatin1String("_bot."))) {
            continue;
        }
        QImageReader reader(fp);
        const QSize sz = reader.size();
        if (sz.isValid() && (sz.width() < 600 || sz.height() < 340)) {
            continue;
        }
        QFileInfo fi(fp);
        if (fi.size() < 512) continue;

        qint64 score = fi.lastModified().toMSecsSinceEpoch() / 1000;
        if (!preferToken.isEmpty() && fp.contains(preferToken, Qt::CaseInsensitive)) {
            score += (1LL << 40);
        }
        if (sz.width() >= 1000 && sz.height() >= 450) {
            score += (1LL << 35);
        }
        if (score > bestScore) {
            bestScore = score;
            bestMatch = fp;
        }
    }
    return bestMatch;
}

class WallpaperGlassCache
{
public:
    WallpaperGlassCache()
        : palette_(buildMonetFromHue(210, false))
    {
    }

    bool sync(const QString &hkRoot, bool enabled, bool force = false)
    {
        const uint64_t nowMs = wallMonoMs();
        if (!enabled) {
            lastEnabled_ = false;
            syncCheckedOnce_ = true;
            lastSyncMs_ = nowMs;
            release();
            return false;
        }

        if (!force && syncCheckedOnce_ && lastEnabled_ &&
            nowMs >= lastSyncMs_ && (nowMs - lastSyncMs_) < 5000ULL) {
            return active_;
        }
        lastEnabled_ = true;
        syncCheckedOnce_ = true;
        lastSyncMs_ = nowMs;

        const QString propName = readNativeWallpaperProp();
        if (!force && active_ && propName == cachedProp_ && !cachedPath_.isEmpty()) {
            QFileInfo cfi(cachedPath_);
            if (cfi.exists() &&
                cfi.lastModified().toMSecsSinceEpoch() == cachedMtime_ &&
                cfi.size() == cachedSize_) {
                return true;
            }
        }

        const QString path = findNativeOrFallbackWallpaper(hkRoot, propName);
        if (path.isEmpty()) {
            release();
            cachedProp_ = propName;
            missingFile_ = true;
            return false;
        }
        missingFile_ = false;
        cachedProp_ = propName;

        QFileInfo fi(path);
        const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
        const qint64 fsize = fi.size();
        if (active_ && path == cachedPath_ && mtime == cachedMtime_ && fsize == cachedSize_) {
            return true;
        }

        QImage raw(path);
        if (raw.isNull() || raw.width() < 16 || raw.height() < 16) {
            release();
            return false;
        }

        // 1. Frame against full 1024x600 screen (or 1024x456 if already safe-area sized)
        QImage slice456;
        if (raw.width() == kViewportW && raw.height() == kViewportH) {
            slice456 = raw.convertToFormat(QImage::Format_RGB32);
        } else {
            QImage scaled = raw.scaled(kFullScreenW, kFullScreenH,
                                       Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
            const int ox = std::max(0, (scaled.width()  - kFullScreenW) / 2);
            const int oy = std::max(0, (scaled.height() - kFullScreenH) / 2);
            slice456 = scaled.copy(ox, oy + kSafeOffsetY, kViewportW, kViewportH)
                             .convertToFormat(QImage::Format_RGB32);
        }

        palette_ = buildMonetFromHue(extractDominantHue(slice456), true);

        // 2. Pre-bake ambient soft-blurred backdrop (1/2 res 2-pass blur + dark tint + #000000 vertical gradients)
        QImage softHalf = slice456.scaled(kViewportW / 2, kViewportH / 2,
                                          Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                  .convertToFormat(QImage::Format_RGB32);
        boxBlurRgb32InPlace(softHalf, /*radius=*/4, /*passes=*/2);
        wallSharp_ = softHalf.scaled(kViewportW, kViewportH,
                                     Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                             .convertToFormat(QImage::Format_RGB32);
        {
            QPainter sp(&wallSharp_);
            sp.fillRect(QRect(0, 0, kViewportW, kViewportH), QColor(0, 0, 0, 124));
        }
        applyVerticalBlackVignette(wallSharp_, /*topFadeH=*/108, /*botFadeH=*/100);

        // 3. Pre-bake deep frosted glass layer for capsules & cards (1/4 res 3-pass blur + matching edge fade)
        QImage deepQuarter = slice456.scaled(kViewportW / 4, kViewportH / 4,
                                             Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                     .convertToFormat(QImage::Format_RGB32);
        boxBlurRgb32InPlace(deepQuarter, /*radius=*/7, /*passes=*/3);
        wallBlur_ = deepQuarter.scaled(kViewportW, kViewportH,
                                       Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                               .convertToFormat(QImage::Format_RGB32);
        {
            QPainter bp(&wallBlur_);
            bp.fillRect(QRect(0, 0, kViewportW, kViewportH), QColor(14, 16, 22, 76));
        }
        applyVerticalBlackVignette(wallBlur_, /*topFadeH=*/84, /*botFadeH=*/76);

        cachedPath_  = path;
        cachedMtime_ = mtime;
        cachedSize_  = fsize;
        active_      = true;
        bakeStaticSurfaces();
        return true;
    }

    void release()
    {
        if (active_ || !wallSharp_.isNull() || !wallBlur_.isNull() ||
            !backdropBaked_.isNull() || !rightCardBaked_.isNull()) {
            wallSharp_      = QImage();
            wallBlur_       = QImage();
            backdropBaked_  = QImage();
            rightCardBaked_ = QImage();
        }
        active_      = false;
        cachedPath_.clear();
        cachedProp_.clear();
        cachedMtime_ = 0;
        cachedSize_  = 0;
        palette_     = buildMonetFromHue(210, false);
    }

    bool isActive() const                 { return active_; }
    bool isFileMissing() const            { return missingFile_; }
    bool isFromNativeVehicle() const      { return fromNative_; }
    const QString &activeFileName() const { return cachedPath_; }
    const MonetPalette &palette() const   { return palette_; }

    void paintBackdrop(QPainter &p, QImage &backBuf) const
    {
        if (active_ && backdropBaked_.size() == backBuf.size()) {
            std::memcpy(backBuf.bits(), backdropBaked_.constBits(),
                        static_cast<size_t>(kViewportW) * static_cast<size_t>(kViewportH) * 4u);
            return;
        }
        if (active_ && wallSharp_.size() == backBuf.size()) {
            std::memcpy(backBuf.bits(), wallSharp_.constBits(),
                        static_cast<size_t>(kViewportW) * static_cast<size_t>(kViewportH) * 4u);
        } else {
            std::memset(backBuf.bits(), 0,
                        static_cast<size_t>(kViewportW) * static_cast<size_t>(kViewportH) * 4u);
        }
        paintCenterColumnSurface(p);
    }

    void paintCenterColumnSurface(QPainter &p) const
    {
        paintLayeredRect(p, centerPanelRect(), 16.0f, palette_.centerSurface);
    }

    void paintRightCardSurface(QPainter &p) const
    {
        if (active_ && !rightCardBaked_.isNull()) {
            p.save();
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.drawImage(rightCardRect().topLeft(), rightCardBaked_);
            p.restore();
            return;
        }
        paintLayeredRect(p, rightCardRect(), 16.0f, palette_.surfaceCard);
    }

    void paintSurfaceCard(QPainter &p, const QRect &rc, qreal radius = 16.0f) const
    {
        if (rc.x() >= 600) {
            paintRightCardSurface(p);
            return;
        }
        paintLayeredRect(p, rc, radius, palette_.surfaceCard);
    }

    void paintFrostedPanel(QPainter &p, const QRect &rc, qreal radius = 16.0f) const
    {
        paintSurfaceCard(p, rc, radius);
    }

    void paintSubtleTile(QPainter &p, const QRect &rc, qreal radius = 14.0f) const
    {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath path;
        path.addRoundedRect(QRectF(rc), radius, radius);
        p.fillPath(path, palette_.surfaceTile);
        p.restore();
    }

    void paintFocusCapsule(QPainter &p, const QRect &rc, bool primaryFocus, qreal radius = 14.0f) const
    {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath path;
        path.addRoundedRect(QRectF(rc), radius, radius);

        if (active_ && !wallBlur_.isNull()) {
            p.save();
            p.setClipPath(path);
            p.drawImage(rc, wallBlur_, rc);
            p.fillPath(path, primaryFocus ? palette_.focusFill : palette_.inactiveSelFill);
            p.restore();
            if (primaryFocus) {
                p.setPen(QPen(palette_.accentBorder, 1.3f));
                p.setBrush(Qt::NoBrush);
                p.drawPath(path);
            }
        } else {
            p.fillPath(path, primaryFocus ? palette_.focusFill : palette_.inactiveSelFill);
        }
        p.restore();
    }

    void paintSelectionPill(QPainter &p, const QRect &rc, bool primaryFocus, qreal radius = 14.0f) const
    {
        paintFocusCapsule(p, rc, primaryFocus, radius);
    }

    QColor itemTitleColor(bool selected, bool primaryFocus) const
    {
        if (!selected) return QColor(236, 238, 242);
        return primaryFocus ? palette_.focusText : palette_.inactiveSelText;
    }

    QColor itemSubColor(bool selected, bool primaryFocus) const
    {
        if (!selected) return QColor(146, 150, 158);
        return primaryFocus ? palette_.focusSubText : QColor(176, 180, 188);
    }

    QColor pillTextColor(bool selected, bool primaryFocus, bool secondaryText = false) const
    {
        return secondaryText ? itemSubColor(selected, primaryFocus)
                             : itemTitleColor(selected, primaryFocus);
    }

private:
    static uint64_t wallMonoMs()
    {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 0;
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
               static_cast<uint64_t>(ts.tv_nsec / 1000000L);
    }

    void bakeStaticSurfaces()
    {
        if (!active_ || wallSharp_.isNull()) {
            backdropBaked_  = QImage();
            rightCardBaked_ = QImage();
            return;
        }
        backdropBaked_ = wallSharp_.copy();
        {
            QPainter bp(&backdropBaked_);
            paintLayeredRect(bp, centerPanelRect(), 16.0f, palette_.centerSurface);
        }
        const QRect rrc = rightCardRect();
        rightCardBaked_ = wallSharp_.copy(rrc);
        {
            QPainter rp(&rightCardBaked_);
            rp.translate(-rrc.left(), -rrc.top());
            paintLayeredRect(rp, rrc, 16.0f, palette_.surfaceCard);
        }
    }

    uint64_t lastSyncMs_      = 0;
    bool     lastEnabled_     = false;
    bool     syncCheckedOnce_ = false;
    QString  cachedProp_;
    QImage   backdropBaked_;
    QImage   rightCardBaked_;

    void paintLayeredRect(QPainter &p, const QRect &rc, qreal radius, const QColor &fillCol) const
    {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath path;
        path.addRoundedRect(QRectF(rc), radius, radius);
        if (active_ && !wallBlur_.isNull()) {
            p.save();
            p.setClipPath(path);
            p.drawImage(rc, wallBlur_, rc);
            p.fillPath(path, fillCol);
            p.restore();
        } else {
            p.fillPath(path, fillCol);
        }
        p.restore();
    }

    QString findNativeOrFallbackWallpaper(const QString &hkRoot, const QString &propName)
    {
        const QString nativeRoot = QString::fromLatin1("/media/flash/userdata/wallpaper");
        if (!propName.isEmpty()) {
            QFileInfo direct(propName.startsWith(QLatin1Char('/'))
                                 ? propName
                                 : (nativeRoot + QLatin1Char('/') + propName));
            if (direct.exists() && direct.isFile() && direct.isReadable()) {
                fromNative_ = true;
                return direct.absoluteFilePath();
            }
            if (direct.exists() && direct.isDir()) {
                const QString sub = pickBestBgImageInDir(direct.absoluteFilePath());
                if (!sub.isEmpty()) {
                    fromNative_ = true;
                    return sub;
                }
            }
        }
        const QString nativeFound = pickBestBgImageInDir(nativeRoot, propName);
        if (!nativeFound.isEmpty()) {
            fromNative_ = true;
            return nativeFound;
        }

        fromNative_ = false;
        const QString base = hkRoot.endsWith(QLatin1Char('/')) ? hkRoot : (hkRoot + QLatin1Char('/'));
        static const char *kNames[] = { "wallpaper.png", "wallpaper.jpg", "wallpaper.jpeg" };
        for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
            QFileInfo fi(base + QString::fromLatin1(kNames[i]));
            if (fi.exists() && fi.isFile() && fi.isReadable() && fi.size() > 256) {
                return fi.absoluteFilePath();
            }
        }
        return QString();
    }

    bool         active_      = false;
    bool         missingFile_ = false;
    bool         fromNative_  = false;
    QString      cachedPath_;
    qint64       cachedMtime_ = 0;
    qint64       cachedSize_  = 0;
    QImage       wallSharp_;
    QImage       wallBlur_;
    MonetPalette palette_;
};

inline void paintMaterialSwitch(QPainter &p,
                                const QRect &slotRc,
                                bool checked,
                                bool rowFocused,
                                const WallpaperGlassCache &glass)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    const MonetPalette &pal = glass.palette();
    const qreal swW = 46.0f, swH = 26.0f;
    const QRectF track(qreal(slotRc.right()) - swW, qreal(slotRc.center().y()) - swH * 0.5f, swW, swH);

    QColor trackCol, thumbCol;
    if (checked) {
        if (rowFocused && !glass.isActive()) {
            trackCol = QColor(24, 24, 24);
            thumbCol = QColor(246, 246, 246);
        } else {
            trackCol = pal.switchTrackOn;
            thumbCol = pal.switchThumbOn;
        }
    } else {
        if (rowFocused && !glass.isActive()) {
            trackCol = QColor(204, 204, 204);
            thumbCol = QColor(88, 88, 88);
        } else {
            trackCol = pal.switchTrackOff;
            thumbCol = pal.switchThumbOff;
        }
    }

    QPainterPath tp;
    tp.addRoundedRect(track, swH * 0.5f, swH * 0.5f);
    p.fillPath(tp, trackCol);

    const qreal thumbR = checked ? 9.0f : 7.0f;
    const qreal cx = checked ? (track.right() - 13.0f) : (track.left() + 13.0f);
    p.setPen(Qt::NoPen);
    p.setBrush(thumbCol);
    p.drawEllipse(QPointF(cx, track.center().y()), thumbR, thumbR);
    p.restore();
}

inline void paintActionChevron(QPainter &p, const QRect &slotRc, const QColor &col)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    const qreal cx = qreal(slotRc.right()) - 10.0f;
    const qreal cy = qreal(slotRc.center().y());
    QPainterPath ch;
    ch.moveTo(cx - 4.0f, cy - 5.5f);
    ch.lineTo(cx + 2.0f, cy);
    ch.lineTo(cx - 4.0f, cy + 5.5f);
    p.setPen(QPen(col, 2.2f, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    p.drawPath(ch);
    p.restore();
}

inline void paintVectorSettingsBadge(QPainter &p, const QRect &box, const WallpaperGlassCache &glass)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    const MonetPalette &pal = glass.palette();
    const QColor bg  = glass.isActive() ? QColor::fromHsl(pal.hue, 65, 40, 195) : QColor(48, 48, 48);
    const QColor ink = glass.isActive() ? pal.accent : QColor(242, 242, 242);

    QPainterPath bgPath;
    bgPath.addRoundedRect(QRectF(box), 16.0f, 16.0f);
    p.fillPath(bgPath, bg);

    const qreal x0 = qreal(box.left() + 13.0f);
    const qreal x1 = qreal(box.right() - 13.0f);
    const qreal ys[3]    = { qreal(box.top() + 17.0f), qreal(box.top() + 28.0f), qreal(box.top() + 39.0f) };
    const qreal knobs[3] = { qreal(box.left() + 22.0f), qreal(box.left() + 35.0f), qreal(box.left() + 25.0f) };
    const qreal r = 4.2f;

    p.setPen(QPen(ink, 2.6f, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(bg);
    for (int i = 0; i < 3; ++i) {
        if (knobs[i] - r - 2.0f > x0) p.drawLine(QPointF(x0, ys[i]), QPointF(knobs[i] - r - 1.5f, ys[i]));
        if (knobs[i] + r + 2.0f < x1) p.drawLine(QPointF(knobs[i] + r + 1.5f, ys[i]), QPointF(x1, ys[i]));
        p.drawEllipse(QPointF(knobs[i], ys[i]), r, r);
    }
    p.restore();
}

inline void paintAndroidTvSettingsList(QPainter &p,
                                       const QString &fontFamily,
                                       int selectedRow,
                                       bool listHasFocus,
                                       bool showSelection,
                                       bool imuCalibrating,
                                       const HkGuardConfig &guardCfg,
                                       const HkImuCalConfig &imuCfg,
                                       const HkVehicleShm *vehSnap,
                                       const WallpaperGlassCache &glass)
{
    p.setFont(pxFont(fontFamily, 21, true));
    p.setPen(QColor(244, 244, 246));
    p.drawText(QRect(kCenterX + 20, 14, kCenterW - 40, 30), Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("设置"));

    const bool imuOnline = vehSnap && ((vehSnap->flags & HK_VFLAG_IMU_ONLINE) != 0u);
    const uint32_t hits  = vehSnap ? vehSnap->charge_guard_hits : 0u;

    struct RowSpec { QString title; QString sub; bool isToggle; bool checked; };
    RowSpec rows[5];

    rows[0].title    = QString::fromUtf8("IMU 水平零点校准");
    rows[0].sub      = imuCalibrating
        ? QString::fromUtf8("正在采集 1.5 秒静止基准...")
        : (imuCfg.calibrated
               ? QString::fromUtf8("已标定 · 补偿仰角 %1°").arg(imuCfg.mount_pitch_deg, 0, 'f', 1)
               : (imuOnline ? QString::fromUtf8("未校准 · 扶正静止按 SET 标定")
                            : QString::fromUtf8("未校准 · 传感器当前离线")));
    rows[0].isToggle = false;
    rows[0].checked  = false;

    rows[1].title    = QString::fromUtf8("行驶充电动画保护");
    rows[1].sub      = guardCfg.charge_guard_enable
        ? QString::fromUtf8("已开启 · 本次拦截 %1 次误报").arg(hits)
        : QString::fromUtf8("已关闭");
    rows[1].isToggle = true;
    rows[1].checked  = (guardCfg.charge_guard_enable != 0u);

    rows[2].title    = QString::fromUtf8("自定义壁纸与毛玻璃");
    rows[2].sub      = !guardCfg.wallpaper_enable
        ? QString::fromUtf8("已关闭 · 纯黑无边框融合模式")
        : (glass.isActive()
               ? (glass.isFromNativeVehicle()
                      ? QString::fromUtf8("已同步原车壁纸 · 渐变柔化已启用")
                      : QString::fromUtf8("已加载自定义壁纸 · 渐变柔化已启用"))
               : QString::fromUtf8("未检测到原车壁纸 · 当前保持纯黑底"));
    rows[2].isToggle = true;
    rows[2].checked  = (guardCfg.wallpaper_enable != 0u);

    rows[3].title    = QString::fromUtf8("导出当前车况快照");
    rows[3].sub      = QString::fromUtf8("写入 userdata/harukaze/hk-vehicle.txt");
    rows[3].isToggle = false;
    rows[3].checked  = false;

    rows[4].title    = QString::fromUtf8("重启仪表界面立即生效");
    rows[4].sub      = QString::fromUtf8("仅 P 挡静止可用 · 免熄火热重载桥接库");
    rows[4].isToggle = false;
    rows[4].checked  = false;

    const QFont titleF = pxFont(fontFamily, 16, true);
    const QFont subF   = pxFont(fontFamily, 12, false);
    const QFontMetrics subFm(subF);

    for (int i = 0; i < 5; ++i) {
        const QRect rowRc(kCenterX + 12, 52 + i * 64, kCenterW - 24, 58);
        const bool sel = showSelection && (i == selectedRow);
        const bool pri = sel && listHasFocus;

        if (sel) glass.paintFocusCapsule(p, rowRc, pri, 14.0f);

        const QColor tCol = glass.itemTitleColor(sel, pri);
        const QColor sCol = glass.itemSubColor(sel, pri);
        const int textW   = rowRc.width() - (rows[i].isToggle ? 84 : 48);

        p.setFont(titleF);
        p.setPen(tCol);
        p.drawText(QRect(rowRc.left() + 16, rowRc.top() + 8, textW, 22),
                   Qt::AlignLeft | Qt::AlignVCenter, rows[i].title);

        p.setFont(subF);
        p.setPen(sCol);
        p.drawText(QRect(rowRc.left() + 16, rowRc.top() + 31, textW, 19),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   subFm.elidedText(rows[i].sub, Qt::ElideRight, textW));

        const QRect ctrlSlot(rowRc.right() - 62, rowRc.top(), 48, rowRc.height());
        if (rows[i].isToggle) paintMaterialSwitch(p, ctrlSlot, rows[i].checked, pri, glass);
        else paintActionChevron(p, ctrlSlot, sCol);
    }
}

inline void paintSettingsDetailCard(QPainter &p,
                                    const QString &fontFamily,
                                    const char *runtimeVer,
                                    int selectedRow,
                                    bool imuCalibrating,
                                    const HkGuardConfig &guardCfg,
                                    const HkImuCalConfig &imuCfg,
                                    const HkVehicleShm *vehSnap,
                                    const WallpaperGlassCache &glass)
{
    const QRect cardRc = rightCardRect(); // Full 388x456 (624, 0, 388, 456)
    glass.paintRightCardSurface(p);

    const QRect badgeRc(cardRc.left() + 24, cardRc.top() + 28, 52, 52);
    paintVectorSettingsBadge(p, badgeRc, glass);

    p.setFont(pxFont(fontFamily, 20, true));
    p.setPen(QColor(245, 245, 247));
    p.drawText(QRect(badgeRc.right() + 16, badgeRc.top() + 3, cardRc.width() - 116, 26),
               Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("HaruKaze"));

    p.setFont(pxFont(fontFamily, 13, false));
    p.setPen(QColor(152, 156, 164));
    p.drawText(QRect(badgeRc.right() + 16, badgeRc.top() + 29, cardRc.width() - 116, 20),
               Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("Runtime v%1").arg(QString::fromLatin1(runtimeVer)));

    const bool imuOnline = vehSnap && ((vehSnap->flags & HK_VFLAG_IMU_ONLINE) != 0u);
    const uint32_t hits  = vehSnap ? vehSnap->charge_guard_hits : 0u;

    QString secTitle, descBody, pillLabel;
    QColor  pillBg(56, 56, 60), pillFg(234, 236, 240);

    switch (selectedRow) {
    case 0:
        secTitle = QString::fromUtf8("水平零点标定");
        if (imuCalibrating) {
            pillLabel = QString::fromUtf8("采样中");
            pillBg = QColor(72, 52, 16); pillFg = QColor(255, 202, 92);
        } else if (imuCfg.calibrated) {
            pillLabel = QString::fromUtf8("已就绪");
            pillBg = QColor(18, 62, 42); pillFg = QColor(108, 238, 164);
        } else {
            pillLabel = imuOnline ? QString::fromUtf8("待标定") : QString::fromUtf8("传感器离线");
            if (!imuOnline) { pillBg = QColor(68, 46, 16); pillFg = QColor(250, 186, 78); }
        }
        descBody = imuCfg.calibrated
            ? QString::fromUtf8("已记录仪表安装矩阵（仰角 %1° / 横滚 %2°）。跨坐扶正静止并按 SET 可覆盖更新零位。")
                  .arg(imuCfg.mount_pitch_deg, 0, 'f', 1).arg(imuCfg.mount_roll_deg, 0, 'f', 1)
            : QString::fromUtf8("自动测算斜装仪表的重力旋转矩阵，将平地直立姿态归零，供压弯倾角与 G 值功能直接消费。");
        break;
    case 1:
        secTitle  = QString::fromUtf8("行驶态防霸屏保护");
        pillLabel = guardCfg.charge_guard_enable ? QString::fromUtf8("已拦截 %1 次").arg(hits) : QString::fromUtf8("已停用");
        descBody  = QString::fromUtf8("车辆处于 READY 或有轮速时，静默阻断第三方计量器在大回充时误触发的全屏充电动画，驻车充电不受影响。");
        break;
    case 2:
        secTitle  = QString::fromUtf8("柔化壁纸与渐变无界融合");
        pillLabel = glass.isActive()
            ? QString::fromUtf8("色相 %1°").arg(glass.palette().hue)
            : (guardCfg.wallpaper_enable ? QString::fromUtf8("未设壁纸") : QString::fromUtf8("纯黑无边框"));
        descBody  = QString::fromUtf8("自动读取原车自定义壁纸并预烘焙柔化模糊背景，上下边缘通过五次平滑黑底渐变无缝融进原车状态栏。");
        break;
    default:
        secTitle  = QString::fromUtf8("总线诊断快照");
        pillLabel = QString::fromUtf8("按 SET 写入");
        descBody  = QString::fromUtf8("将当前校准后的电压、功率、胎压、IMU 诊断链路及原始十六进制帧无损导出至 harukaze/hk-vehicle.txt。");
        break;
    }

    const QRect infoTile(cardRc.left() + 22, cardRc.top() + 108, cardRc.width() - 44, 184);
    glass.paintSubtleTile(p, infoTile, 16.0f);

    p.setFont(pxFont(fontFamily, 16, true));
    p.setPen(QColor(244, 246, 250));
    p.drawText(QRect(infoTile.left() + 18, infoTile.top() + 18, infoTile.width() - 124, 24),
               Qt::AlignLeft | Qt::AlignVCenter, secTitle);

    const QFont tagFont = pxFont(fontFamily, 12, true);
    const int tagW = std::min(104, QFontMetrics(tagFont).width(pillLabel) + 22);
    const QRect tagRc(infoTile.right() - 16 - tagW, infoTile.top() + 18, tagW, 24);
    {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath tp;
        tp.addRoundedRect(QRectF(tagRc), 12.0f, 12.0f);
        p.fillPath(tp, pillBg);
        p.setFont(tagFont);
        p.setPen(pillFg);
        p.drawText(tagRc, Qt::AlignCenter, pillLabel);
        p.restore();
    }

    p.setFont(pxFont(fontFamily, 13, false));
    p.setPen(QColor(186, 190, 198));
    p.drawText(QRect(infoTile.left() + 18, infoTile.top() + 54, infoTile.width() - 36, 114),
               Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, descBody);

    const int halfW = (infoTile.width() - 12) / 2;
    const QRect statL(infoTile.left(), infoTile.bottom() + 16, halfW, 92);
    const QRect statR(statL.right() + 12, infoTile.bottom() + 16, halfW, 92);
    glass.paintSubtleTile(p, statL, 16.0f);
    glass.paintSubtleTile(p, statR, 16.0f);

    const bool busOk = vehSnap && ((vehSnap->flags & HK_VFLAG_VALID) != 0u);
    p.setFont(pxFont(fontFamily, 12, false));
    p.setPen(QColor(146, 150, 158));
    p.drawText(QRect(statL.left() + 16, statL.top() + 16, statL.width() - 32, 18),
               Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("原车总线"));
    p.drawText(QRect(statR.left() + 16, statR.top() + 16, statR.width() - 32, 18),
               Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("姿态传感器"));

    p.setFont(pxFont(fontFamily, 16, true));
    p.setPen(QColor(240, 242, 246));
    p.drawText(QRect(statL.left() + 16, statL.top() + 44, statL.width() - 32, 26),
               Qt::AlignLeft | Qt::AlignVCenter,
               busOk ? QString::fromUtf8("%1 V · 在线").arg(vehSnap->pack_voltage_v, 0, 'f', 1)
                     : QString::fromUtf8("待机中"));
    p.drawText(QRect(statR.left() + 16, statR.top() + 44, statR.width() - 32, 26),
               Qt::AlignLeft | Qt::AlignVCenter,
               imuOnline ? QString::fromUtf8("%1° 倾角").arg(vehSnap->imu_roll_deg, 0, 'f', 1)
                         : QString::fromUtf8("未连接"));
}

inline void paintGlobalFooterBar(QPainter &p,
                                 const QString &fontFamily,
                                 const QString &guideText,
                                 const QString &noticeText,
                                 bool noticeIsWarn,
                                 const WallpaperGlassCache &glass)
{
    Q_UNUSED(glass);
    p.save();
    const QFont guideFont = pxFont(fontFamily, 14, true);
    const QFontMetrics gfm(guideFont);
    p.setFont(guideFont);
    p.setPen(QColor(196, 200, 208));

    const int maxGuideW = noticeText.isEmpty() ? (kFooterMaxW - 24) : 336;
    p.drawText(QRect(20, kFooterY, maxGuideW, kFooterH),
               Qt::AlignLeft | Qt::AlignVCenter,
               gfm.elidedText(guideText, Qt::ElideRight, maxGuideW));

    if (!noticeText.isEmpty()) {
        const QFont nf = pxFont(fontFamily, 12, true);
        const QFontMetrics nfm(nf);
        const QString clipped = nfm.elidedText(noticeText, Qt::ElideLeft, 236);
        const int pillW = nfm.width(clipped) + 22;
        const QRect pillRc(kFooterMaxW - pillW, kFooterY + 7, pillW, 26);

        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath pp;
        pp.addRoundedRect(QRectF(pillRc), 13.0f, 13.0f);
        p.fillPath(pp, noticeIsWarn ? QColor(72, 48, 14, 225) : QColor(18, 60, 38, 225));
        p.setFont(nf);
        p.setPen(noticeIsWarn ? QColor(255, 198, 88) : QColor(104, 238, 162));
        p.drawText(pillRc, Qt::AlignCenter, clipped);
    }
    p.restore();
}

inline QString buildFactoryGuideText(int focusZone, const QString &curCatId)
{
    if (focusZone == 0) return QString::fromUtf8("按「BACK」返回仪表   按「SET」选择");
    if (focusZone == 2) return QString::fromUtf8("按「BACK」返回   按「SET」确认");
    if (focusZone == 3) return QString::fromUtf8("按「BACK」保存生效   左右/SET切换");
    if (curCatId == QLatin1String("settings")) return QString::fromUtf8("按「BACK」返回   按「SET」切换");
    if (curCatId == QLatin1String("inbox"))    return QString::fromUtf8("按「BACK」返回   按「SET」管理");
    return QString::fromUtf8("按「BACK」返回   按「SET」启动   长按管理");
}

} // namespace hk_ui086

#endif // HK_SHELL_UI_V086_H
