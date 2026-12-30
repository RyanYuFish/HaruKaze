#ifndef HK_THEME_ENGINE_HPP
#define HK_THEME_ENGINE_HPP

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Multi-call entry point invoked by `hkd --theme <theme_dir>` or argv[0]="hk-theme". */
int hk_theme_main(int argc, char **argv);

/* Validate a theme directory's theme.json and home/layout.json against Safety Validator.
 * Returns 0 if valid, non-zero otherwise (writing reason to err_buf if non-null). */
int hk_theme_validate_dir(const char *theme_dir, char *err_buf, size_t err_cap);

#ifdef __cplusplus
}

#include "hk_telemetry.h"
#include <string>
#include <vector>

namespace hk_theme {

static const int kCanvasW    = 1024;
static const int kMaxCanvasH = 600;
static const int kLegacyH    = 456;

struct DirtyBox {
    int x, y, w, h;
};

/* Exposed C++ engine class for both `hkd --theme` runtime and host offline unit tests. */
class ThemeRenderer {
public:
    ThemeRenderer();
    ~ThemeRenderer();

    bool loadThemeDir(const std::string &themeDir, std::string &errOut);
    bool loadThemeDirWithConfig(const std::string &themeDir, const std::string &cfgPath, std::string &errOut);
    bool loadThemeDirFast(const std::string &themeDir, std::string &errOut);
    void finishDeferredPrewarm();
    bool isElfMode() const;
    const std::string &elfExecPath() const;
    const std::string &themeId() const;
    int  schemaVersion() const;
    int  canvasW() const;
    int  canvasH() const;
    bool wantsFps60() const;
    bool wantsChargingView() const;
    bool wantsSysStats() const;
    bool isChargingActive() const;
    bool isIntroActive() const;
    bool isCardAnimActive() const;
    bool isAnimating() const;
    bool wantsCustomTabBar() const;
    bool wantsKeepOnTabs() const;
    uint32_t statusLayerMask() const;
    int16_t  gearPosX() const;
    int16_t  gearPosY() const;
    bool freetypeLoaded() const;
    bool digitFontLoaded() const;
    bool pngLoaded() const;
    const std::string &loadedFontPath() const;
    const std::string &loadedDigitFontPath() const;

    /* Run one render tick against telemetry snapshot.
     * - didRasterize: true iff fb pixels changed (false when stationary -> zero rasterization)
     * - dirtyOut: changed bounding rectangles in [0..canvasW) x [0..canvasH) */
    void stepFrame(const hk_telem::Snapshot &snap, uint64_t nowMs, bool forceFull,
                   bool &didRasterize, std::vector<DirtyBox> &dirtyOut);

    const uint32_t *pixels() const;
    uint32_t frameCounter() const;
    /* Redirect subsequent renders directly into an mmap'd framebuffer and release internal fbBuf. */
    void attachExternalFb(uint32_t *extPixels);
    /* Switch ping-pong double-buffer target slot (no allocation). */
    void setExternalFbTarget(uint32_t *extPixels);
    /* Query whether a UTF-8 codepoint at `px` has a real FreeType glyph (host test helper). */
    bool hasCachedGlyph(uint32_t codepoint, int px) const;
    bool hasCachedDigitGlyph(uint32_t codepoint, int px) const;

private:
    struct Impl;
    Impl *impl_;
};

} // namespace hk_theme
#endif /* __cplusplus */

#endif /* HK_THEME_ENGINE_HPP */
