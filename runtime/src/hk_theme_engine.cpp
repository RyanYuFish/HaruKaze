// HaruKaze Zero-Qt System-Wide Theme Rendering Engine (`hkd --theme <theme_dir>`)
// Pure C++11, zero Qt5 link dependency, on-demand dlopen("libz.so.1" + "libfreetype.so.6" +
// "libpng16.so.16") with built-in anti-aliased glyph fallback.
// Schema 2 supports full-screen 1024x600 canvases inside DashTheme01's QGraphicsScene,
// Layer-2 status_layer masks, 6-tab themed views (tab_rail + visible_tabs), FN7 info-group
// switching (visible_groups), segmented/masked curved power ribbons, minimal bar lean/G
// gauges, and vertical/horizontal gear rails. Schema 1 (1024x456) remains 100% compatible.

#include "hk_theme_engine.hpp"
#include "hk_bridge_shm.h"
#include "hk_telemetry.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <deque>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <set>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace hk_theme {
namespace {

static const uint32_t kFbMagic    = 0x42464b48u; // 'HKFB'
static const uint32_t kDirtyMagic = 0x52444b48u; // 'HKDR'
static const int kDirtyMaxRects   = 32;
static const float kPi            = 3.14159265358979323846f;

struct DirtyRec { uint16_t x, y, w, h; };
struct DirtyShm {
    uint32_t magic, frame, flags, count;
    DirtyRec r[kDirtyMaxRects];
};

// ============================================================================
// Minimal Zero-Dependency JSON Parser
// ============================================================================
struct JVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<JVal> a;
    std::map<std::string, JVal> o;

    const JVal *get(const char *k) const {
        if (type != Obj) return nullptr;
        auto it = o.find(k);
        return it == o.end() ? nullptr : &it->second;
    }
    std::string str(const char *k, const std::string &def = "") const {
        const JVal *v = get(k);
        return (v && v->type == Str) ? v->s : def;
    }
    double num(const char *k, double def = 0.0) const {
        const JVal *v = get(k);
        return (v && v->type == Num) ? v->n : def;
    }
    int numi(const char *k, int def = 0) const {
        const JVal *v = get(k);
        return (v && v->type == Num) ? static_cast<int>(std::llround(v->n)) : def;
    }
    bool flag(const char *k, bool def = false) const {
        const JVal *v = get(k);
        return (v && v->type == Bool) ? v->b : def;
    }
};

class JParser {
public:
    JParser(const char *p, size_t n) : p_(p), end_(p + n) {}
    bool parse(JVal &out) {
        skipWs();
        if (!parseVal(out)) return false;
        skipWs();
        return p_ == end_;
    }

private:
    void skipWs() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n')) ++p_;
    }
    bool parseVal(JVal &out) {
        skipWs();
        if (p_ >= end_) return false;
        char c = *p_;
        if (c == '{') return parseObj(out);
        if (c == '[') return parseArr(out);
        if (c == '"') { out.type = JVal::Str; return parseStr(out.s); }
        if (c == 't' && end_ - p_ >= 4 && std::memcmp(p_, "true", 4) == 0) {
            p_ += 4; out.type = JVal::Bool; out.b = true; return true;
        }
        if (c == 'f' && end_ - p_ >= 5 && std::memcmp(p_, "false", 5) == 0) {
            p_ += 5; out.type = JVal::Bool; out.b = false; return true;
        }
        if (c == 'n' && end_ - p_ >= 4 && std::memcmp(p_, "null", 4) == 0) {
            p_ += 4; out.type = JVal::Null; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            char *ep = nullptr;
            double v = std::strtod(p_, &ep);
            if (ep == p_ || ep > end_) return false;
            p_ = ep;
            out.type = JVal::Num;
            out.n = v;
            return true;
        }
        return false;
    }
    static void appendUtf8(std::string &out, uint32_t cp) {
        if (cp < 0x80u) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    bool parseStr(std::string &out) {
        if (p_ >= end_ || *p_ != '"') return false;
        ++p_;
        out.clear();
        while (p_ < end_) {
            char c = *p_++;
            if (c == '"') return true;
            if (c == '\\') {
                if (p_ >= end_) return false;
                char e = *p_++;
                if (e == '"' || e == '\\' || e == '/') out.push_back(e);
                else if (e == 'n') out.push_back('\n');
                else if (e == 'r') out.push_back('\r');
                else if (e == 't') out.push_back('\t');
                else if (e == 'u' && end_ - p_ >= 4) {
                    char hex[5] = { p_[0], p_[1], p_[2], p_[3], 0 };
                    uint32_t cp = static_cast<uint32_t>(std::strtoul(hex, nullptr, 16));
                    p_ += 4;
                    appendUtf8(out, cp);
                } else return false;
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parseArr(JVal &out) {
        ++p_;
        out.type = JVal::Arr;
        out.a.clear();
        skipWs();
        if (p_ < end_ && *p_ == ']') { ++p_; return true; }
        while (p_ < end_) {
            JVal elem;
            if (!parseVal(elem)) return false;
            out.a.push_back(elem);
            skipWs();
            if (p_ < end_ && *p_ == ',') { ++p_; continue; }
            if (p_ < end_ && *p_ == ']') { ++p_; return true; }
            return false;
        }
        return false;
    }
    bool parseObj(JVal &out) {
        ++p_;
        out.type = JVal::Obj;
        out.o.clear();
        skipWs();
        if (p_ < end_ && *p_ == '}') { ++p_; return true; }
        while (p_ < end_) {
            skipWs();
            std::string key;
            if (!parseStr(key)) return false;
            skipWs();
            if (p_ >= end_ || *p_ != ':') return false;
            ++p_;
            JVal val;
            if (!parseVal(val)) return false;
            out.o[key] = val;
            skipWs();
            if (p_ < end_ && *p_ == ',') { ++p_; continue; }
            if (p_ < end_ && *p_ == '}') { ++p_; return true; }
            return false;
        }
        return false;
    }
    const char *p_;
    const char *end_;
};

static bool readFileToString(const std::string &path, std::string &out, size_t maxBytes = 2 * 1024 * 1024)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<size_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        const ssize_t r = ::read(fd, &out[got], out.size() - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        got += static_cast<size_t>(r);
    }
    ::close(fd);
    return true;
}

static uint32_t parseHexColor(const std::string &hex, uint32_t def = 0xFFFFFFFFu)
{
    if (hex.empty()) return def;
    const char *p = hex.c_str();
    if (*p == '#') ++p;
    size_t len = std::strlen(p);
    if (len != 6 && len != 8) return def;
    char *ep = nullptr;
    uint32_t v = static_cast<uint32_t>(std::strtoul(p, &ep, 16));
    if (!ep || *ep != '\0') return def;
    if (len == 6) return 0xFF000000u | v;
    return v;
}

static void preloadLibZ()
{
    static bool done = false;
    if (done) return;
    done = true;
    const char *zlibs[] = {
#ifdef __APPLE__
        "/usr/lib/libz.1.dylib",
        "libz.1.dylib",
#endif
        "/usr/local/lib/libz.so.1", "libz.so.1", "/lib/libz.so.1"
    };
    for (size_t i = 0; i < sizeof(zlibs) / sizeof(zlibs[0]); ++i) {
        if (::dlopen(zlibs[i], RTLD_NOW | RTLD_GLOBAL)) break;
    }
    /* Sunplus libfreetype.so.6.11.1 has undefined png_* symbols without DT_NEEDED libpng16.so.16;
     * preload libpng16 with RTLD_GLOBAL so dlopen(libfreetype.so.6, RTLD_NOW) always resolves them. */
    const char *plibs[] = {
#ifdef __APPLE__
        "/opt/homebrew/lib/libpng16.16.dylib",
        "/usr/local/lib/libpng16.16.dylib",
        "libpng16.16.dylib",
        "libpng16.dylib",
#endif
        "/usr/local/lib/libpng16.so.16",
        "libpng16.so.16",
        "/usr/local/lib/libpng16.so",
        "libpng16.so"
    };
    for (size_t i = 0; i < sizeof(plibs) / sizeof(plibs[0]); ++i) {
        if (::dlopen(plibs[i], RTLD_NOW | RTLD_GLOBAL)) break;
    }
}

// ============================================================================
// ARGB32 Pixel Blending, ClipBox & Software Rasterizer Helpers
// ============================================================================
struct ClipBox { int x0, y0, x1, y1; };
static ClipBox g_clip = { 0, 0, kCanvasW, kMaxCanvasH };

struct ScopedClip {
    ClipBox prev;
    ScopedClip(int x0, int y0, int x1, int y1) : prev(g_clip) {
        g_clip.x0 = std::max(0, x0);
        g_clip.y0 = std::max(0, y0);
        g_clip.x1 = std::min(kCanvasW, x1);
        g_clip.y1 = std::min(kMaxCanvasH, y1);
    }
    ~ScopedClip() { g_clip = prev; }
};

static inline uint8_t div255(uint32_t x)
{
    return static_cast<uint8_t>((x + 1u + (x >> 8)) >> 8);
}

static inline uint32_t blendPixel(uint32_t dst, uint32_t src, uint8_t alpha)
{
    if (alpha == 0) return dst;
    if (alpha == 255) return 0xFF000000u | (src & 0x00FFFFFFu);
    const uint32_t inv = 255u - alpha;
    const uint32_t r = div255(((src >> 16) & 0xFFu) * alpha + ((dst >> 16) & 0xFFu) * inv);
    const uint32_t g = div255(((src >> 8)  & 0xFFu) * alpha + ((dst >> 8)  & 0xFFu) * inv);
    const uint32_t b = div255((src & 0xFFu) * alpha + (dst & 0xFFu) * inv);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline void putPix(uint32_t *fb, int ch, int x, int y, uint32_t col, uint8_t a = 255)
{
    if (x < g_clip.x0 || x >= g_clip.x1 || x >= kCanvasW ||
        y < g_clip.y0 || y >= g_clip.y1 || y >= ch || a == 0) return;
    uint32_t &dst = fb[y * kCanvasW + x];
    dst = blendPixel(dst, col, a);
}

static void fillRect(uint32_t *fb, int ch, int x, int y, int w, int h, uint32_t col)
{
    const uint8_t a = static_cast<uint8_t>((col >> 24) & 0xFFu);
    if (a == 0 || w <= 0 || h <= 0) return;
    int x0 = std::max(g_clip.x0, x), y0 = std::max(g_clip.y0, y);
    int x1 = std::min(std::min(kCanvasW, g_clip.x1), x + w);
    int y1 = std::min(std::min(ch, g_clip.y1), y + h);
    if (x0 >= x1 || y0 >= y1) return;
    if (a == 255) {
        const uint32_t opaque = 0xFF000000u | (col & 0x00FFFFFFu);
        for (int py = y0; py < y1; ++py) {
            uint32_t *row = fb + py * kCanvasW + x0;
            for (int px = x0; px < x1; ++px) *row++ = opaque;
        }
    } else {
        for (int py = y0; py < y1; ++py) {
            uint32_t *row = fb + py * kCanvasW + x0;
            for (int px = x0; px < x1; ++px, ++row) *row = blendPixel(*row, col, a);
        }
    }
}

static void fillRoundRect(uint32_t *fb, int ch, int x, int y, int w, int h, int rad, uint32_t col)
{
    const uint8_t baseA = static_cast<uint8_t>((col >> 24) & 0xFFu);
    if (baseA == 0 || w <= 0 || h <= 0) return;
    if (rad <= 0) { fillRect(fb, ch, x, y, w, h, col); return; }
    rad = std::min(rad, std::min(w / 2, h / 2));
    int x0 = std::max(g_clip.x0, x), y0 = std::max(g_clip.y0, y);
    int x1 = std::min(std::min(kCanvasW, g_clip.x1), x + w);
    int y1 = std::min(std::min(ch, g_clip.y1), y + h);
    if (x0 >= x1 || y0 >= y1) return;
    const float fr = static_cast<float>(rad);
    for (int py = y0; py < y1; ++py) {
        const int dy = (py < y + rad) ? (y + rad - py) : ((py >= y + h - rad) ? (py - (y + h - rad - 1)) : 0);
        uint32_t *row = fb + py * kCanvasW;
        for (int px = x0; px < x1; ++px) {
            const int dx = (px < x + rad) ? (x + rad - px) : ((px >= x + w - rad) ? (px - (x + w - rad - 1)) : 0);
            if (dx == 0 || dy == 0) {
                row[px] = blendPixel(row[px], col, baseA);
            } else {
                const float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
                if (d <= fr - 0.5f) {
                    row[px] = blendPixel(row[px], col, baseA);
                } else if (d < fr + 0.5f) {
                    const float cov = fr + 0.5f - d;
                    row[px] = blendPixel(row[px], col, static_cast<uint8_t>(baseA * cov));
                }
            }
        }
    }
}

static void strokeRoundRect(uint32_t *fb, int ch, int x, int y, int w, int h, int rad, float strokeW, uint32_t col)
{
    const uint8_t baseA = static_cast<uint8_t>((col >> 24) & 0xFFu);
    if (baseA == 0 || w <= 2 || h <= 2 || strokeW <= 0.0f) return;
    rad = std::max(0, std::min(rad, std::min(w / 2, h / 2)));
    const float half = std::max(0.5f, strokeW * 0.5f);
    const int x0 = std::max(g_clip.x0, x - 1), y0 = std::max(g_clip.y0, y - 1);
    const int x1 = std::min(std::min(kCanvasW, g_clip.x1), x + w + 1);
    const int y1 = std::min(std::min(ch, g_clip.y1), y + h + 1);
    if (x0 >= x1 || y0 >= y1) return;
    const float fr = static_cast<float>(rad);
    for (int py = y0; py < y1; ++py) {
        const float dy = (py < y + rad) ? static_cast<float>(y + rad - py)
                       : ((py >= y + h - rad) ? static_cast<float>(py - (y + h - rad - 1)) : 0.0f);
        uint32_t *row = fb + py * kCanvasW;
        for (int px = x0; px < x1; ++px) {
            const float dx = (px < x + rad) ? static_cast<float>(x + rad - px)
                           : ((px >= x + w - rad) ? static_cast<float>(px - (x + w - rad - 1)) : 0.0f);
            float distFromEdge = 0.0f;
            if (dx > 0.0f && dy > 0.0f) {
                distFromEdge = std::fabs(std::sqrt(dx * dx + dy * dy) - fr);
            } else {
                const float dl = static_cast<float>(std::abs(px - x));
                const float dr = static_cast<float>(std::abs((x + w - 1) - px));
                const float dt = static_cast<float>(std::abs(py - y));
                const float db = static_cast<float>(std::abs((y + h - 1) - py));
                distFromEdge = std::min(std::min(dl, dr), std::min(dt, db));
            }
            if (distFromEdge <= half + 0.6f) {
                float cov = (distFromEdge <= half - 0.4f) ? 1.0f : (half + 0.6f - distFromEdge);
                cov = std::max(0.0f, std::min(1.0f, cov));
                row[px] = blendPixel(row[px], col, static_cast<uint8_t>(baseA * cov));
            }
        }
    }
}

static void drawLineAA(uint32_t *fb, int ch, float x0, float y0, float x1, float y1, float thick, uint32_t col)
{
    const uint8_t baseA = static_cast<uint8_t>((col >> 24) & 0xFFu);
    if (baseA == 0) return;
    const float halfT = std::max(0.5f, thick * 0.5f);
    const int minX = std::max(g_clip.x0, static_cast<int>(std::floor(std::min(x0, x1) - halfT - 1.5f)));
    const int maxX = std::min(std::min(kCanvasW, g_clip.x1) - 1, static_cast<int>(std::ceil(std::max(x0, x1) + halfT + 1.5f)));
    const int minY = std::max(g_clip.y0, static_cast<int>(std::floor(std::min(y0, y1) - halfT - 1.5f)));
    const int maxY = std::min(std::min(ch, g_clip.y1) - 1, static_cast<int>(std::ceil(std::max(y0, y1) + halfT + 1.5f)));
    if (minX > maxX || minY > maxY) return;
    const float dx = x1 - x0, dy = y1 - y0;
    const float len2 = dx * dx + dy * dy;
    if (len2 < 1e-4f) return;
    const float invLen2 = 1.0f / len2;
    for (int py = minY; py <= maxY; ++py) {
        for (int px = minX; px <= maxX; ++px) {
            const float wx = px - x0, wy = py - y0;
            float t = (wx * dx + wy * dy) * invLen2;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            const float cx = x0 + t * dx - px;
            const float cy = y0 + t * dy - py;
            const float d = std::sqrt(cx * cx + cy * cy);
            if (d <= halfT + 0.75f) {
                float cov = (d <= halfT - 0.5f) ? 1.0f : (halfT + 0.75f - d) / 1.25f;
                cov = std::max(0.0f, std::min(1.0f, cov));
                putPix(fb, ch, px, py, col, static_cast<uint8_t>(baseA * cov));
            }
        }
    }
}

static void drawCircleAA(uint32_t *fb, int ch, float cx, float cy, float r, bool filled, float strokeW, uint32_t col)
{
    const uint8_t baseA = static_cast<uint8_t>((col >> 24) & 0xFFu);
    if (baseA == 0 || r <= 0.0f) return;
    const float pad = filled ? 1.5f : (strokeW * 0.5f + 1.5f);
    const int minX = std::max(g_clip.x0, static_cast<int>(std::floor(cx - r - pad)));
    const int maxX = std::min(std::min(kCanvasW, g_clip.x1) - 1, static_cast<int>(std::ceil(cx + r + pad)));
    const int minY = std::max(g_clip.y0, static_cast<int>(std::floor(cy - r - pad)));
    const int maxY = std::min(std::min(ch, g_clip.y1) - 1, static_cast<int>(std::ceil(cy + r + pad)));
    if (minX > maxX || minY > maxY) return;
    const float halfS = std::max(0.5f, strokeW * 0.5f);
    for (int py = minY; py <= maxY; ++py) {
        const float dy = py - cy;
        for (int px = minX; px <= maxX; ++px) {
            const float dx = px - cx;
            const float d = std::sqrt(dx * dx + dy * dy);
            float cov = 0.0f;
            if (filled) {
                if (d <= r - 0.5f) cov = 1.0f;
                else if (d < r + 0.75f) cov = (r + 0.75f - d) / 1.25f;
            } else {
                const float ad = std::fabs(d - r);
                if (ad <= halfS - 0.5f) cov = 1.0f;
                else if (ad < halfS + 0.75f) cov = (halfS + 0.75f - ad) / 1.25f;
            }
            if (cov > 0.0f) {
                putPix(fb, ch, px, py, col, static_cast<uint8_t>(baseA * cov));
            }
        }
    }
}

// ============================================================================
// On-demand PNG Loader via dlopen("libpng16.so.16") (zero link-time dep)
// ============================================================================
struct ImageBuf {
    int w = 0, h = 0;
    std::vector<uint32_t> argb;
};

#define HK_PNG_IMAGE_VERSION 1u
#define HK_PNG_FORMAT_BGRA   19u /* PNG_FORMAT_FLAG_BGR(0x10) | COLOR(0x02) | ALPHA(0x01) */
struct HkPngImage {
    void     *opaque;
    uint32_t  version;
    uint32_t  width;
    uint32_t  height;
    uint32_t  format;
    uint32_t  flags;
    uint32_t  colormap_entries;
    uint32_t  warning_or_error;
    char      message[64];
};
typedef int  (*FnPngBeginRead)(HkPngImage *, const char *);
typedef int  (*FnPngFinishRead)(HkPngImage *, const void *, void *, int32_t, void *);
typedef void (*FnPngFree)(HkPngImage *);

struct PngLoader {
    void *dl = nullptr;
    FnPngBeginRead beginFn = nullptr;
    FnPngFinishRead finishFn = nullptr;
    FnPngFree freeFn = nullptr;
    bool tried = false;
    bool loaded = false;

    void init() {
        if (tried) return;
        tried = true;
        preloadLibZ();
        const char *libs[] = {
#ifdef __APPLE__
            "/opt/homebrew/lib/libpng16.16.dylib",
            "/usr/local/lib/libpng16.16.dylib",
            "libpng16.16.dylib",
            "libpng16.dylib",
#endif
            "/usr/local/lib/libpng16.so.16",
            "libpng16.so.16",
            "/usr/local/lib/libpng16.so",
            "libpng16.so"
        };
        for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]) && !dl; ++i) {
            dl = ::dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL);
        }
        if (!dl) return;
        beginFn  = reinterpret_cast<FnPngBeginRead>(::dlsym(dl, "png_image_begin_read_from_file"));
        finishFn = reinterpret_cast<FnPngFinishRead>(::dlsym(dl, "png_image_finish_read"));
        freeFn   = reinterpret_cast<FnPngFree>(::dlsym(dl, "png_image_free"));
        loaded   = (beginFn && finishFn && freeFn);
    }
    bool load(const std::string &path, ImageBuf &out) {
        init();
        if (!loaded) return false;
        HkPngImage img;
        std::memset(&img, 0, sizeof(img));
        img.version = HK_PNG_IMAGE_VERSION;
        if (!beginFn(&img, path.c_str())) return false;
        if (img.width == 0 || img.height == 0 || img.width > 2048 || img.height > 2048) {
            freeFn(&img);
            return false;
        }
        img.format = HK_PNG_FORMAT_BGRA;
        out.w = static_cast<int>(img.width);
        out.h = static_cast<int>(img.height);
        out.argb.resize(static_cast<size_t>(out.w) * static_cast<size_t>(out.h));
        const int ok = finishFn(&img, nullptr, out.argb.data(), 0, nullptr);
        freeFn(&img);
        if (!ok) { out.w = out.h = 0; out.argb.clear(); return false; }
        return true;
    }
    void unload() {
        if (dl) { ::dlclose(dl); dl = nullptr; }
        beginFn = nullptr; finishFn = nullptr; freeFn = nullptr;
        tried = false;
    }
    ~PngLoader() { unload(); }
};

static inline uint32_t sampleImageBilinear(const ImageBuf &img, int32_t sxFx, int32_t syFx)
{
    if (sxFx < 0) sxFx = 0;
    if (syFx < 0) syFx = 0;
    const int32_t maxX = (img.w - 1) << 8;
    const int32_t maxY = (img.h - 1) << 8;
    if (sxFx > maxX) sxFx = maxX;
    if (syFx > maxY) syFx = maxY;
    const int x0 = sxFx >> 8;
    const int y0 = syFx >> 8;
    const int x1 = (x0 + 1 < img.w) ? (x0 + 1) : x0;
    const int y1 = (y0 + 1 < img.h) ? (y0 + 1) : y0;
    const uint32_t fx = static_cast<uint32_t>(sxFx & 0xFF);
    const uint32_t fy = static_cast<uint32_t>(syFx & 0xFF);
    const uint32_t p00 = img.argb[y0 * img.w + x0];
    const uint32_t p10 = img.argb[y0 * img.w + x1];
    const uint32_t p01 = img.argb[y1 * img.w + x0];
    const uint32_t p11 = img.argb[y1 * img.w + x1];
    auto lerpCh = [&](int sh) -> uint32_t {
        const uint32_t a00 = (p00 >> sh) & 0xFFu;
        const uint32_t a10 = (p10 >> sh) & 0xFFu;
        const uint32_t a01 = (p01 >> sh) & 0xFFu;
        const uint32_t a11 = (p11 >> sh) & 0xFFu;
        const uint32_t top = (a00 * (256u - fx) + a10 * fx + 128u) >> 8;
        const uint32_t bot = (a01 * (256u - fx) + a11 * fx + 128u) >> 8;
        return (top * (256u - fy) + bot * fy + 128u) >> 8;
    };
    return (lerpCh(24) << 24) | (lerpCh(16) << 16) | (lerpCh(8) << 8) | lerpCh(0);
}

static void blitImageScaled(uint32_t *fb, int ch, const ImageBuf &img, int dx, int dy, int dw, int dh, uint8_t alpha = 255)
{
    if (img.w <= 0 || img.h <= 0 || dw <= 0 || dh <= 0 || alpha == 0) return;
    int x0 = std::max(g_clip.x0, dx), y0 = std::max(g_clip.y0, dy);
    int x1 = std::min(std::min(kCanvasW, g_clip.x1), dx + dw);
    int y1 = std::min(std::min(ch, g_clip.y1), dy + dh);
    if (x0 >= x1 || y0 >= y1) return;
    if (img.w == dw && img.h == dh) {
        for (int py = y0; py < y1; ++py) {
            const uint32_t *srow = img.argb.data() + (py - dy) * img.w;
            uint32_t *drow = fb + py * kCanvasW;
            for (int px = x0; px < x1; ++px) {
                const uint32_t sp = srow[px - dx];
                const uint8_t sa = (alpha == 255) ? static_cast<uint8_t>((sp >> 24) & 0xFFu)
                                                  : div255(((sp >> 24) & 0xFFu) * alpha);
                if (sa == 255u) drow[px] = sp;
                else if (sa) drow[px] = blendPixel(drow[px], sp, sa);
            }
        }
        return;
    }
    const int32_t stepX = (dw > 1 && img.w > 1) ? (((img.w - 1) << 8) / (dw - 1)) : 0;
    const int32_t stepY = (dh > 1 && img.h > 1) ? (((img.h - 1) << 8) / (dh - 1)) : 0;
    for (int py = y0; py < y1; ++py) {
        const int32_t syFx = (py - dy) * stepY;
        uint32_t *drow = fb + py * kCanvasW;
        for (int px = x0; px < x1; ++px) {
            const uint32_t sp = sampleImageBilinear(img, (px - dx) * stepX, syFx);
            const uint8_t sa = (alpha == 255) ? static_cast<uint8_t>((sp >> 24) & 0xFFu)
                                              : div255(((sp >> 24) & 0xFFu) * alpha);
            if (sa) drow[px] = blendPixel(drow[px], sp, sa);
        }
    }
}

static void blitTintedAlphaScaled(uint32_t *fb, int ch, const ImageBuf &img, int dx, int dy, int dw, int dh, uint32_t color)
{
    const uint8_t baseA = static_cast<uint8_t>((color >> 24) & 0xFFu);
    if (img.w <= 0 || img.h <= 0 || dw <= 0 || dh <= 0 || baseA == 0) return;
    int x0 = std::max(g_clip.x0, dx), y0 = std::max(g_clip.y0, dy);
    int x1 = std::min(std::min(kCanvasW, g_clip.x1), dx + dw);
    int y1 = std::min(std::min(ch, g_clip.y1), dy + dh);
    if (x0 >= x1 || y0 >= y1) return;
    if (img.w == dw && img.h == dh) {
        for (int py = y0; py < y1; ++py) {
            const uint32_t *srow = img.argb.data() + (py - dy) * img.w;
            uint32_t *drow = fb + py * kCanvasW;
            for (int px = x0; px < x1; ++px) {
                const uint8_t sa = (baseA == 255) ? static_cast<uint8_t>((srow[px - dx] >> 24) & 0xFFu)
                                                  : div255(((srow[px - dx] >> 24) & 0xFFu) * baseA);
                if (sa) drow[px] = blendPixel(drow[px], color, sa);
            }
        }
        return;
    }
    const int32_t stepX = (dw > 1 && img.w > 1) ? (((img.w - 1) << 8) / (dw - 1)) : 0;
    const int32_t stepY = (dh > 1 && img.h > 1) ? (((img.h - 1) << 8) / (dh - 1)) : 0;
    for (int py = y0; py < y1; ++py) {
        const int32_t syFx = (py - dy) * stepY;
        uint32_t *drow = fb + py * kCanvasW;
        for (int px = x0; px < x1; ++px) {
            const uint32_t sp = sampleImageBilinear(img, (px - dx) * stepX, syFx);
            const uint8_t sa = (baseA == 255) ? static_cast<uint8_t>((sp >> 24) & 0xFFu)
                                              : div255(((sp >> 24) & 0xFFu) * baseA);
            if (sa) drow[px] = blendPixel(drow[px], color, sa);
        }
    }
}

struct SparsePx {
    uint16_t x;
    uint16_t y;
    uint32_t argb;
};

static void blitSparsePx(uint32_t *fb, int ch, const std::vector<SparsePx> &spx,
                         int sw, int sh, int dx, int dy, int dw, int dh,
                         uint32_t color, bool tint)
{
    const uint8_t baseA = static_cast<uint8_t>((color >> 24) & 0xFFu);
    if (spx.empty() || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || baseA == 0) return;
    const int x0 = std::max(g_clip.x0, dx), y0 = std::max(g_clip.y0, dy);
    const int x1 = std::min(std::min(kCanvasW, g_clip.x1), dx + dw);
    const int y1 = std::min(std::min(ch, g_clip.y1), dy + dh);
    if (x0 >= x1 || y0 >= y1) return;
    const bool exact1to1 = (sw == dw && sh == dh);
    for (size_t i = 0; i < spx.size(); ++i) {
        const SparsePx &p = spx[i];
        const int py = exact1to1 ? (dy + p.y) : (dy + (static_cast<int>(p.y) * dh) / sh);
        if (py < y0) continue;
        if (py >= y1) break;
        const int px = exact1to1 ? (dx + p.x) : (dx + (static_cast<int>(p.x) * dw) / sw);
        if (px < x0 || px >= x1) continue;
        const uint32_t srcA = (p.argb >> 24) & 0xFFu;
        const uint8_t sa = (baseA == 255) ? static_cast<uint8_t>(srcA) : div255(srcA * baseA);
        if (!sa) continue;
        uint32_t &dst = fb[static_cast<size_t>(py) * kCanvasW + static_cast<size_t>(px)];
        dst = blendPixel(dst, tint ? color : p.argb, sa);
    }
}

// ============================================================================
// On-demand FreeType2 Glyph Atlas + Built-in Anti-Aliased Bitmap Fallback
// ============================================================================
struct HkFtVector { long x; long y; };
struct HkFtBitmap {
    int rows;
    int width;
    int pitch;
    unsigned char *buffer;
    short num_grays;
    char pixel_mode;
    char palette_mode;
    void *palette;
};
struct HkFtGlyphMetrics {
    long width, height, horiBearingX, horiBearingY, horiAdvance, vertBearingX, vertBearingY, vertAdvance;
};
struct HkFtGlyphSlotRec {
    void *library;
    void *face;
    void *next;
    unsigned int reserved;
    void *generic_data;
    void *generic_finalizer;
    HkFtGlyphMetrics metrics;
    long linearHoriAdvance;
    long linearVertAdvance;
    HkFtVector advance;
    int format;
    HkFtBitmap bitmap;
    int bitmap_left;
    int bitmap_top;
};
struct HkFtBBox { long xMin, yMin, xMax, yMax; };
struct HkFtFaceRec {
    long num_faces, face_index, face_flags, style_flags, num_glyphs;
    char *family_name, *style_name;
    int num_fixed_sizes; void *available_sizes;
    int num_charmaps; void *charmaps;
    void *generic_data, *generic_finalizer;
    HkFtBBox bbox;
    unsigned short units_per_EM;
    short ascender, descender, height, max_advance_width, max_advance_height, underline_position, underline_thickness;
    HkFtGlyphSlotRec *glyph;
};
typedef int (*FnFtInit)(void **);
typedef int (*FnFtDone)(void *);
typedef int (*FnFtNewFace)(void *, const char *, long, HkFtFaceRec **);
typedef int (*FnFtDoneFace)(HkFtFaceRec *);
typedef int (*FnFtSetPx)(HkFtFaceRec *, unsigned int, unsigned int);
typedef int (*FnFtLoadChar)(HkFtFaceRec *, unsigned long, int);

struct CachedGlyph {
    int w = 0, h = 0, left = 0, top = 0, adv = 0;
    bool fromFt = false;
    std::vector<uint8_t> alpha;
};

static void getBuiltin5x7(char c, uint8_t rows[7])
{
    static const struct { char ch; uint8_t r[7]; } kTbl[] = {
        {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
        {'2',{0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}}, {'3',{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
        {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
        {'6',{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9',{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
        {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}, {'-',{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
        {'+',{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}}, {':',{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
        {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}}, {'%',{0x18,0x19,0x02,0x04,0x08,0x13,0x03}},
        {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}}, {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}}, {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
        {'D',{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}}, {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
        {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}}, {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
        {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
        {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}}, {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
        {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}}, {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
        {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}, {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
        {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}}, {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
        {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}}, {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
        {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}}, {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
        {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}}, {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
        {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}}, {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
        {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
    };
    const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (size_t i = 0; i < sizeof(kTbl) / sizeof(kTbl[0]); ++i) {
        if (kTbl[i].ch == up) { std::memcpy(rows, kTbl[i].r, 7); return; }
    }
    if (static_cast<unsigned char>(c) == 0xB0u) {
        uint8_t deg[7] = {0x06,0x09,0x09,0x06,0x00,0x00,0x00};
        std::memcpy(rows, deg, 7); return;
    }
    std::memset(rows, 0, 7);
}

class FontAtlas {
public:
    void releaseLoader() {
        if (face_ && doneFace_) { doneFace_(face_); face_ = nullptr; }
        if (lib_ && doneFt_) { doneFt_(lib_); lib_ = nullptr; }
        if (dl_) { ::dlclose(dl_); dl_ = nullptr; }
        ftReady_ = false;
    }
    ~FontAtlas() { releaseLoader(); }

    bool wasLoaded() const { return loadedEver_; }
    const std::string &fontPath() const { return fontPath_; }

    void reset() {
        releaseLoader();
        loadedEver_ = false;
        fontPath_.clear();
        curPx_ = 0;
        mruPx_ = -1;
        std::memset(mruAscii_, 0, sizeof(mruAscii_));
        cache_.clear();
    }

    void init(const std::string &themeFontPath, bool allowSystemFallback = true) {
        reset();
        preloadLibZ();
        const char *libs[] = {
#ifdef __APPLE__
            "/opt/homebrew/lib/libfreetype.6.dylib",
            "/usr/local/lib/libfreetype.6.dylib",
            "libfreetype.6.dylib",
            "libfreetype.dylib",
#endif
            "/usr/local/lib/libfreetype.so.6",
            "libfreetype.so.6",
            "/usr/local/lib/libfreetype.so",
            "libfreetype.so"
        };
        for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]) && !dl_; ++i) {
            dl_ = ::dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
        }
        if (!dl_) {
            const char *de = ::dlerror();
            std::fprintf(stderr, "[HK-THEME] ft dlopen failed: %s\n", de ? de : "unknown");
            return;
        }
        initFt_   = reinterpret_cast<FnFtInit>(::dlsym(dl_, "FT_Init_FreeType"));
        doneFt_   = reinterpret_cast<FnFtDone>(::dlsym(dl_, "FT_Done_FreeType"));
        newFace_  = reinterpret_cast<FnFtNewFace>(::dlsym(dl_, "FT_New_Face"));
        doneFace_ = reinterpret_cast<FnFtDoneFace>(::dlsym(dl_, "FT_Done_Face"));
        setPx_    = reinterpret_cast<FnFtSetPx>(::dlsym(dl_, "FT_Set_Pixel_Sizes"));
        loadChar_ = reinterpret_cast<FnFtLoadChar>(::dlsym(dl_, "FT_Load_Char"));
        if (!initFt_ || !doneFt_ || !newFace_ || !doneFace_ || !setPx_ || !loadChar_) return;
        if (initFt_(&lib_) != 0 || !lib_) return;

        std::vector<std::string> fonts;
        if (!themeFontPath.empty()) fonts.push_back(themeFontPath);
        if (allowSystemFallback) {
            fonts.push_back("/application/fonts/Alibaba-PuHuiTi-Medium.ttf");
            fonts.push_back("/application/fonts/Alibaba-PuHuiTi-Regular.ttf");
            fonts.push_back("/application/fonts/Alibaba-PuHuiTi-Bold.ttf");
            fonts.push_back("/usr/local/qt/lib/fonts/Alibaba-PuHuiTi-Medium.ttf");
        }
        for (size_t i = 0; i < fonts.size(); ++i) {
            if (::access(fonts[i].c_str(), R_OK) == 0 && newFace_(lib_, fonts[i].c_str(), 0, &face_) == 0 && face_) {
                ftReady_ = true;
                loadedEver_ = true;
                fontPath_ = fonts[i];
                break;
            }
        }
    }

    static size_t decodeUtf8Buf(const std::string &s, uint32_t *out, size_t maxOut) {
        size_t n = 0;
        const unsigned char *p = reinterpret_cast<const unsigned char *>(s.data());
        const unsigned char *e = p + s.size();
        while (p < e && n < maxOut) {
            uint32_t c = *p++;
            if (c < 0x80u) { out[n++] = c; }
            else if ((c & 0xE0u) == 0xC0u && p < e) {
                out[n++] = ((c & 0x1Fu) << 6) | (*p++ & 0x3Fu);
            } else if ((c & 0xF0u) == 0xE0u && p + 1 < e) {
                uint32_t b1 = *p++, b2 = *p++;
                out[n++] = ((c & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            } else if ((c & 0xF8u) == 0xF0u && p + 2 < e) {
                uint32_t b1 = *p++, b2 = *p++, b3 = *p++;
                out[n++] = ((c & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            }
        }
        return n;
    }

    static void decodeUtf8(const std::string &s, std::vector<uint32_t> &cps) {
        cps.clear();
        const unsigned char *p = reinterpret_cast<const unsigned char *>(s.data());
        const unsigned char *e = p + s.size();
        while (p < e) {
            uint32_t c = *p++;
            if (c < 0x80u) { cps.push_back(c); }
            else if ((c & 0xE0u) == 0xC0u && p < e) {
                cps.push_back(((c & 0x1Fu) << 6) | (*p++ & 0x3Fu));
            } else if ((c & 0xF0u) == 0xE0u && p + 1 < e) {
                uint32_t b1 = *p++, b2 = *p++;
                cps.push_back(((c & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu));
            } else if ((c & 0xF8u) == 0xF0u && p + 2 < e) {
                uint32_t b1 = *p++, b2 = *p++, b3 = *p++;
                cps.push_back(((c & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu));
            }
        }
    }

    void prewarm(const std::map<int, std::set<uint32_t>> &sizeCps) {
        for (auto it = sizeCps.begin(); it != sizeCps.end(); ++it) {
            const int px = it->first;
            if (px < 8 || px > 240) continue;
            for (auto cp : it->second) {
                if (cp >= 0x20u) (void)getGlyph(cp, px);
            }
        }
    }

    bool hasCachedGlyph(uint32_t cp, int px) const {
        const uint64_t key = (static_cast<uint64_t>(px) << 32) | cp;
        auto it = cache_.find(key);
        return it != cache_.end() && (!loadedEver_ || it->second.fromFt);
    }

    const CachedGlyph &getGlyph(uint32_t cp, int px) {
        if (px < 8) px = 8;
        if (px > 240) px = 240;
        if (cp >= 0x20u && cp < 0x80u) {
            if (mruPx_ == px) {
                if (const CachedGlyph *hit = mruAscii_[cp - 0x20u]) return *hit;
            } else {
                mruPx_ = px;
                std::memset(mruAscii_, 0, sizeof(mruAscii_));
            }
        }
        const uint64_t key = (static_cast<uint64_t>(px) << 32) | cp;
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            if (cp >= 0x20u && cp < 0x80u && mruPx_ == px) mruAscii_[cp - 0x20u] = &it->second;
            return it->second;
        }

        CachedGlyph g;
        bool ok = false;
        if (ftReady_ && face_) {
            if (curPx_ != px) { setPx_(face_, 0, static_cast<unsigned int>(px)); curPx_ = px; }
            if (loadChar_(face_, cp, 4 /* FT_LOAD_RENDER */) == 0 && face_->glyph) {
                HkFtGlyphSlotRec *sl = face_->glyph;
                g.w = sl->bitmap.width;
                g.h = sl->bitmap.rows;
                g.left = sl->bitmap_left;
                g.top = sl->bitmap_top;
                g.adv = static_cast<int>((sl->advance.x + 32) >> 6);
                const int ap = std::abs(sl->bitmap.pitch);
                if (g.w > 0 && g.h > 0 && sl->bitmap.buffer && ap >= g.w) {
                    g.alpha.resize(static_cast<size_t>(g.w) * static_cast<size_t>(g.h));
                    for (int row = 0; row < g.h; ++row) {
                        const unsigned char *srow = (sl->bitmap.pitch >= 0)
                            ? (sl->bitmap.buffer + row * ap)
                            : (sl->bitmap.buffer + (g.h - 1 - row) * ap);
                        std::memcpy(&g.alpha[static_cast<size_t>(row) * g.w], srow, static_cast<size_t>(g.w));
                    }
                }
                g.fromFt = true;
                ok = true;
            }
        }
        if (!ok) {
            const int scale = std::max(1, (px + 4) / 7);
            const int gw = 5 * scale;
            const int gh = 7 * scale;
            uint8_t rows[7];
            char ch = (cp == 0x00B0u) ? static_cast<char>(0xB0u) : ((cp < 128u) ? static_cast<char>(cp) : '?');
            getBuiltin5x7(ch, rows);
            g.w = gw; g.h = gh; g.left = 0; g.top = gh; g.adv = gw + std::max(2, scale);
            g.alpha.assign(static_cast<size_t>(gw) * static_cast<size_t>(gh), 0);
            for (int ry = 0; ry < 7; ++ry) {
                for (int rx = 0; rx < 5; ++rx) {
                    if ((rows[ry] & (1u << (4 - rx))) == 0) continue;
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            g.alpha[static_cast<size_t>(ry * scale + sy) * gw + (rx * scale + sx)] = 255;
                        }
                    }
                }
            }
        }
        auto ins = cache_.emplace(key, std::move(g));
        if (cp >= 0x20u && cp < 0x80u && mruPx_ == px) mruAscii_[cp - 0x20u] = &ins.first->second;
        return ins.first->second;
    }

    int measureWidth(const std::string &text, int px) {
        uint32_t stackCps[96];
        std::vector<uint32_t> heapCps;
        const uint32_t *cps = stackCps;
        size_t n = 0;
        if (text.size() <= 96u) {
            n = decodeUtf8Buf(text, stackCps, 96u);
        } else {
            decodeUtf8(text, heapCps);
            cps = heapCps.data();
            n = heapCps.size();
        }
        int w = 0;
        for (size_t i = 0; i < n; ++i) w += getGlyph(cps[i], px).adv;
        return w;
    }

    void drawText(uint32_t *fb, int ch, const std::string &text, int x, int y, int w, int h,
                  int px, int align, uint32_t color) {
        if (text.empty()) return;
        const uint8_t baseA = static_cast<uint8_t>((color >> 24) & 0xFFu);
        if (baseA == 0) return;
        uint32_t stackCps[96];
        std::vector<uint32_t> heapCps;
        const uint32_t *cps = stackCps;
        size_t n = 0;
        if (text.size() <= 96u) {
            n = decodeUtf8Buf(text, stackCps, 96u);
        } else {
            decodeUtf8(text, heapCps);
            cps = heapCps.data();
            n = heapCps.size();
        }
        int totalW = 0;
        for (size_t i = 0; i < n; ++i) totalW += getGlyph(cps[i], px).adv;
        int penX = x;
        if (align == 1) penX = x + (w - totalW) / 2;
        else if (align == 2) penX = x + w - totalW;
        const int baseline = y + (h + (px * 72) / 100) / 2;
        for (size_t i = 0; i < n; ++i) {
            const CachedGlyph &g = getGlyph(cps[i], px);
            const int gx0 = penX + g.left;
            const int gy0 = baseline - g.top;
            for (int ry = 0; ry < g.h; ++ry) {
                const int py = gy0 + ry;
                if (py < g_clip.y0 || py >= g_clip.y1 || py >= ch || py < y - 8 || py >= y + h + 8) continue;
                const uint8_t *arow = g.alpha.data() + static_cast<size_t>(ry) * g.w;
                uint32_t *drow = fb + py * kCanvasW;
                for (int rx = 0; rx < g.w; ++rx) {
                    const int pxPos = gx0 + rx;
                    if (pxPos < g_clip.x0 || pxPos >= g_clip.x1 || pxPos >= kCanvasW) continue;
                    const uint8_t a = (baseA == 255) ? arow[rx]
                                                     : div255(static_cast<uint32_t>(arow[rx]) * baseA);
                    if (a) drow[pxPos] = blendPixel(drow[pxPos], color, a);
                }
            }
            penX += g.adv;
        }
    }

private:
    void *dl_ = nullptr;
    void *lib_ = nullptr;
    HkFtFaceRec *face_ = nullptr;
    FnFtInit initFt_ = nullptr;
    FnFtDone doneFt_ = nullptr;
    FnFtNewFace newFace_ = nullptr;
    FnFtDoneFace doneFace_ = nullptr;
    FnFtSetPx setPx_ = nullptr;
    FnFtLoadChar loadChar_ = nullptr;
    bool ftReady_ = false;
    bool loadedEver_ = false;
    std::string fontPath_;
    int curPx_ = 0;
    int mruPx_ = -1;
    const CachedGlyph *mruAscii_[96] = {};
    std::map<uint64_t, CachedGlyph> cache_;
};

// ============================================================================
// Declarative Theme Schema (v1 + v2) & Primitives
// ============================================================================
enum WidgetType {
    WT_Image = 0,
    WT_Text,
    WT_Bar,
    WT_Arc,
    WT_ImageRotate,
    WT_LeanGauge,
    WT_GBall,
    WT_Sparkline,
    WT_StateSwitch,
    WT_AdaptiveSlot,
    WT_Card,
    WT_TabRail,
    WT_GearRail
};

struct ColorThreshold {
    float minVal;
    uint32_t color;
};

static const char *translateZhToEn(const std::string &zh)
{
    static const struct { const char *zh; const char *en; } kDict[] = {
        { "\xE6\x89\x8B\xE6\x9C\xBA\xE6\x8A\x95\xE5\xB1\x8F", "Cast" },
        { "\xE9\x80\x9A\xE8\xAF\x9D\xE8\xAE\xB0\xE5\xBD\x95", "Recents" },
        { "\xE8\xAE\xBE\xE7\xBD\xAE", "Settings" },
        { "\xE6\x8A\x95\xE5\xB1\x8F", "Cast" },
        { "\xE9\x80\x9A\xE8\xAF\x9D", "Phone" },
        { "\xE9\x9F\xB3\xE4\xB9\x90", "Music" },
        { "\xE4\xB8\xBB\xE9\xA1\xB5", "Home" },
        { "\xE6\x8C\x89\xE3\x80\x8CSET\xE3\x80\x8D\xE8\xBF\x9B\xE5\x85\xA5", "Press SET" },
        { "\xE5\xB7\xB2\xE8\xBF\x9E\xE6\x8E\xA5 \xC2\xB7 \xE6\x8C\x89\xE3\x80\x8CSET\xE3\x80\x8D\xE8\xBF\x9B\xE5\x85\xA5", "Connected \xC2\xB7 SET" },
        { "\xE8\xAF\xB7\xE8\xBF\x9E\xE6\x8E\xA5\xE6\x89\x8B\xE6\x9C\xBA", "Pair Phone" },
        { "\xE6\x9C\xAA\xE6\x92\xAD\xE6\x94\xBE", "Not Playing" },
        { "\xE5\x8D\x95\xE6\xAC\xA1\xE9\x87\x8C\xE7\xA8\x8B", "Trip" },
        { "\xE6\x80\xBB\xE9\x87\x8C\xE7\xA8\x8B ODO", "ODO" },
        { "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xAF\x8D\xE7\xBA\xBF", "Battery" },
        { "\xE5\x8A\xA8\xE8\x83\xBD\xE5\x9B\x9E\xE6\x94\xB6", "Regen" },
        { "\xE5\xB9\xB3\xE5\x9D\x87\xE8\x83\xBD\xE8\x80\x97", "Avg. Cons." },
        { "\xE4\xBB\x8A\xE6\x97\xA5\xE9\x87\x8C\xE7\xA8\x8B", "Today" },
        { "\xE4\xBB\x8A\xE6\x97\xA5\xE7\x94\xB5\xE8\x80\x97", "Today kWh" },
        { "\xE8\xA1\x8C\xE9\xA9\xB6\xE6\x97\xB6\xE9\x97\xB4", "Time" },
        { "\xE5\x89\x8D\xE8\xBD\xAE\xE8\x83\x8E\xE5\x8E\x8B", "Front Tire" },
        { "\xE5\x90\x8E\xE8\xBD\xAE\xE8\x83\x8E\xE5\x8E\x8B", "Rear Tire" },
        { "\xE5\x89\x8D\xE8\xBD\xAE\xE6\xB8\xA9\xE5\xBA\xA6", "Front Temp" },
        { "\xE5\x90\x8E\xE8\xBD\xAE\xE6\xB8\xA9\xE5\xBA\xA6", "Rear Temp" },
        { "\xE5\xB9\xB3\xE5\x9D\x87\xE8\xBD\xA6\xE9\x80\x9F", "Avg. Speed" },
        { "\xE6\x9C\xAC\xE6\xAC\xA1\xE6\x9C\x80\xE9\xAB\x98\xE8\xBD\xA6\xE9\x80\x9F", "Max Speed" },
        { "\xE6\x9C\x80\xE9\xAB\x98\xE8\xBD\xA6\xE9\x80\x9F", "Max Speed" },
        { "\xE9\xA2\x84\xE8\xAE\xA1\xE7\xBB\xAD\xE8\x88\xAA", "Range" },
        { "\xE7\x94\xB5\xE6\x8E\xA7\xE6\xB8\xA9\xE5\xBA\xA6", "ECU Temp" },
        { "\xE7\x94\xB5\xE6\x9C\xBA\xE6\xB8\xA9\xE5\xBA\xA6", "Motor Temp" },
        { "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xB8\xA9\xE5\xBA\xA6", "Batt Temp" },
        { "\xE7\x94\xB5\xE8\x8A\xAF\xE5\x8E\x8B\xE5\xB7\xAE", "Cell Diff" },
        { "\xE6\x80\xBB\xE7\x94\xB5\xE5\x8E\x8B", "Voltage" },
        { "\xE6\x80\xBB\xE7\x94\xB5\xE6\xB5\x81", "Current" },
        { "\xE4\xBB\x8A\xE6\x97\xA5\xE9\xAA\x91\xE8\xA1\x8C\xE7\xBB\x9F\xE8\xAE\xA1", "Today Stats" },
        { "\xE8\x83\x8E\xE5\x8E\x8B\xE4\xB8\x8E\xE9\xAA\x91\xE8\xA1\x8C\xE6\x9E\x81\xE5\x80\xBC", "TPMS & Peak" },
        { "\xE6\xAD\xA3\xE5\x9C\xA8\xE5\x85\x85\xE7\x94\xB5", "CHARGING" },
        { "\xE5\xB7\xB2\xE5\x85\x85\xE6\xBB\xA1", "FULL" },
        { "\xE5\x80\xBE\xE8\xA7\x92", "Lean" },
        { "G \xE5\x80\xBC", "G-Force" }
    };
    for (size_t i = 0; i < sizeof(kDict) / sizeof(kDict[0]); ++i) {
        if (zh == kDict[i].zh) return kDict[i].en;
    }
    return nullptr;
}

static std::string pickText(const std::string &zh, const std::string &en, bool isEn)
{
    if (!isEn) return zh;
    if (!en.empty()) return en;
    const char *fb = translateZhToEn(zh);
    return fb ? std::string(fb) : zh;
}

struct AdaptiveCand {
    std::string bind, label, labelEn, fmt, unit;
    uint32_t color = 0xFFFFFFFFu;
};

struct StateCase {
    std::string match, text, textEn;
    uint32_t color = 0xFFFFFFFFu;
    uint32_t bgColor = 0x00000000u;
};

struct CardSpec {
    int x = 0, y = 0, w = 0, h = 0, radius = 16;
    uint32_t color = 0xFF121212u;
    uint32_t borderColor = 0x00000000u;
    uint8_t tabMask = 0xFFu;
    uint8_t groupMask = 0x07u;
};

// Tab bitmask positions matching DashTheme01 order
enum TabBit : uint8_t {
    TB_CAST     = 1u << 0,
    TB_PHONE    = 1u << 1,
    TB_MUSIC    = 1u << 2,
    TB_HOME     = 1u << 3,
    TB_SETTINGS = 1u << 4,
    TB_HARUKAZE = 1u << 5,
    TB_ALL      = 0x3Fu
};

static uint8_t tabNameToBit(const std::string &name)
{
    if (name == "cast" || name == "nav") return TB_CAST;
    if (name == "phone" || name == "call" || name == "call_log") return TB_PHONE;
    if (name == "music") return TB_MUSIC;
    if (name == "home") return TB_HOME;
    if (name == "settings") return TB_SETTINGS;
    if (name == "harukaze") return TB_HARUKAZE;
    return TB_HOME;
}

static uint8_t parseTabMask(const JVal *arr)
{
    if (!arr || arr->type != JVal::Arr || arr->a.empty()) return TB_ALL;
    uint8_t m = 0;
    for (size_t i = 0; i < arr->a.size(); ++i) {
        if (arr->a[i].type == JVal::Str) m |= tabNameToBit(arr->a[i].s);
    }
    return m ? m : TB_ALL;
}

static uint8_t parseGroupMask(const JVal *arr)
{
    if (!arr || arr->type != JVal::Arr || arr->a.empty()) return 0x07u;
    uint8_t m = 0;
    for (size_t i = 0; i < arr->a.size(); ++i) {
        if (arr->a[i].type == JVal::Num) {
            int g = static_cast<int>(std::llround(arr->a[i].n));
            if (g >= 0 && g <= 2) m |= static_cast<uint8_t>(1u << g);
        }
    }
    return m ? m : 0x07u;
}

struct WidgetSpec {
    WidgetType type = WT_Text;
    std::string id, bind, fmt, suffix, label, labelEn, source, style;
    int x = 0, y = 0, w = 0, h = 0, radius = 16;
    int cx = 0, cy = 0, rOuter = 0, rInner = 0;
    int fontSize = 24;
    int labelSize = 13;
    int align = 0; // 0=left, 1=center, 2=right
    bool visible = true;
    bool staticBaked = false;
    bool backdropBaked = false;
    bool vertical = false;
    bool bidirectional = false;
    bool peakHold = false;
    bool hasCondition = false;
    bool useDigitFont = false;
    bool tint = false;
    bool showLabels = true;
    int iconSize = 0;
    int slotSize = 0;
    int railSlideMs = 140;
    float curRailPos = -1.0f;
    uint32_t railBgColor = 0x00000000u;
    std::string railStyle;
    uint8_t tabMask = TB_ALL;
    uint8_t groupMask = 0x07u;
    int segments = 0;
    float minVal = 0.0f, maxVal = 100.0f, zeroVal = 0.0f;
    float zeroFrac = -1.0f; // optional explicit zero position in [0..1] for masked ribbons
    float critVal = 12000.0f;
    float startDeg = -135.0f, sweepDeg = 270.0f;
    float warnDeg = 35.0f, critDeg = 45.0f, maxG = 1.2f;
    uint32_t color = 0xFFFFFFFFu;
    uint32_t colorNeg = 0xFF00E5A0u;
    uint32_t colorWarn = 0xFFFFB020u;
    uint32_t colorCrit = 0xFFFF3388u;
    uint32_t bgColor = 0xFF222222u;
    uint32_t borderColor = 0x00000000u;
    std::vector<ColorThreshold> thresholds;
    std::vector<AdaptiveCand> candidates;
    std::vector<StateCase> cases;

    ImageBuf img;
    const ImageBuf *imgPtr = nullptr; // zero-copy shared cache entry when deduplicated
    const ImageBuf *getImg() const { return imgPtr ? imgPtr : ((img.w > 0 && img.h > 0) ? &img : nullptr); }
    std::vector<uint8_t> ribbonMask;
    int maskW = 0, maskH = 0;
    std::vector<SparsePx> sparsePx;
    int sparseW = 0, sparseH = 0;
    bool redlineBind = false;
    float tickKw = -1.0f;
    ImageBuf tabIcons[6];
    ImageBuf tabIconsActive[6];
    const ImageBuf *tabIconPtrs[6] = {};
    const ImageBuf *tabIconActivePtrs[6] = {};
    // Cached pre-rendered Aero glass rail housing & active jewel pill (zero sqrt per tab switch!)
    ImageBuf aeroHousingBuf;
    ImageBuf aeroActiveBuf;
    uint32_t aeroActiveColor = 0u;
    std::string tabLabels[6];
    std::string tabLabelsEn[6];
    int pivotX = 0, pivotY = 0;
    std::vector<int16_t> arcAngleLut;
    std::vector<uint8_t> arcAlphaLut;

    std::string lastSig;
    float peakHoldPos = 0.0f;
    float peakHoldNeg = 0.0f;
    bool hasPrevRibbon = false;
    int prevFillX = 0, prevPeakPosX = -1, prevPeakNegX = -1;
    bool prevPos = true;
    uint32_t prevRibbonCol = 0;
};

static bool isWidgetActive(const WidgetSpec &w, uint8_t tabBit, uint8_t groupBit)
{
    if (!w.visible) return false;
    return ((w.tabMask & tabBit) != 0u) && ((w.groupMask & groupBit) != 0u);
}

static inline bool isBarStyle(const std::string &style)
{
    return style == "bar" || style == "minimal_bar";
}

static DirtyBox widgetBBox(const WidgetSpec &w, int ch)
{
    int x = w.x, y = w.y, bw = w.w, bh = w.h;
    if (w.type == WT_Arc || w.type == WT_ImageRotate || (w.type == WT_GBall && !isBarStyle(w.style))) {
        const int r = (w.type == WT_Arc) ? (w.rOuter + 4) : (w.rOuter > 0 ? w.rOuter + 6 : std::max(w.w, w.h) / 2 + 6);
        x = w.cx - r; y = w.cy - r; bw = r * 2 + 1; bh = r * 2 + 1;
    }
    if (x < 0) { bw += x; x = 0; }
    if (y < 0) { bh += y; y = 0; }
    if (x + bw > kCanvasW) bw = kCanvasW - x;
    if (y + bh > ch) bh = ch - y;
    if (bw < 0) bw = 0;
    if (bh < 0) bh = 0;
    return { x, y, bw, bh };
}

static bool rectFullyCovers(const DirtyBox &cover, const DirtyBox &target)
{
    return cover.w > 0 && cover.h > 0 && target.w > 0 && target.h > 0 &&
           cover.x <= target.x && cover.y <= target.y &&
           (cover.x + cover.w) >= (target.x + target.w) &&
           (cover.y + cover.h) >= (target.y + target.h);
}

static bool validateWidgets(const std::vector<WidgetSpec> &widgets, int ch, uint32_t statusMask, bool keepOnTabs, std::string &errOut)
{
    int speedIdx = -1, gearIdx = -1;
    uint8_t speedTabMask = 0u;
    const bool nativeGear = (statusMask & HK_SLAYER_GEAR) != 0u;
    for (size_t i = 0; i < widgets.size(); ++i) {
        const WidgetSpec &w = widgets[i];
        if (!w.visible) continue;
        const DirtyBox b = widgetBBox(w, ch);
        if (b.w <= 0 || b.h <= 0 || w.x < 0 || w.y < 0 ||
            (w.x + w.w) > kCanvasW || (w.y + w.h) > ch) {
            continue;
        }
        if (w.bind == "speed.kmh" && w.fontSize >= 48 && w.h >= 48) {
            speedIdx = static_cast<int>(i);
            speedTabMask |= w.tabMask;
        }
        if ((w.bind == "drive.gear" || w.type == WT_GearRail) && (w.fontSize >= 48 || w.h >= 48)) {
            gearIdx = static_cast<int>(i);
        }
    }
    if (speedIdx < 0) {
        errOut = "E_SAFETY: missing visible in-bounds speed.kmh node with font_size/height >= 48px";
        return false;
    }
    if (keepOnTabs && (speedTabMask & TB_ALL) != TB_ALL) {
        errOut = "E_SAFETY: speed.kmh must stay visible across all Home tabs when keep_on_tabs is enabled";
        return false;
    }
    if (!nativeGear && gearIdx < 0) {
        errOut = "E_SAFETY: missing visible in-bounds drive.gear node with font_size/height >= 48px";
        return false;
    }
    const DirtyBox sb = widgetBBox(widgets[speedIdx], ch);
    const DirtyBox gb = (gearIdx >= 0) ? widgetBBox(widgets[gearIdx], ch) : DirtyBox{0,0,0,0};
    for (size_t i = 0; i < widgets.size(); ++i) {
        const WidgetSpec &w = widgets[i];
        if (!w.visible) continue;
        if (w.type == WT_Image && ((w.color >> 24) & 0xFFu) >= 240u &&
            (w.tabMask & widgets[speedIdx].tabMask) != 0u) {
            const DirtyBox ob = widgetBBox(w, ch);
            if (static_cast<int>(i) > speedIdx && rectFullyCovers(ob, sb)) {
                errOut = "E_SAFETY: speed.kmh node occluded by later opaque layer";
                return false;
            }
            if (!nativeGear && gearIdx >= 0 && static_cast<int>(i) > gearIdx && rectFullyCovers(ob, gb)) {
                errOut = "E_SAFETY: drive.gear node occluded by later opaque layer";
                return false;
            }
        }
    }
    return true;
}

static uint32_t evalThresholdColor(const WidgetSpec &w, float v, uint32_t baseCol)
{
    uint32_t c = baseCol;
    for (size_t i = 0; i < w.thresholds.size(); ++i) {
        if (v >= w.thresholds[i].minVal) c = w.thresholds[i].color;
    }
    return c;
}

static inline uint16_t argbTo565(uint32_t c)
{
    const uint32_t r = (c >> 16) & 0xFFu;
    const uint32_t g = (c >> 8)  & 0xFFu;
    const uint32_t b =  c        & 0xFFu;
    return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint32_t scaleAlpha(uint32_t col, uint8_t a)
{
    if (a >= 255u) return col;
    const uint32_t na = (((col >> 24) & 0xFFu) * static_cast<uint32_t>(a)) / 255u;
    return (na << 24) | (col & 0x00FFFFFFu);
}

static inline float clamp01(float v)
{
    return (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
}

static inline float easeOutCubic(float u)
{
    const float inv = 1.0f - clamp01(u);
    return 1.0f - inv * inv * inv;
}

static inline float easeInOutCubic(float u)
{
    const float t = clamp01(u);
    return (t < 0.5f) ? (4.0f * t * t * t)
                      : (1.0f - (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f) * 0.5f);
}

static inline uint8_t windowAlpha(float t, float start, float end)
{
    if (t <= start) return 0u;
    if (t >= end) return 255u;
    return static_cast<uint8_t>(std::lround(255.0f * easeOutCubic((t - start) / std::max(1e-3f, end - start))));
}

static inline uint32_t rgb565ToArgb(uint16_t p)
{
    const uint32_t r5 = (p >> 11) & 0x1Fu;
    const uint32_t g6 = (p >> 5)  & 0x3Fu;
    const uint32_t b5 =  p        & 0x1Fu;
    return 0xFF000000u |
           (((r5 << 3) | (r5 >> 2)) << 16) |
           (((g6 << 2) | (g6 >> 4)) << 8)  |
           ((b5 << 3) | (b5 >> 2));
}

static inline uint32_t blendRgb565(uint16_t a565, uint16_t b565, uint8_t alpha)
{
    if (a565 == b565 || alpha == 0u) return rgb565ToArgb(a565);
    if (alpha >= 255u) return rgb565ToArgb(b565);
    return blendPixel(rgb565ToArgb(a565), rgb565ToArgb(b565), alpha);
}

static void restoreBgRect(uint32_t *fb, const uint16_t *bg565, int ch, const DirtyBox &b)
{
    if (b.w <= 0 || b.h <= 0) return;
    const int x0 = std::max(g_clip.x0, b.x);
    const int y0 = std::max(g_clip.y0, b.y);
    const int x1 = std::min(std::min(kCanvasW, g_clip.x1), b.x + b.w);
    const int y1 = std::min(std::min(ch, g_clip.y1), b.y + b.h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int y = y0; y < y1; ++y) {
        uint32_t *dst = fb + y * kCanvasW;
        const uint16_t *src = bg565 + y * kCanvasW;
        for (int x = x0; x < x1; ++x) dst[x] = rgb565ToArgb(src[x]);
    }
}

static void restoreBgFull(uint32_t *fb, const uint16_t *bg565, int ch)
{
    const size_t n = static_cast<size_t>(kCanvasW) * static_cast<size_t>(ch);
    for (size_t i = 0; i < n; ++i) fb[i] = rgb565ToArgb(bg565[i]);
}

static float smoothstep5(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

static void applyQuinticEdgeFade(uint32_t *bg, int ch, int topPx, int botPx)
{
    for (int y = 0; y < ch; ++y) {
        float fade = 0.0f;
        if (topPx > 0 && y < topPx) {
            fade = 1.0f - smoothstep5(static_cast<float>(y) / static_cast<float>(topPx));
        } else if (botPx > 0 && y >= ch - botPx) {
            fade = 1.0f - smoothstep5(static_cast<float>(ch - 1 - y) / static_cast<float>(botPx));
        }
        if (fade <= 0.001f) continue;
        const uint8_t a = static_cast<uint8_t>(std::min(255.0f, fade * 255.0f));
        uint32_t *row = bg + y * kCanvasW;
        for (int x = 0; x < kCanvasW; ++x) row[x] = blendPixel(row[x], 0xFF000000u, a);
    }
}

static void prebakeArcLut(WidgetSpec &w, uint32_t *bg, int ch)
{
    const DirtyBox b = widgetBBox(w, ch);
    const size_t n = static_cast<size_t>(b.w) * static_cast<size_t>(b.h);
    w.arcAngleLut.assign(n, -1);
    w.arcAlphaLut.assign(n, 0);
    const float rOut = static_cast<float>(w.rOuter);
    const float rIn  = static_cast<float>(w.rInner);
    const float absSweep = std::fabs(w.sweepDeg);
    if (absSweep < 1.0f) return;

    for (int ry = 0; ry < b.h; ++ry) {
        const float dy = static_cast<float>(b.y + ry - w.cy);
        for (int rx = 0; rx < b.w; ++rx) {
            const float dx = static_cast<float>(b.x + rx - w.cx);
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d < rIn - 0.75f || d > rOut + 0.75f) continue;
            float cov = 1.0f;
            if (d < rIn + 0.5f) cov = std::min(cov, (d - (rIn - 0.75f)) / 1.25f);
            if (d > rOut - 0.5f) cov = std::min(cov, ((rOut + 0.75f) - d) / 1.25f);
            if (cov <= 0.0f) continue;

            float deg = std::atan2(dy, dx) * (180.0f / kPi);
            float rel = (w.sweepDeg >= 0.0f) ? (deg - w.startDeg) : (w.startDeg - deg);
            while (rel < 0.0f) rel += 360.0f;
            while (rel >= 360.0f) rel -= 360.0f;
            if (rel > absSweep) continue;

            const size_t idx = static_cast<size_t>(ry) * b.w + rx;
            w.arcAngleLut[idx] = static_cast<int16_t>(std::lround((rel / absSweep) * 1000.0f));
            w.arcAlphaLut[idx] = static_cast<uint8_t>(std::min(255.0f, cov * 255.0f));
            putPix(bg, ch, b.x + rx, b.y + ry, w.bgColor,
                   static_cast<uint8_t>((static_cast<uint32_t>(w.arcAlphaLut[idx]) * ((w.bgColor >> 24) & 0xFFu)) / 255u));
        }
    }
}

static void drawRotatedSpriteOrNeedle(uint32_t *fb, int ch, const WidgetSpec &w, float frac)
{
    frac = std::max(0.0f, std::min(1.0f, frac));
    const float angRad = (w.startDeg + w.sweepDeg * frac) * (kPi / 180.0f);
    const float cs = std::cos(angRad), sn = std::sin(angRad);

    if (w.img.w > 0 && w.img.h > 0) {
        const DirtyBox b = widgetBBox(w, ch);
        const int32_t cosFx = static_cast<int32_t>(cs * 65536.0f);
        const int32_t sinFx = static_cast<int32_t>(sn * 65536.0f);
        const int32_t pivXFx = w.pivotX << 16;
        const int32_t pivYFx = w.pivotY << 16;
        const int py0 = std::max(b.y, g_clip.y0);
        const int py1 = std::min(b.y + b.h, std::min(ch, g_clip.y1));
        const int px0 = std::max(b.x, g_clip.x0);
        const int px1 = std::min(b.x + b.w, std::min(kCanvasW, g_clip.x1));
        for (int py = py0; py < py1; ++py) {
            const int dy = py - w.cy;
            for (int px = px0; px < px1; ++px) {
                const int32_t dx = px - w.cx;
                const int32_t sxFx = dx * cosFx + dy * sinFx + pivXFx;
                const int32_t syFx = -dx * sinFx + dy * cosFx + pivYFx;
                const int sx = sxFx >> 16, sy = syFx >> 16;
                if (sx < 0 || sy < 0 || sx + 1 >= w.img.w || sy + 1 >= w.img.h) continue;
                const uint32_t fx = (sxFx & 0xFFFF) >> 8;
                const uint32_t fy = (syFx & 0xFFFF) >> 8;
                const uint32_t p00 = w.img.argb[sy * w.img.w + sx];
                const uint32_t p10 = w.img.argb[sy * w.img.w + sx + 1];
                const uint32_t p01 = w.img.argb[(sy + 1) * w.img.w + sx];
                const uint32_t p11 = w.img.argb[(sy + 1) * w.img.w + sx + 1];
                auto interp = [&](int shift) -> uint32_t {
                    uint32_t c00 = (p00 >> shift) & 0xFFu, c10 = (p10 >> shift) & 0xFFu;
                    uint32_t c01 = (p01 >> shift) & 0xFFu, c11 = (p11 >> shift) & 0xFFu;
                    uint32_t top = (c00 * (256u - fx) + c10 * fx) >> 8;
                    uint32_t bot = (c01 * (256u - fx) + c11 * fx) >> 8;
                    return (top * (256u - fy) + bot * fy) >> 8;
                };
                const uint8_t sa = static_cast<uint8_t>(interp(24));
                if (sa) {
                    const uint32_t col = 0xFF000000u | (interp(16) << 16) | (interp(8) << 8) | interp(0);
                    putPix(fb, ch, px, py, col, sa);
                }
            }
        }
    } else {
        const float r = static_cast<float>(w.rOuter > 0 ? w.rOuter : 48);
        const float tx = w.cx + cs * r, ty = w.cy + sn * r;
        const float bx = w.cx - cs * (r * 0.18f), by = w.cy - sn * (r * 0.18f);
        drawLineAA(fb, ch, bx, by, tx, ty, 3.5f, w.color);
        drawCircleAA(fb, ch, static_cast<float>(w.cx), static_cast<float>(w.cy), 5.0f, true, 1.0f, w.color);
    }
}

static void drawTabVectorIcon(uint32_t *fb, int ch, int idx, int cx, int cy, int r, uint32_t col)
{
    const float fcx = static_cast<float>(cx);
    const float fcy = static_cast<float>(cy);
    const float fr  = static_cast<float>(r);
    switch (idx) {
        case 0: // Cast (cloud/arrow)
            drawCircleAA(fb, ch, fcx - fr * 0.25f, fcy + fr * 0.1f, fr * 0.42f, true, 1.0f, col);
            drawCircleAA(fb, ch, fcx + fr * 0.18f, fcy - fr * 0.1f, fr * 0.50f, true, 1.0f, col);
            drawCircleAA(fb, ch, fcx + fr * 0.42f, fcy + fr * 0.16f, fr * 0.34f, true, 1.0f, col);
            fillRect(fb, ch, cx - r * 3 / 5, cy, r * 6 / 5, r / 2, col);
            break;
        case 1: // Phone (handset arc)
            drawLineAA(fb, ch, fcx - fr * 0.55f, fcy - fr * 0.45f, fcx - fr * 0.1f, fcy + fr * 0.1f, 3.5f, col);
            drawLineAA(fb, ch, fcx - fr * 0.1f, fcy + fr * 0.1f, fcx + fr * 0.5f, fcy + fr * 0.5f, 3.5f, col);
            drawCircleAA(fb, ch, fcx - fr * 0.52f, fcy - fr * 0.42f, 2.5f, true, 1.0f, col);
            drawCircleAA(fb, ch, fcx + fr * 0.48f, fcy + fr * 0.48f, 2.5f, true, 1.0f, col);
            break;
        case 2: // Music (double eighth note)
            drawCircleAA(fb, ch, fcx - fr * 0.35f, fcy + fr * 0.45f, fr * 0.24f, true, 1.0f, col);
            drawCircleAA(fb, ch, fcx + fr * 0.35f, fcy + fr * 0.32f, fr * 0.24f, true, 1.0f, col);
            drawLineAA(fb, ch, fcx - fr * 0.15f, fcy + fr * 0.40f, fcx - fr * 0.15f, fcy - fr * 0.48f, 2.2f, col);
            drawLineAA(fb, ch, fcx + fr * 0.55f, fcy + fr * 0.28f, fcx + fr * 0.55f, fcy - fr * 0.60f, 2.2f, col);
            drawLineAA(fb, ch, fcx - fr * 0.15f, fcy - fr * 0.48f, fcx + fr * 0.55f, fcy - fr * 0.60f, 3.2f, col);
            break;
        case 3: // Home (twin dash bars)
            fillRoundRect(fb, ch, cx - r * 3 / 4, cy - r * 2 / 5, r * 3 / 2, 3, 1, col);
            fillRoundRect(fb, ch, cx - r * 3 / 4, cy + r * 1 / 5, r * 3 / 2, 3, 1, col);
            drawLineAA(fb, ch, fcx + fr * 0.35f, fcy - fr * 0.55f, fcx - fr * 0.35f, fcy + fr * 0.55f, 2.2f, col);
            break;
        case 4: // Settings (hex nut)
            drawCircleAA(fb, ch, fcx, fcy, fr * 0.62f, false, 3.5f, col);
            drawCircleAA(fb, ch, fcx, fcy, fr * 0.22f, false, 2.0f, col);
            break;
        case 5: // HaruKaze (rounded square + geometric diamond)
        default:
            strokeRoundRect(fb, ch, cx - r * 3 / 4, cy - r * 3 / 4, r * 3 / 2, r * 3 / 2, 3, 1.8f, col);
            drawLineAA(fb, ch, fcx - fr * 0.32f, fcy - fr * 0.32f, fcx - fr * 0.32f, fcy + fr * 0.32f, 2.2f, col);
            drawLineAA(fb, ch, fcx + fr * 0.32f, fcy - fr * 0.32f, fcx + fr * 0.32f, fcy + fr * 0.32f, 2.2f, col);
            drawLineAA(fb, ch, fcx - fr * 0.32f, fcy, fcx + fr * 0.32f, fcy, 2.0f, col);
            break;
    }
}

static bool parseStatusFlag(const JVal *v, bool cur)
{
    if (!v) return cur;
    if (v->type == JVal::Bool) return v->b;
    if (v->type == JVal::Str) {
        if (v->s == "native" || v->s == "show" || v->s == "on") return true;
        if (v->s == "theme" || v->s == "hide" || v->s == "hidden" || v->s == "off") return false;
    }
    return cur;
}

static void collectUtf8Cps(const std::string &s, std::set<uint32_t> &out)
{
    std::vector<uint32_t> cps;
    FontAtlas::decodeUtf8(s, cps);
    for (size_t i = 0; i < cps.size(); ++i) out.insert(cps[i]);
}

} // namespace

// ============================================================================
// ThemeRenderer::Impl
// ============================================================================
struct ThemeRenderer::Impl {
    std::string themeDir;
    std::string themeId = "stock";
    std::string homeMode = "declarative";
    std::string elfExec;
    int schemaVer = 1;
    int canvasH = kLegacyH;
    bool fps60 = false;
    bool customTabBar = false;
    bool keepOnTabs = false;
    uint32_t statusMask = HK_SLAYER_DEFAULT_MASK;
    int16_t gearPosX = -1;
    int16_t gearPosY = -1;
    uint32_t bgColor = 0xFF000000u;
    int topFadePx = 64, botFadePx = 56;
    std::string bgImageRel;

    std::vector<CardSpec> cards;
    std::vector<WidgetSpec> widgets;
    FontAtlas font;
    FontAtlas digitFont;
    PngLoader png;

    FontAtlas &pickFont(const WidgetSpec &w) {
        return (w.useDigitFont && digitFont.wasLoaded()) ? digitFont : font;
    }

    std::vector<uint16_t> baseBg565;
    std::vector<uint16_t> bgBuf565;
    std::vector<uint8_t>  ctxActive;
    std::vector<uint8_t>  ctxBaked;
    std::vector<uint8_t>  ctxHasOverlap;
    std::vector<uint32_t> fbBuf;
    uint32_t *extFb = nullptr;

    uint32_t *targetFb() { return extFb ? extFb : (fbBuf.empty() ? nullptr : fbBuf.data()); }
    uint32_t frameCounter = 0;
    uint8_t lastTabBit = 0;
    uint8_t lastGroupBit = 0;
    uint8_t bakedTabBit = 0;
    uint8_t bakedGroupBit = 0;
    uint8_t lastLangEn = 2; // 2=uninitialized
    bool wasCharging = false;

    // Declarative theme customization (`home/settings.json` + `theme_cfg/<id>.json`)
    std::map<std::string, std::string> cfgStr;
    std::map<std::string, bool> cfgBool;
    std::string overrideCfgPath;

    // Dedicated in-system charging view (`charging` block in layout.json)
    bool chargingEnabled = false;
    std::string chargingStyle = "cyan_tech";
    uint32_t chargingAccent = 0xFF00D4FFu;
    uint32_t chargingAccent2 = 0xFF00E5A0u;
    std::string chargingTitle;
    std::string chargingTitleEn;
    int chgRibbonIdx = -1;
    int chgShelfIdx = -1;
    int chgRibbonMinX = 0;
    int chgRibbonMaxX = 0;

    bool dampInit = false;
    bool dampPending = false;
    bool railAnimating = false;
    float lastDt = 0.016f;
    uint64_t lastStepMs = 0;
    float dSpeed = 0.0f, dPower = 0.0f, dRoll = 0.0f, dLonG = 0.0f, dLatG = 0.0f;

    // Seamless one-take startup animation (`intro_anim` in layout.json)
    bool introEnabled = false;
    int  introDurationMs = 1150;
    bool introSweepSpeed = true;
    float introSweepSpeedMax = 188.0f;
    bool introSweepPower = true;
    bool introSweepLean = true;
    bool introStarted = false;
    bool introDone = true;
    uint64_t introStartMs = 0;

    struct DeferredImg {
        int widgetIdx;
        std::string fullPath;
    };
    bool hasDeferredPrewarm = false;
    std::vector<DeferredImg> deferredImgs;
    std::map<int, std::set<uint32_t>> deferredSizeCps;
    std::map<int, std::set<uint32_t>> deferredDigitSizeCps;

    // 2010s Frutiger Aero / Office 2007 glossy glass capsule primitive (fast row LUT, zero alloc).
    static void drawAeroGlassPill(uint32_t *fb, int ch, int x, int y, int w, int h, int radius,
                                  uint32_t cTop, uint32_t cMidHi, uint32_t cMidLo, uint32_t cBot,
                                  uint32_t rimTop, uint32_t rimBot, uint8_t alpha = 255u) {
        if (!fb || w <= 2 || h <= 2 || alpha == 0u) return;
        const int r = std::max(0, std::min(radius, std::min(w, h) / 2));
        const int x0 = std::max(0, x), y0 = std::max(0, y);
        const int x1 = std::min(kCanvasW, x + w), y1 = std::min(ch, y + h);
        const float rf = static_cast<float>(r);
        const float invH = 1.0f / static_cast<float>(std::max(1, h - 1));
        auto lerpCol = [](uint32_t a, uint32_t b, float t) -> uint32_t {
            if (t <= 0.0f) return a;
            if (t >= 1.0f) return b;
            const uint32_t aa = (a >> 24) & 0xFFu, ba = (b >> 24) & 0xFFu;
            const uint32_t ar = (a >> 16) & 0xFFu, br = (b >> 16) & 0xFFu;
            const uint32_t ag = (a >> 8)  & 0xFFu, bg = (b >> 8)  & 0xFFu;
            const uint32_t ab = a & 0xFFu,         bb = b & 0xFFu;
            const uint32_t oa = static_cast<uint32_t>(aa + (static_cast<float>(ba) - aa) * t + 0.5f);
            const uint32_t or_ = static_cast<uint32_t>(ar + (static_cast<float>(br) - ar) * t + 0.5f);
            const uint32_t og = static_cast<uint32_t>(ag + (static_cast<float>(bg) - ag) * t + 0.5f);
            const uint32_t ob = static_cast<uint32_t>(ab + (static_cast<float>(bb) - ab) * t + 0.5f);
            return (oa << 24) | (or_ << 16) | (og << 8) | ob;
        };
        for (int py = y0; py < y1; ++py) {
            const float v = static_cast<float>(py - y) * invH;
            uint32_t fillCol;
            if (v < 0.46f) {
                fillCol = lerpCol(cTop, cMidHi, v / 0.46f);
            } else if (v < 0.52f) {
                // Crisp Office 2007 glass waterline reflection break
                fillCol = lerpCol(cMidHi, cMidLo, (v - 0.46f) / 0.06f);
            } else {
                fillCol = lerpCol(cMidLo, cBot, (v - 0.52f) / 0.48f);
            }
            const uint32_t rimCol = lerpCol(rimTop, rimBot, v);
            uint32_t *drow = fb + static_cast<size_t>(py) * kCanvasW;
            const float dyCorner = (py < y + r) ? static_cast<float>(y + r - py)
                                 : ((py >= y + h - r) ? static_cast<float>(py - (y + h - 1 - r)) : 0.0f);
            for (int px = x0; px < x1; ++px) {
                const float dxCorner = (px < x + r) ? static_cast<float>(x + r - px)
                                     : ((px >= x + w - r) ? static_cast<float>(px - (x + w - 1 - r)) : 0.0f);
                float dist = 0.0f;
                if (dxCorner > 0.0f && dyCorner > 0.0f) {
                    dist = std::sqrt(dxCorner * dxCorner + dyCorner * dyCorner) - rf;
                } else {
                    const float ex = std::max(static_cast<float>(x - px), static_cast<float>(px - (x + w - 1)));
                    const float ey = std::max(static_cast<float>(y - py), static_cast<float>(py - (y + h - 1)));
                    dist = std::max(ex, ey);
                }
                if (dist > 0.7f) continue;
                const float cov = std::max(0.0f, std::min(1.0f, 0.7f - dist));
                uint32_t c = fillCol;
                const bool onOuterRim = (dist > -1.35f) || (py == y) || (py == y + h - 1) || (px == x) || (px == x + w - 1);
                const bool onInnerTop = (!onOuterRim && py == y + 1 && px > x + r / 2 && px < x + w - 1 - r / 2);
                if (onOuterRim) c = rimCol;
                else if (onInnerTop) c = blendPixel(fillCol, 0xFFFFFFFFu, 150u);
                const uint32_t effA = (static_cast<uint32_t>((c >> 24) & 0xFFu) * alpha * static_cast<uint32_t>(cov * 255.0f)) / (255u * 255u);
                if (effA > 0u) drow[px] = blendPixel(drow[px], c, static_cast<uint8_t>(effA));
            }
        }
    }

    // Zero-copy shared PNG cache (avoids duplicating 470KB tab_panel.png x5 + tiles x15).
    std::deque<ImageBuf> imgPool;
    std::map<std::string, const ImageBuf *> imgCache;
    bool wantsSysStats = false;

    const ImageBuf *loadCachedPng(const std::string &fullPath) {
        auto it = imgCache.find(fullPath);
        if (it != imgCache.end()) return it->second;
        ImageBuf tmp;
        if (!png.load(fullPath, tmp) || tmp.w <= 0 || tmp.h <= 0) return nullptr;
        imgPool.push_back(std::move(tmp));
        const ImageBuf *ptr = &imgPool.back();
        imgCache[fullPath] = ptr;
        return ptr;
    }

    // v0.11.13: charging frame-rate throttle (10 FPS) & dirty-skip cache
    uint64_t lastChgMs = 0;
    uint8_t  lastChgTabBit = 0;
    uint8_t  lastChgLang = 2;
    uint8_t  lastChgFull = 2;
    int      lastChgSoc = -1;
    int      lastChgPwr = -1;
    int      lastChgVolt = -1;
    int      lastChgCurr = -1;
    int      lastChgEta = -1;
    int      lastChgRng = -1;
    int      lastChgTemp = -999;
    bool     chgFullDrawn = false;

    // v0.11.12: load-time power redline customization + lightweight card fade transition
    bool hasRedlineOverride = false;
    float redlineKw = 12.0f;
    int tabTransitionMs = 0;
    bool cardAnimActive = false;
    uint64_t cardAnimStartMs = 0;
    uint8_t cardAnimTabBit = 0;
    DirtyBox cardAnimBox{ 0, 0, 0, 0 };

    bool parseLayoutFile(const std::string &dir, std::string &errOut, bool bakeAssets, bool deferChargingPrewarm = false) {
        std::string tStr;
        if (!readFileToString(dir + "/theme.json", tStr)) {
            errOut = "E_THEME: missing theme.json";
            return false;
        }
        JVal tj;
        if (!JParser(tStr.data(), tStr.size()).parse(tj) || tj.type != JVal::Obj) {
            errOut = "E_THEME: invalid theme.json";
            return false;
        }
        themeId   = tj.str("id", "unknown");
        homeMode  = tj.str("home_mode", "declarative");
        fps60     = tj.flag("fps60", false);
        schemaVer = tj.numi("schema", 1);

        if (homeMode == "elf") {
            std::string rel = tj.str("home_exec", "");
            if (rel.empty() || rel.find("..") != std::string::npos || rel[0] == '/') {
                errOut = "E_THEME: invalid home_exec";
                return false;
            }
            elfExec = dir + "/" + rel;
            if (::access(elfExec.c_str(), X_OK) != 0) {
                errOut = "E_THEME: home_exec not executable";
                return false;
            }
            canvasH = kMaxCanvasH;
            keepOnTabs = true;
            return true;
        }

        std::string lStr;
        if (!readFileToString(dir + "/home/layout.json", lStr)) {
            errOut = "E_THEME: missing home/layout.json";
            return false;
        }
        JVal lj;
        if (!JParser(lStr.data(), lStr.size()).parse(lj) || lj.type != JVal::Obj) {
            errOut = "E_THEME: invalid home/layout.json";
            return false;
        }

        const int lSchema = lj.numi("schema", schemaVer);
        if (lSchema > schemaVer) schemaVer = lSchema;
        const int wantH = lj.numi("canvas_h", (schemaVer >= 2) ? kMaxCanvasH : kLegacyH);
        canvasH = (wantH == kMaxCanvasH || wantH == kLegacyH) ? wantH
                  : ((schemaVer >= 2) ? kMaxCanvasH : kLegacyH);

        bgColor      = parseHexColor(lj.str("background", "#000000"), 0xFF000000u);
        bgImageRel   = lj.str("background_image", "");
        topFadePx    = lj.numi("top_fade_px", (schemaVer >= 2) ? 0 : 56);
        botFadePx    = lj.numi("bottom_fade_px", (schemaVer >= 2) ? 0 : 48);
        customTabBar = lj.flag("custom_tab_bar", false);
        keepOnTabs   = lj.flag("keep_on_tabs", schemaVer >= 2);
        tabTransitionMs = std::max(0, std::min(400, lj.numi("tab_transition_ms", 0)));
        cardAnimActive = false;
        cardAnimStartMs = 0;
        cardAnimTabBit = 0;
        cardAnimBox = { 0, 0, 0, 0 };

        statusMask = HK_SLAYER_DEFAULT_MASK;
        gearPosX = -1;
        gearPosY = -1;
        if (const JVal *sl = lj.get("status_layer")) {
            if (sl->type == JVal::Obj) {
                auto upd = [&](const char *k, uint32_t bit) {
                    const bool cur = (statusMask & bit) != 0u;
                    if (parseStatusFlag(sl->get(k), cur)) statusMask |= bit;
                    else statusMask &= ~bit;
                };
                upd("battery", HK_SLAYER_BATTERY);
                upd("weather", HK_SLAYER_WEATHER);
                upd("clock",   HK_SLAYER_CLOCK);
                upd("gear",    HK_SLAYER_GEAR);
                upd("mode",    HK_SLAYER_MODE);
                upd("ready",   HK_SLAYER_READY);
                upd("cruise",  HK_SLAYER_CRUISE);
                upd("radar",   HK_SLAYER_RADAR);
                if (const JVal *gp = sl->get("gear_pos")) {
                    if (gp->type == JVal::Arr && gp->a.size() >= 2 &&
                        gp->a[0].type == JVal::Num && gp->a[1].type == JVal::Num) {
                        gearPosX = static_cast<int16_t>(std::llround(gp->a[0].n));
                        gearPosY = static_cast<int16_t>(std::llround(gp->a[1].n));
                    }
                }
            }
        }

        const std::string fontRel = lj.str("font", "");
        const std::string digitFontRel = lj.str("digit_font", "");

        // Load declarative theme customization defaults (`home/settings.json`) + user overrides.
        cfgStr.clear();
        cfgBool.clear();
        auto loadCfgObj = [&](const JVal &o, bool isSchema) {
            if (isSchema) {
                const JVal *items = o.get("items");
                if (!items || items->type != JVal::Arr) return;
                for (size_t i = 0; i < items->a.size(); ++i) {
                    const JVal &it = items->a[i];
                    if (it.type != JVal::Obj) continue;
                    const std::string k = it.str("key");
                    const std::string typ = it.str("type", "enum");
                    if (k.empty()) continue;
                    const JVal *dv = it.get("default");
                    if (!dv) continue;
                    if (typ == "bool" && dv->type == JVal::Bool) cfgBool[k] = dv->b;
                    else if (dv->type == JVal::Str) cfgStr[k] = dv->s;
                }
            } else {
                for (std::map<std::string, JVal>::const_iterator it = o.o.begin(); it != o.o.end(); ++it) {
                    const std::string &k = it->first;
                    const JVal &v = it->second;
                    if (v.type == JVal::Bool) cfgBool[k] = v.b;
                    else if (v.type == JVal::Str) cfgStr[k] = v.s;
                }
            }
        };
        {
            std::string sStr;
            if (readFileToString(dir + "/home/settings.json", sStr)) {
                JVal sj;
                if (JParser(sStr.data(), sStr.size()).parse(sj) && sj.type == JVal::Obj) {
                    loadCfgObj(sj, true);
                }
            }
            std::string uPath = overrideCfgPath;
            if (uPath.empty()) {
                const char *envRoot = std::getenv("HARUKAZE_ROOT");
                const std::string hkRoot = (envRoot && envRoot[0]) ? std::string(envRoot)
                                                                   : std::string("/media/flash/userdata/harukaze");
                uPath = hkRoot + "/theme_cfg/" + themeId + ".json";
            }
            std::string uStr;
            if (readFileToString(uPath, uStr)) {
                JVal uj;
                if (JParser(uStr.data(), uStr.size()).parse(uj) && uj.type == JVal::Obj) {
                    loadCfgObj(uj, false);
                }
            }
        }
        uint32_t accentOverride = 0u;
        bool hasAccentOverride = false;
        {
            auto ait = cfgStr.find("accent_color");
            if (ait != cfgStr.end() && ait->second.size() >= 7 && ait->second[0] == '#') {
                accentOverride = parseHexColor(ait->second, 0xFF00D4FFu);
                hasAccentOverride = true;
            }
        }
        hasRedlineOverride = false;
        redlineKw = 12.0f;
        {
            auto rit = cfgStr.find("power_redline_kw");
            if (rit != cfgStr.end() && !rit->second.empty()) {
                char *ep = nullptr;
                double v = std::strtod(rit->second.c_str(), &ep);
                if (ep != rit->second.c_str()) {
                    redlineKw = static_cast<float>(std::max(6.0, std::min(15.0, v)));
                    hasRedlineOverride = true;
                }
            }
        }

        introEnabled = false;
        introDurationMs = 1150;
        introSweepSpeed = true;
        introSweepSpeedMax = 188.0f;
        introSweepPower = true;
        introSweepLean = true;
        if (const JVal *ia = lj.get("intro_anim")) {
            if (ia->type == JVal::Obj) {
                introEnabled       = ia->flag("enabled", true);
                introDurationMs    = std::max(300, std::min(3000, ia->numi("duration_ms", 1150)));
                introSweepSpeed    = ia->flag("sweep_speed", true);
                introSweepSpeedMax = static_cast<float>(std::max(10.0, std::min(299.0, ia->num("sweep_speed_max", 188.0))));
                introSweepPower    = ia->flag("sweep_power", true);
                introSweepLean     = ia->flag("sweep_lean", true);
            }
        }
        {
            auto it = cfgBool.find("intro_anim");
            if (it != cfgBool.end()) introEnabled = it->second;
        }
        introStarted = false;
        introDone = !introEnabled;
        introStartMs = 0;

        chargingEnabled = false;
        chargingStyle = "cyan_tech";
        chargingAccent = hasAccentOverride ? accentOverride : 0xFF00D4FFu;
        chargingAccent2 = 0xFF00E5A0u;
        chargingTitle.clear();
        chargingTitleEn.clear();
        chgRibbonIdx = -1;
        chgShelfIdx = -1;
        chgRibbonMinX = 0;
        chgRibbonMaxX = 0;
        if (const JVal *cg = lj.get("charging")) {
            if (cg->type == JVal::Obj) {
                chargingEnabled = cg->flag("enabled", true);
                chargingStyle   = cg->str("style", "cyan_tech");
                chargingAccent  = hasAccentOverride ? accentOverride : parseHexColor(cg->str("accent", "#00D4FF"), 0xFF00D4FFu);
                chargingAccent2 = parseHexColor(cg->str("accent2", "#00E5A0"), 0xFF00E5A0u);
                chargingTitle   = cg->str("title", "");
                chargingTitleEn = cg->str("title_en", "");
            }
        }
        {
            auto it = cfgBool.find("charging_anim");
            if (it != cfgBool.end() && chargingEnabled) chargingEnabled = it->second;
        }

        cards.clear();
        widgets.clear();
        imgCache.clear();
        imgPool.clear();
        wantsSysStats = false;
        deferredImgs.clear();
        deferredSizeCps.clear();
        deferredDigitSizeCps.clear();
        hasDeferredPrewarm = false;
        std::map<int, std::set<uint32_t>> sizeCps;
        std::map<int, std::set<uint32_t>> digitSizeCps;
        static const char *kDigitsStr = "0123456789.-+PHDRN ";
        static const char *kDigitFontStr = "0123456789.-+PHDRN km/h%kWGg:";
        static const char *kBaseCjkStr =
            "投屏通话记录音乐主页设置"
            "单次总里程平均能耗电耗今日行驶时间"
            "前轮胎压胎温后轮动能回收电压流芯压差电机控温度池母线体高低剩余容量"
            "倾角值峰值档挡模式状态离线准备就绪未播放蓝牙已连接断开手机暂停切功能分区上下"
            "按「」进入查看详情系统工具应用扩展桌面车联无线热更中心界面控制"
            "本次累计最高车速百公里约时段待机中统计";
        auto addAsciiTo = [&](std::map<int, std::set<uint32_t>> &target, int px) {
            if (px < 8 || px > 240) return;
            std::set<uint32_t> &s = target[px];
            for (uint32_t cp = 0x20u; cp <= 0x7Eu; ++cp) s.insert(cp);
            s.insert(0x00B0u); // °
            s.insert(0x00B7u); // ·
            s.insert(0x00D7u); // ×
            s.insert(0x2014u); // —
        };
        auto addDigitsTo = [&](std::map<int, std::set<uint32_t>> &target, int px) {
            if (px < 8 || px > 240) return;
            std::set<uint32_t> &s = target[px];
            for (const char *p = kDigitsStr; *p; ++p) s.insert(static_cast<uint32_t>(*p));
            s.insert(0x00B0u);
        };
        auto addDigitFontTo = [&](std::map<int, std::set<uint32_t>> &target, int px) {
            if (px < 8 || px > 240) return;
            std::set<uint32_t> &s = target[px];
            for (const char *p = kDigitFontStr; *p; ++p) s.insert(static_cast<uint32_t>(*p));
            s.insert(0x00B0u); // °
            s.insert(0x00D7u); // ×
            s.insert(0x00B7u); // ·
            s.insert(0x2014u); // —
        };
        auto addCjk = [&](int px) {
            if (px < 8 || px > 240) return;
            collectUtf8Cps(std::string(kBaseCjkStr), sizeCps[px]);
            sizeCps[px].insert(0x300Cu);
            sizeCps[px].insert(0x300Du);
        };

        if (const JVal *ca = lj.get("cards")) {
            if (ca->type == JVal::Arr) {
                for (size_t i = 0; i < ca->a.size(); ++i) {
                    const JVal &co = ca->a[i];
                    CardSpec cs;
                    cs.x = co.numi("x"); cs.y = co.numi("y");
                    cs.w = co.numi("w"); cs.h = co.numi("h");
                    cs.radius = co.numi("radius", 18);
                    cs.color  = parseHexColor(co.str("color", "#121212"), 0xFF121212u);
                    cs.borderColor = parseHexColor(co.str("border_color", "#00000000"), 0x00000000u);
                    cs.tabMask = parseTabMask(co.get("visible_tabs"));
                    cs.groupMask = parseGroupMask(co.get("visible_groups"));
                    if (cs.tabMask != TB_ALL || cs.groupMask != 0x07u) {
                        // Conditional card becomes a dynamic WT_Card at the front of widgets[]
                        WidgetSpec wc;
                        wc.type = WT_Card;
                        wc.x = cs.x; wc.y = cs.y; wc.w = cs.w; wc.h = cs.h;
                        wc.radius = cs.radius;
                        wc.color = cs.color;
                        wc.borderColor = cs.borderColor;
                        wc.tabMask = cs.tabMask;
                        wc.groupMask = cs.groupMask;
                        wc.hasCondition = true;
                        widgets.push_back(std::move(wc));
                    } else {
                        cards.push_back(cs);
                    }
                }
            }
        }

        const JVal *wa = lj.get("widgets");
        if (!wa || wa->type != JVal::Arr || wa->a.empty()) {
            errOut = "E_THEME: layout.json missing widgets[]";
            return false;
        }
        for (size_t i = 0; i < wa->a.size(); ++i) {
            const JVal &wo = wa->a[i];
            if (wo.type != JVal::Obj) continue;
            WidgetSpec ws;
            const std::string t = wo.str("type", "text");
            if (t == "image") ws.type = WT_Image;
            else if (t == "text") ws.type = WT_Text;
            else if (t == "bar") ws.type = WT_Bar;
            else if (t == "arc") ws.type = WT_Arc;
            else if (t == "image_rotate") ws.type = WT_ImageRotate;
            else if (t == "lean_gauge") ws.type = WT_LeanGauge;
            else if (t == "g_ball") ws.type = WT_GBall;
            else if (t == "sparkline") ws.type = WT_Sparkline;
            else if (t == "state_switch") ws.type = WT_StateSwitch;
            else if (t == "adaptive_slot") ws.type = WT_AdaptiveSlot;
            else if (t == "card") ws.type = WT_Card;
            else if (t == "tab_rail") ws.type = WT_TabRail;
            else if (t == "gear_rail") ws.type = WT_GearRail;
            else continue;

            ws.id        = wo.str("id");
            ws.bind      = wo.str("bind");
            ws.fmt       = wo.str("fmt", "%.0f");
            ws.suffix    = wo.str("suffix");
            ws.label     = wo.str("label");
            ws.labelEn   = wo.str("label_en");
            ws.source    = wo.str("source", "power_ring");
            ws.style     = wo.str("style");
            ws.x         = wo.numi("x"); ws.y = wo.numi("y");
            ws.w         = wo.numi("w"); ws.h = wo.numi("h");
            ws.radius    = wo.numi("radius", 16);
            ws.cx        = wo.numi("cx", ws.x + ws.w / 2);
            ws.cy        = wo.numi("cy", ws.y + ws.h / 2);
            ws.rOuter    = wo.numi("r_outer", wo.numi("radius", 60));
            ws.rInner    = wo.numi("r_inner", std::max(0, ws.rOuter - 12));
            ws.fontSize  = wo.numi("font_size", 24);
            ws.labelSize = wo.numi("label_size", 13);
            const std::string al = wo.str("align", "left");
            ws.align     = (al == "center") ? 1 : ((al == "right") ? 2 : 0);
            ws.visible   = wo.flag("visible", true);
            ws.vertical  = (wo.str("orientation", "h") == "v");
            ws.bidirectional = wo.flag("bidirectional", false);
            ws.peakHold  = wo.flag("peak_hold", false);
            ws.segments  = wo.numi("segments", 0);
            ws.minVal    = static_cast<float>(wo.num("min", 0.0));
            ws.maxVal    = static_cast<float>(wo.num("max", 100.0));
            ws.zeroVal   = static_cast<float>(wo.num("zero", 0.0));
            ws.zeroFrac  = static_cast<float>(wo.num("zero_frac", -1.0));
            ws.critVal   = static_cast<float>(wo.num("crit_val", 12000.0));
            ws.startDeg  = static_cast<float>(wo.num("start_deg", -135.0));
            ws.sweepDeg  = static_cast<float>(wo.num("sweep_deg", 270.0));
            ws.warnDeg   = static_cast<float>(wo.num("warn_deg", 35.0));
            ws.critDeg   = static_cast<float>(wo.num("crit_deg", 45.0));
            ws.maxG      = static_cast<float>(wo.num("max_g", 1.2));
            ws.color     = parseHexColor(wo.str("color", "#FFFFFF"), 0xFFFFFFFFu);
            ws.colorNeg  = parseHexColor(wo.str("color_neg", "#00E5A0"), 0xFF00E5A0u);
            ws.colorWarn = parseHexColor(wo.str("color_warn", "#FFB020"), 0xFFFFB020u);
            ws.colorCrit = parseHexColor(wo.str("color_crit", "#FF3388"), 0xFFFF3388u);
            ws.bgColor   = parseHexColor(wo.str("bg_color", "#222222"), 0xFF222222u);
            ws.borderColor = parseHexColor(wo.str("border_color", "#00000000"), 0x00000000u);
            ws.pivotX    = wo.numi("pivot_x", 0);
            ws.pivotY    = wo.numi("pivot_y", 0);
            ws.tabMask   = parseTabMask(wo.get("visible_tabs"));
            ws.groupMask = parseGroupMask(wo.get("visible_groups"));
            ws.hasCondition = (ws.tabMask != TB_ALL || ws.groupMask != 0x07u);
            ws.useDigitFont = (wo.str("font") == "digit");
            ws.tint = wo.flag("tint", false);
            ws.redlineBind = wo.flag("redline_bind", false);
            ws.tickKw = static_cast<float>(wo.num("tick_kw", -1.0));

            if (hasAccentOverride && wo.flag("accent_bind", false)) {
                ws.color = accentOverride;
                if ((ws.borderColor >> 24) > 0) {
                    ws.borderColor = (ws.borderColor & 0xFF000000u) | (accentOverride & 0x00FFFFFFu);
                }
            }
            if (hasRedlineOverride && ws.redlineBind && ws.type == WT_Bar) {
                ws.critVal = redlineKw * 1000.0f;
            }
            if (hasRedlineOverride && ws.tickKw > 0.0f && ws.type == WT_Text) {
                ws.color = (ws.tickKw >= redlineKw - 0.01f && redlineKw < 14.99f) ? 0xFFFF2E40u : 0xFFC6DCE4u;
            }
            const std::string cfgToggle = wo.str("config_toggle");
            if (!cfgToggle.empty()) {
                auto ti = cfgBool.find(cfgToggle);
                if (ti != cfgBool.end() && !ti->second) ws.visible = false;
            }
            const std::string cfgSlot = wo.str("config_slot");
            bool presetApplied = false;
            if (!cfgSlot.empty()) {
                auto si = cfgStr.find(cfgSlot);
                const JVal *presets = wo.get("slot_presets");
                if (si != cfgStr.end() && presets && presets->type == JVal::Obj) {
                    const JVal *po = presets->get(si->second.c_str());
                    if (po && po->type == JVal::Obj) {
                        presetApplied = true;
                        const std::string pBind    = po->str("bind");
                        const std::string pLabel   = po->str("label");
                        const std::string pLabelEn = po->str("label_en");
                        const std::string pFmt     = po->str("fmt", ws.fmt);
                        const std::string pUnit    = po->str("unit", ws.suffix);
                        const std::string pSuf     = po->str("suffix", pUnit);
                        const uint32_t pCol = po->get("color") ? parseHexColor(po->str("color"), ws.color) : ws.color;
                        if (ws.type == WT_AdaptiveSlot) {
                            ws.candidates.clear();
                            AdaptiveCand ac;
                            ac.bind    = pBind;
                            ac.label   = pLabel;
                            ac.labelEn = pLabelEn;
                            ac.fmt     = pFmt;
                            ac.unit    = pUnit;
                            ac.color   = pCol;
                            const int ls = ws.labelSize > 0 ? ws.labelSize : 13;
                            collectUtf8Cps(ac.label, sizeCps[ls]);
                            collectUtf8Cps(ac.unit, sizeCps[ws.fontSize]);
                            ws.candidates.push_back(ac);
                        } else {
                            if (!pBind.empty()) ws.bind = pBind;
                            if (!pLabel.empty()) ws.label = pLabel;
                            if (!pLabelEn.empty()) ws.labelEn = pLabelEn;
                            ws.fmt = pFmt;
                            ws.suffix = pSuf;
                            ws.color = pCol;
                        }
                    }
                }
            }

            if (ws.type == WT_TabRail) {
                keepOnTabs = true;
                customTabBar = true;
                ws.radius = wo.numi("radius", 10);
                ws.showLabels = wo.flag("show_labels", true);
                ws.iconSize = wo.numi("icon_size", 0);
                ws.slotSize = std::max(0, wo.numi("slot_size", wo.numi("item_step", 0)));
                ws.railSlideMs = std::max(0, std::min(600, wo.numi("slide_ms", 140)));
                ws.curRailPos = -1.0f;
                ws.railBgColor = parseHexColor(wo.str("rail_bg", "#00000000"), 0x00000000u);
                ws.railStyle = wo.str("rail_style", "");
                if (!wo.get("border_color")) {
                    ws.borderColor = ws.color;
                }
                auto loadTabIconObj = [&](const char *field, const ImageBuf *outArr[6]) {
                    if (!bakeAssets) return;
                    const JVal *io = wo.get(field);
                    if (!io || io->type != JVal::Obj) return;
                    static const char *kKeys[6] = { "cast", "phone", "music", "home", "settings", "harukaze" };
                    for (int k = 0; k < 6; ++k) {
                        std::string rel = io->str(kKeys[k]);
                        if (rel.empty() && k == 1) {
                            rel = io->str("call");
                            if (rel.empty()) rel = io->str("call_log");
                        }
                        if (!rel.empty() && rel.find("..") == std::string::npos && rel[0] != '/') {
                            outArr[k] = loadCachedPng(dir + "/" + rel);
                        }
                    }
                };
                loadTabIconObj("icons", ws.tabIconPtrs);
                loadTabIconObj("icons_active", ws.tabIconActivePtrs);
                auto loadTabLabels = [&](const char *field, std::string outArr[6]) {
                    if (const JVal *lb = wo.get(field)) {
                        static const char *kKeys[6] = { "cast", "phone", "music", "home", "settings", "harukaze" };
                        if (lb->type == JVal::Obj) {
                            for (int k = 0; k < 6; ++k) {
                                std::string s = lb->str(kKeys[k]);
                                if (s.empty() && k == 1) {
                                    s = lb->str("call");
                                    if (s.empty()) s = lb->str("call_log");
                                }
                                outArr[k] = s;
                            }
                        } else if (lb->type == JVal::Arr) {
                            for (int k = 0; k < 6 && static_cast<size_t>(k) < lb->a.size(); ++k) {
                                if (lb->a[k].type == JVal::Str) outArr[k] = lb->a[k].s;
                            }
                        }
                    }
                };
                loadTabLabels("labels", ws.tabLabels);
                loadTabLabels("labels_en", ws.tabLabelsEn);
            }

            // v0.11.13: During fast boot, defer PNG decodes & glyph prewarm for non-Home tabs
            // and FN7 groups 1/2 until right AFTER Frame #1 is published on screen!
            const bool needAtBoot = !deferChargingPrewarm ||
                                    (((ws.tabMask & TB_HOME) != 0u) && ((ws.groupMask & 1u) != 0u));
            std::map<int, std::set<uint32_t>> &targetSizeCps  = needAtBoot ? sizeCps : deferredSizeCps;
            std::map<int, std::set<uint32_t>> &targetDigitCps = needAtBoot ? digitSizeCps : deferredDigitSizeCps;
            std::map<int, std::set<uint32_t>> &wCps = ws.useDigitFont ? targetDigitCps : targetSizeCps;
            if (!ws.label.empty())  {
                collectUtf8Cps(ws.label, wCps[ws.fontSize]);
                if (ws.labelSize > 0) collectUtf8Cps(ws.label, targetSizeCps[ws.labelSize]);
            }
            if (!ws.suffix.empty()) {
                collectUtf8Cps(ws.suffix, wCps[ws.fontSize]);
            }

            if (const JVal *th = wo.get("thresholds")) {
                if (th->type == JVal::Arr) {
                    for (size_t k = 0; k < th->a.size(); ++k) {
                        ws.thresholds.push_back({ static_cast<float>(th->a[k].num("min", 0.0)),
                                                  parseHexColor(th->a[k].str("color", "#FFFFFF")) });
                    }
                }
            }
            if (const JVal *ca = wo.get("candidates")) {
                if (!presetApplied && ca->type == JVal::Arr) {
                    const int ls = ws.labelSize > 0 ? ws.labelSize : 13;
                    for (size_t k = 0; k < ca->a.size(); ++k) {
                        AdaptiveCand ac;
                        ac.bind    = ca->a[k].str("bind");
                        ac.label   = ca->a[k].str("label");
                        ac.labelEn = ca->a[k].str("label_en");
                        ac.fmt     = ca->a[k].str("fmt", "%.1f");
                        ac.unit    = ca->a[k].str("unit");
                        ac.color   = parseHexColor(ca->a[k].str("color", "#FFFFFF"));
                        collectUtf8Cps(ac.label, targetSizeCps[ls]);
                        collectUtf8Cps(ac.unit, targetSizeCps[ws.fontSize]);
                        ws.candidates.push_back(ac);
                    }
                }
            }
            if (const JVal *cs = wo.get("cases")) {
                if (cs->type == JVal::Arr) {
                    for (size_t k = 0; k < cs->a.size(); ++k) {
                        StateCase sc;
                        sc.match   = cs->a[k].str("match");
                        sc.text    = cs->a[k].str("text", sc.match);
                        sc.textEn  = cs->a[k].str("text_en");
                        sc.color   = parseHexColor(cs->a[k].str("color", "#FFFFFF"));
                        sc.bgColor = parseHexColor(cs->a[k].str("bg_color", "#00000000"), 0x00000000u);
                        collectUtf8Cps(sc.text, wCps[ws.fontSize]);
                        ws.cases.push_back(sc);
                    }
                }
            }
            if (ws.bind.rfind("sys.", 0) == 0) wantsSysStats = true;
            const std::string srcRel = wo.str("src");
            if (bakeAssets && !srcRel.empty() && srcRel.find("..") == std::string::npos && srcRel[0] != '/') {
                const std::string fullSrc = dir + "/" + srcRel;
                if (ws.type == WT_Bar || (ws.type == WT_Image && ws.redlineBind && hasRedlineOverride)) {
                    if (needAtBoot) {
                        png.load(fullSrc, ws.img);
                    } else {
                        deferredImgs.push_back({ static_cast<int>(widgets.size()), fullSrc });
                        hasDeferredPrewarm = true;
                    }
                } else if (ws.type == WT_Image) {
                    if (needAtBoot) {
                        ws.imgPtr = loadCachedPng(fullSrc);
                    } else {
                        auto cit = imgCache.find(fullSrc);
                        if (cit != imgCache.end()) {
                            ws.imgPtr = cit->second;
                        } else {
                            deferredImgs.push_back({ static_cast<int>(widgets.size()), fullSrc });
                            hasDeferredPrewarm = true;
                        }
                    }
                } else if (needAtBoot) {
                    png.load(fullSrc, ws.img);
                } else {
                    deferredImgs.push_back({ static_cast<int>(widgets.size()), fullSrc });
                    hasDeferredPrewarm = true;
                }
            }
            // v0.11.12: Compress masked WT_Bar ribbons to 1-byte alpha mask (saves ~675 KB on 954x236!)
            if (bakeAssets && ws.type == WT_Bar && ws.img.w > 0 && ws.img.h > 0) {
                const size_t n = static_cast<size_t>(ws.img.w) * static_cast<size_t>(ws.img.h);
                ws.maskW = ws.img.w;
                ws.maskH = ws.img.h;
                ws.ribbonMask.resize(n);
                for (size_t k = 0; k < n; ++k) {
                    ws.ribbonMask[k] = static_cast<uint8_t>((ws.img.argb[k] >> 24) & 0xFFu);
                }
                std::vector<uint32_t>().swap(ws.img.argb);
                ws.img.w = 0;
                ws.img.h = 0;
            }
            // v0.11.12: Zero-cost load-time power redline recolor + sparse packing for WT_Image overlays
            if (bakeAssets && ws.type == WT_Image && ws.img.w > 0 && ws.img.h > 0) {
                const int iw = ws.img.w, ih = ws.img.h;
                if (ws.redlineBind && hasRedlineOverride && std::fabs(redlineKw - 12.0f) > 0.1f) {
                    // Neutralize factory-baked 12 kW red pixels to crisp white preserving alpha
                    for (int py = 0; py < ih; ++py) {
                        uint32_t *row = ws.img.argb.data() + static_cast<size_t>(py) * iw;
                        for (int px = 0; px < iw; ++px) {
                            const uint32_t p = row[px];
                            const uint32_t a = (p >> 24) & 0xFFu;
                            if (!a) continue;
                            const uint32_t r = (p >> 16) & 0xFFu;
                            const uint32_t g = (p >> 8) & 0xFFu;
                            const uint32_t b = p & 0xFFu;
                            if (r > 180u && g < 90u && b < 100u) {
                                row[px] = (a << 24) | 0xEEF8FCu;
                            }
                        }
                    }
                    // Recolor top rail [critX..w-1] and draw crisp 3px vertical red drop tick at critX
                    if (redlineKw < 14.99f && iw >= 100 && ih >= 90) {
                        const int critX = std::max(1, std::min(iw - 2,
                            static_cast<int>(std::lround(iw * (0.1971f + (1.0f - 0.1971f) * (redlineKw / 15.0f))))));
                        for (int px = critX; px < iw; ++px) {
                            int topY = -1;
                            for (int py = 0; py <= 32; ++py) {
                                if ((ws.img.argb[static_cast<size_t>(py) * iw + px] >> 24) > 10u) {
                                    topY = py;
                                    break;
                                }
                            }
                            if (topY < 0) continue;
                            const int limY = std::min(ih - 1, topY + 5);
                            for (int py = topY; py <= limY; ++py) {
                                uint32_t &p = ws.img.argb[static_cast<size_t>(py) * iw + px];
                                const uint32_t a = (p >> 24) & 0xFFu;
                                if (a) p = (a << 24) | 0xFF2034u;
                            }
                        }
                        const int botY = (critX > 802) ? std::min(ih - 1, 80) : std::min(ih - 1, 62);
                        for (int py = 24; py <= botY; ++py) {
                            for (int dx = -1; dx <= 1; ++dx) {
                                const int px = critX + dx;
                                if (px >= 0 && px < iw) {
                                    ws.img.argb[static_cast<size_t>(py) * iw + px] = 0xFFFF2034u;
                                }
                            }
                        }
                    }
                }
                const size_t n = static_cast<size_t>(iw) * static_cast<size_t>(ih);
                size_t opaqueCnt = 0;
                for (size_t k = 0; k < n; ++k) {
                    if ((ws.img.argb[k] >> 24) > 0u) ++opaqueCnt;
                }
                if (opaqueCnt > 0 && opaqueCnt * 100u < n * 30u && iw <= 65535 && ih <= 65535) {
                    ws.sparsePx.reserve(opaqueCnt);
                    for (int py = 0; py < ih; ++py) {
                        const uint32_t *row = ws.img.argb.data() + static_cast<size_t>(py) * iw;
                        for (int px = 0; px < iw; ++px) {
                            if ((row[px] >> 24) > 0u) {
                                ws.sparsePx.push_back({ static_cast<uint16_t>(px), static_cast<uint16_t>(py), row[px] });
                            }
                        }
                    }
                    ws.sparseW = iw;
                    ws.sparseH = ih;
                    std::vector<uint32_t>().swap(ws.img.argb);
                    ws.img.w = 0;
                    ws.img.h = 0;
                }
            }
            // Per-widget exact font-size glyph sets (avoids rasterizing CJK at unused sizes)
            auto addAsciiTarget = [&](int px) { addAsciiTo(targetSizeCps, px); };
            if (ws.type == WT_TabRail) {
                if (ws.showLabels) {
                    const int ls = ws.labelSize > 0 ? ws.labelSize : 11;
                    addAsciiTarget(ls);
                    collectUtf8Cps(std::string("投屏通话音乐主页设置HK"), targetSizeCps[ls]);
                    for (int k = 0; k < 6; ++k) {
                        if (!ws.tabLabels[k].empty()) collectUtf8Cps(ws.tabLabels[k], targetSizeCps[ls]);
                    }
                }
            } else if (ws.type == WT_GearRail) {
                addDigitsTo(wCps, ws.fontSize);
                addDigitsTo(wCps, std::max(20, (ws.fontSize * 75) / 100));
                addDigitsTo(wCps, std::max(22, (ws.fontSize * 75) / 100));
            } else if (ws.type == WT_LeanGauge) {
                if (ws.style == "bar") {
                    addAsciiTarget(11);
                    addAsciiTarget(15);
                    if (!ws.label.empty()) collectUtf8Cps(ws.label, targetSizeCps[15]);
                    else collectUtf8Cps(std::string("倾角"), targetSizeCps[15]);
                    addAsciiTarget(20);
                } else if (ws.style == "minimal_bar") {
                    const int numPx = (ws.fontSize == 24) ? 18 : ws.fontSize;
                    addAsciiTo(wCps, numPx);
                    if (numPx != ws.fontSize) addAsciiTo(wCps, ws.fontSize);
                } else {
                    addAsciiTarget(13);
                    addAsciiTarget(16);
                    addAsciiTarget(26);
                }
            } else if (ws.type == WT_GBall) {
                if (ws.style == "bar") {
                    addAsciiTarget(11);
                    addAsciiTarget(15);
                    if (!ws.label.empty()) collectUtf8Cps(ws.label, targetSizeCps[15]);
                    else collectUtf8Cps(std::string("G值"), targetSizeCps[15]);
                    addAsciiTarget(20);
                } else if (ws.style == "minimal_bar") {
                    const int numPx = (ws.fontSize == 24) ? 18 : ws.fontSize;
                    addAsciiTo(wCps, numPx);
                    if (numPx != ws.fontSize) addAsciiTo(wCps, ws.fontSize);
                } else {
                    addAsciiTarget(14);
                    addAsciiTarget(15);
                }
            } else if (ws.type == WT_AdaptiveSlot) {
                const int ls = ws.labelSize > 0 ? ws.labelSize : 13;
                addAsciiTarget(ls);
                if (ws.fontSize < 48) addAsciiTarget(ws.fontSize);
                else addDigitsTo(targetSizeCps, ws.fontSize);
            } else if (ws.type == WT_StateSwitch) {
                if (ws.fontSize < 48) addAsciiTo(wCps, ws.fontSize);
                else if (ws.useDigitFont) addDigitFontTo(targetDigitCps, ws.fontSize);
                else addDigitsTo(targetSizeCps, ws.fontSize);
            } else if (ws.type == WT_Text) {
                if (ws.useDigitFont) {
                    if (!ws.bind.empty()) {
                        if (ws.fontSize < 48) addAsciiTo(targetDigitCps, ws.fontSize);
                        else addDigitFontTo(targetDigitCps, ws.fontSize);
                    }
                } else {
                    if (ws.fontSize < 48) addAsciiTarget(ws.fontSize);
                    else addDigitsTo(targetSizeCps, ws.fontSize);
                    if (ws.bind.rfind("home.", 0) == 0 || ws.bind.rfind("music.", 0) == 0 ||
                        ws.bind.rfind("tab.", 0) == 0 || ws.bind.rfind("cast.", 0) == 0 ||
                        ws.bind.rfind("phone.", 0) == 0) {
                        // Defer the large 120+ CJK block until after Frame #1 during fast boot.
                        if (deferChargingPrewarm) {
                            collectUtf8Cps(std::string(kBaseCjkStr), deferredSizeCps[ws.fontSize]);
                            deferredSizeCps[ws.fontSize].insert(0x300Cu);
                            deferredSizeCps[ws.fontSize].insert(0x300Du);
                            hasDeferredPrewarm = true;
                        } else {
                            addCjk(ws.fontSize);
                        }
                    }
                }
            }
            const int wi = static_cast<int>(widgets.size());
            if (ws.id == "power_ribbon" && ws.maskW > 0 && ws.maskH > 0) {
                chgRibbonIdx = wi;
                int minX = ws.maskW, maxX = 0;
                for (int py = 0; py < ws.maskH; ++py) {
                    const uint8_t *row = ws.ribbonMask.data() + static_cast<size_t>(py) * ws.maskW;
                    for (int px = 0; px < ws.maskW; ++px) {
                        if (row[px] > 20u) {
                            if (px < minX) minX = px;
                            if (px > maxX) maxX = px;
                        }
                    }
                }
                if (minX <= maxX) {
                    chgRibbonMinX = ws.x + (minX * (ws.w > 0 ? ws.w : ws.maskW)) / ws.maskW;
                    chgRibbonMaxX = ws.x + (maxX * (ws.w > 0 ? ws.w : ws.maskW)) / ws.maskW;
                }
            } else if (ws.id == "bottom_shelf" && (ws.getImg() != nullptr || !ws.sparsePx.empty())) {
                chgShelfIdx = wi;
            }
            widgets.push_back(std::move(ws));
        }

        if (!validateWidgets(widgets, canvasH, statusMask, keepOnTabs, errOut)) return false;
        if (!bakeAssets) return true;

        if (chargingEnabled) {
            std::map<int, std::set<uint32_t>> &chgSizeCps  = deferChargingPrewarm ? deferredSizeCps : sizeCps;
            std::map<int, std::set<uint32_t>> &chgDigitCps = deferChargingPrewarm ? deferredDigitSizeCps : digitSizeCps;
            static const char *kChgCjk = "正在充电已充满功率电压电流预计耗时续航小时分秒待机电池温度当前模式充入中满电状态量完成功能页%";
            static const int kChgAsciiPx[] = { 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 26, 28, 36, 42, 76, 88 };
            for (size_t k = 0; k < sizeof(kChgAsciiPx) / sizeof(kChgAsciiPx[0]); ++k) {
                addAsciiTo(chgSizeCps, kChgAsciiPx[k]);
            }
            static const int kChgCjkPx[] = { 11, 12, 13, 14, 15, 16, 20, 22, 24 };
            for (size_t k = 0; k < sizeof(kChgCjkPx) / sizeof(kChgCjkPx[0]); ++k) {
                collectUtf8Cps(std::string(kChgCjk), chgSizeCps[kChgCjkPx[k]]);
            }
            if (!chargingTitle.empty()) collectUtf8Cps(chargingTitle, chgSizeCps[20]);
            if (!digitFontRel.empty()) {
                static const int kChgDigPx[] = { 13, 14, 18, 24, 28, 32, 42, 76, 88, 110, 156 };
                static const char *kChgDigExtra = "VACSOFUL\xC2\xB0";
                for (size_t k = 0; k < sizeof(kChgDigPx) / sizeof(kChgDigPx[0]); ++k) {
                    addDigitFontTo(chgDigitCps, kChgDigPx[k]);
                    collectUtf8Cps(std::string(kChgDigExtra), chgDigitCps[kChgDigPx[k]]);
                }
            }
            if (deferChargingPrewarm) hasDeferredPrewarm = true;
        }

        std::string fontFull;
        if (!fontRel.empty() && fontRel.find("..") == std::string::npos && fontRel[0] != '/') {
            fontFull = dir + "/" + fontRel;
        }
        std::string digitFontFull;
        if (!digitFontRel.empty() && digitFontRel.find("..") == std::string::npos && digitFontRel[0] != '/') {
            digitFontFull = dir + "/" + digitFontRel;
        }
        font.init(fontFull, true);
        if (!digitFontFull.empty()) {
            digitFont.init(digitFontFull, false);
        } else {
            digitFont.reset();
        }
        if (digitFont.wasLoaded()) {
            digitFont.prewarm(digitSizeCps);
        } else {
            for (auto it = digitSizeCps.begin(); it != digitSizeCps.end(); ++it) {
                sizeCps[it->first].insert(it->second.begin(), it->second.end());
            }
        }
        font.prewarm(sizeCps);
        bakeStaticBg(dir);
        if (!hasDeferredPrewarm) {
            font.releaseLoader();
            digitFont.releaseLoader();
            png.unload();
        }
        return true;
    }

    void finishDeferredPrewarm() {
        if (!hasDeferredPrewarm) return;
        hasDeferredPrewarm = false;
        for (size_t i = 0; i < deferredImgs.size(); ++i) {
            const DeferredImg &di = deferredImgs[i];
            if (di.widgetIdx < 0 || di.widgetIdx >= static_cast<int>(widgets.size())) continue;
            WidgetSpec &ws = widgets[di.widgetIdx];
            if (ws.type == WT_Image && !(ws.redlineBind && hasRedlineOverride)) {
                ws.imgPtr = loadCachedPng(di.fullPath);
            } else if (png.load(di.fullPath, ws.img) && ws.img.w > 0 && ws.img.h > 0) {
                const int iw = ws.img.w, ih = ws.img.h;
                const size_t n = static_cast<size_t>(iw) * static_cast<size_t>(ih);
                size_t opaqueCnt = 0;
                for (size_t k = 0; k < n; ++k) if ((ws.img.argb[k] >> 24) > 0u) ++opaqueCnt;
                if (opaqueCnt > 0 && opaqueCnt * 100u < n * 30u && iw <= 65535 && ih <= 65535) {
                    ws.sparsePx.reserve(opaqueCnt);
                    for (int py = 0; py < ih; ++py) {
                        const uint32_t *row = ws.img.argb.data() + static_cast<size_t>(py) * iw;
                        for (int px = 0; px < iw; ++px) {
                            if ((row[px] >> 24) > 0u) {
                                ws.sparsePx.push_back({ static_cast<uint16_t>(px), static_cast<uint16_t>(py), row[px] });
                            }
                        }
                    }
                    ws.sparseW = iw;
                    ws.sparseH = ih;
                    std::vector<uint32_t>().swap(ws.img.argb);
                    ws.img.w = 0;
                    ws.img.h = 0;
                }
            }
        }
        deferredImgs.clear();
        if (digitFont.wasLoaded()) {
            digitFont.prewarm(deferredDigitSizeCps);
        } else {
            for (auto it = deferredDigitSizeCps.begin(); it != deferredDigitSizeCps.end(); ++it) {
                deferredSizeCps[it->first].insert(it->second.begin(), it->second.end());
            }
        }
        font.prewarm(deferredSizeCps);
        deferredSizeCps.clear();
        deferredDigitSizeCps.clear();
        imgCache.clear(); // pointers into std::deque imgPool remain valid permanently
        font.releaseLoader();
        digitFont.releaseLoader();
        png.unload();
    }

    void bakeStaticBg(const std::string &dir) {
        ScopedClip fullClip(0, 0, kCanvasW, canvasH);
        std::vector<uint32_t> bgBuf(static_cast<size_t>(kCanvasW) * static_cast<size_t>(canvasH),
                                    0xFF000000u | (bgColor & 0x00FFFFFFu));
        if (!bgImageRel.empty() && bgImageRel.find("..") == std::string::npos) {
            ImageBuf bgImg;
            if (png.load(dir + "/" + bgImageRel, bgImg)) {
                blitImageScaled(bgBuf.data(), canvasH, bgImg, 0, 0, kCanvasW, canvasH, 255);
            }
        }
        // v0.11.12: Match baked power-track redzone/teal tint inside home_bg.png to custom power_redline_kw
        if (hasRedlineOverride && std::fabs(redlineKw - 12.0f) > 0.1f &&
            chgRibbonIdx >= 0 && chgRibbonIdx < static_cast<int>(widgets.size()) &&
            !widgets[chgRibbonIdx].ribbonMask.empty()) {
            const WidgetSpec &rb = widgets[chgRibbonIdx];
            int dw, dh, zeroX, critX, fillX, peakPosX, peakNegX;
            uint32_t posMainCol;
            bool isPos;
            computeRibbonMetrics(rb, rb.zeroVal, dw, dh, zeroX, critX, fillX, peakPosX, peakNegX, posMainCol, isPos);
            const int oldCritX = rb.x + static_cast<int>(std::lround(dw * (0.1971f + (1.0f - 0.1971f) * (12.0f / 15.0f))));
            const bool exact1to1 = (rb.maskW == dw && rb.maskH == dh);
            const int x0 = std::max(0, zeroX), x1 = std::min(kCanvasW, rb.x + dw);
            const int y0 = std::max(0, rb.y), y1 = std::min(canvasH, rb.y + dh);
            for (int py = y0; py < y1; ++py) {
                const int sy = exact1to1 ? (py - rb.y) : (((py - rb.y) * rb.maskH) / dh);
                const uint8_t *mrow = rb.ribbonMask.data() + static_cast<size_t>(sy) * rb.maskW;
                uint32_t *drow = bgBuf.data() + static_cast<size_t>(py) * kCanvasW;
                for (int px = x0; px < x1; ++px) {
                    const int sx = exact1to1 ? (px - rb.x) : (((px - rb.x) * rb.maskW) / dw);
                    if (mrow[sx] < 128u) continue;
                    const bool wantRed = (redlineKw < 14.99f && px >= critX);
                    const bool wasRed  = (px >= oldCritX);
                    if (wantRed && !wasRed) drow[px] = 0xFF230E15u;
                    else if (!wantRed && wasRed) drow[px] = 0xFF09232Cu;
                }
            }
        }
        applyQuinticEdgeFade(bgBuf.data(), canvasH, topFadePx, botFadePx);

        for (size_t i = 0; i < cards.size(); ++i) {
            const CardSpec &c = cards[i];
            fillRoundRect(bgBuf.data(), canvasH, c.x, c.y, c.w, c.h, c.radius, c.color);
            if ((c.borderColor >> 24) > 0) {
                strokeRoundRect(bgBuf.data(), canvasH, c.x, c.y, c.w, c.h, c.radius, 1.0f, c.borderColor);
            }
        }
        baseBg565.resize(bgBuf.size());
        for (size_t i = 0; i < bgBuf.size(); ++i) baseBg565[i] = argbTo565(bgBuf[i]);
        bgBuf565 = baseBg565;
        fbBuf.swap(bgBuf);
        bakedTabBit = 0;
        bakedGroupBit = 0;
        ctxActive.clear();
    }

    static bool boxIntersects(const DirtyBox &a, const DirtyBox &b) {
        return a.w > 0 && a.h > 0 && b.w > 0 && b.h > 0 &&
               a.x < (b.x + b.w) && (a.x + a.w) > b.x &&
               a.y < (b.y + b.h) && (a.y + a.h) > b.y;
    }

    static DirtyBox unionBox(const DirtyBox &a, const DirtyBox &b) {
        if (a.w <= 0 || a.h <= 0) return b;
        if (b.w <= 0 || b.h <= 0) return a;
        const int x0 = std::min(a.x, b.x);
        const int y0 = std::min(a.y, b.y);
        const int x1 = std::max(a.x + a.w, b.x + b.w);
        const int y1 = std::max(a.y + a.h, b.y + b.h);
        return { x0, y0, x1 - x0, y1 - y0 };
    }

    void bakeContextBg(uint8_t tabBit, uint8_t groupBit, bool langEn, bool &partialOut, DirtyBox &dirtyBoxOut) {
        partialOut = false;
        dirtyBoxOut = { 0, 0, kCanvasW, canvasH };
        if (bakedTabBit == tabBit && bakedGroupBit == groupBit && ctxBaked.size() == widgets.size()) {
            return;
        }
        const bool canPartial = (bakedTabBit != 0 && ctxActive.size() == widgets.size() &&
                                 bgBuf565.size() == baseBg565.size() && !bgBuf565.empty());
        const size_t nw = widgets.size();
        std::vector<DirtyBox> boxes(nw, DirtyBox{0, 0, 0, 0});
        std::vector<uint8_t> active(nw, 0);
        DirtyBox sw{0, 0, 0, 0};
        for (size_t i = 0; i < nw; ++i) {
            if (isWidgetActive(widgets[i], tabBit, groupBit)) {
                active[i] = 1;
                boxes[i] = widgetBBox(widgets[i], canvasH);
            }
            if (canPartial && active[i] != ctxActive[i]) {
                DirtyBox b = (active[i] ? boxes[i] : widgetBBox(widgets[i], canvasH));
                sw = unionBox(sw, b);
            }
        }
        if (canPartial && sw.w > 0 && sw.h > 0) {
            sw.x = std::max(0, sw.x - 2);
            sw.y = std::max(0, sw.y - 2);
            sw.w = std::min(kCanvasW - sw.x, sw.w + 4);
            sw.h = std::min(canvasH - sw.y, sw.h + 4);
            const size_t swArea = static_cast<size_t>(sw.w) * static_cast<size_t>(sw.h);
            const size_t fullArea = static_cast<size_t>(kCanvasW) * static_cast<size_t>(canvasH);
            if (swArea < (fullArea * 3u) / 4u) {
                partialOut = true;
                dirtyBoxOut = sw;
            }
        }

        bakedTabBit = tabBit;
        bakedGroupBit = groupBit;
        ctxActive = active;

        const DirtyBox clipB = partialOut ? dirtyBoxOut : DirtyBox{ 0, 0, kCanvasW, canvasH };
        ScopedClip bakeClip(clipB.x, clipB.y, clipB.x + clipB.w, clipB.y + clipB.h);

        const size_t nPix = static_cast<size_t>(kCanvasW) * static_cast<size_t>(canvasH);
        // Zero-alloc fast path: reuse extFb (inactive backSlot) strictly inside clipB;
        // stepFrame always restores bgBuf565 over clipB right afterwards!
        std::vector<uint32_t> bgOwned;
        uint32_t *bgPtr = nullptr;
        if (partialOut && extFb) {
            bgPtr = extFb;
        } else {
            bgOwned.assign(nPix, 0u);
            bgPtr = bgOwned.data();
        }
        for (int y = clipB.y; y < clipB.y + clipB.h; ++y) {
            const size_t row = static_cast<size_t>(y) * kCanvasW;
            for (int x = clipB.x; x < clipB.x + clipB.w; ++x) {
                bgPtr[row + x] = rgb565ToArgb(baseBg565[row + x]);
            }
        }

        ctxBaked.assign(nw, 0);
        ctxHasOverlap.assign(nw, 0);
        for (size_t i = 0; i < nw; ++i) {
            widgets[i].staticBaked = false;
            widgets[i].backdropBaked = false;
        }

        // Pass A: bake static cards, static labels/images (with no earlier dynamic widget
        // underneath them), and static widget backdrops into bgBuf565 (clipped to clipB).
        for (size_t i = 0; i < nw; ++i) {
            if (!active[i]) continue;
            WidgetSpec &w = widgets[i];
            bool underDynamic = false;
            for (size_t j = 0; j < i; ++j) {
                if (!active[j] || ctxBaked[j]) continue;
                if (boxIntersects(boxes[j], boxes[i])) {
                    underDynamic = true;
                    break;
                }
            }
            const bool isStaticKind =
                (w.type == WT_Card) ||
                (w.type == WT_Image && w.bind.empty()) ||
                (w.type == WT_Text && w.bind.empty() && !w.label.empty());
            const bool inClip = !partialOut || boxIntersects(boxes[i], clipB);
            if (isStaticKind && !underDynamic) {
                if (inClip) {
                    if (w.type == WT_Card) {
                        fillRoundRect(bgPtr, canvasH, w.x, w.y, w.w, w.h, w.radius, w.color);
                        if ((w.borderColor >> 24) > 0) {
                            strokeRoundRect(bgPtr, canvasH, w.x, w.y, w.w, w.h, w.radius, 1.0f, w.borderColor);
                        }
                    } else if (w.type == WT_Image) {
                        const ImageBuf *ip = w.getImg();
                        if (!w.sparsePx.empty()) {
                            blitSparsePx(bgPtr, canvasH, w.sparsePx, w.sparseW, w.sparseH,
                                         w.x, w.y, w.w, w.h, w.color, w.tint);
                        } else if (ip && ip->w > 0) {
                            if (w.tint) blitTintedAlphaScaled(bgPtr, canvasH, *ip, w.x, w.y, w.w, w.h, w.color);
                            else blitImageScaled(bgPtr, canvasH, *ip, w.x, w.y, w.w, w.h,
                                                 static_cast<uint8_t>((w.color >> 24) & 0xFFu));
                        } else fillRoundRect(bgPtr, canvasH, w.x, w.y, w.w, w.h, w.radius, w.color);
                    } else {
                        pickFont(w).drawText(bgPtr, canvasH, pickText(w.label, w.labelEn, langEn), w.x, w.y, w.w, w.h, w.fontSize, w.align, w.color);
                    }
                }
                ctxBaked[i] = 1;
                w.staticBaked = true;
            } else if (!underDynamic) {
                if (w.type == WT_Arc) {
                    if (inClip) {
                        if (w.arcAngleLut.empty()) {
                            prebakeArcLut(w, bgPtr, canvasH);
                        } else {
                            const DirtyBox b = boxes[i];
                            const uint32_t bgA = (w.bgColor >> 24) & 0xFFu;
                            for (int ry = 0; ry < b.h; ++ry) {
                                const size_t base = static_cast<size_t>(ry) * b.w;
                                for (int rx = 0; rx < b.w; ++rx) {
                                    const uint8_t aa = w.arcAlphaLut[base + rx];
                                    if (aa) putPix(bgPtr, canvasH, b.x + rx, b.y + ry, w.bgColor,
                                                   static_cast<uint8_t>((static_cast<uint32_t>(aa) * bgA) / 255u));
                                }
                            }
                        }
                    }
                    w.backdropBaked = true;
                } else if (w.type == WT_GBall && !isBarStyle(w.style)) {
                    if (inClip) {
                        const float r = static_cast<float>(w.rOuter);
                        drawCircleAA(bgPtr, canvasH, static_cast<float>(w.cx), static_cast<float>(w.cy), r, true, 1.0f, 0xFF161616u);
                        drawCircleAA(bgPtr, canvasH, static_cast<float>(w.cx), static_cast<float>(w.cy), r, false, 1.5f, 0xFF3A3A3Au);
                        drawCircleAA(bgPtr, canvasH, static_cast<float>(w.cx), static_cast<float>(w.cy), r * 0.5f, false, 1.0f, 0xFF2C2C2Cu);
                        drawLineAA(bgPtr, canvasH, w.cx - r, static_cast<float>(w.cy), w.cx + r, static_cast<float>(w.cy), 1.0f, 0xFF282828u);
                        drawLineAA(bgPtr, canvasH, static_cast<float>(w.cx), w.cy - r, static_cast<float>(w.cx), w.cy + r, 1.0f, 0xFF282828u);
                    }
                    w.backdropBaked = true;
                } else if (w.type == WT_LeanGauge && !isBarStyle(w.style)) {
                    if (inClip) {
                        const float cx = w.x + w.w * 0.5f;
                        const float cy = w.y + w.h * 0.72f;
                        const float rad = std::min(w.w * 0.42f, w.h * 0.58f);
                        for (int deg = -60; deg <= 60; deg += 15) {
                            const float a = (-90.0f + deg) * (kPi / 180.0f);
                            const float r0 = (deg == 0 || std::abs(deg) == 45) ? (rad - 12.0f) : (rad - 7.0f);
                            const uint32_t tc = (std::abs(deg) >= 45) ? 0xFF663355u : ((deg == 0) ? 0xFF888888u : 0xFF444444u);
                            drawLineAA(bgPtr, canvasH, cx + std::cos(a) * r0, cy + std::sin(a) * r0,
                                       cx + std::cos(a) * rad, cy + std::sin(a) * rad, (deg == 0) ? 2.0f : 1.5f, tc);
                        }
                    }
                    w.backdropBaked = true;
                } else if (w.type == WT_Sparkline) {
                    if (inClip) {
                        fillRoundRect(bgPtr, canvasH, w.x, w.y, w.w, w.h, 10, w.bgColor);
                        const int midY = w.y + w.h / 2;
                        drawLineAA(bgPtr, canvasH, static_cast<float>(w.x + 6), static_cast<float>(midY),
                                   static_cast<float>(w.x + w.w - 6), static_cast<float>(midY), 1.0f, 0xFF333333u);
                    }
                    w.backdropBaked = true;
                }
            }
        }

        bgBuf565.resize(nPix);
        for (int y = clipB.y; y < clipB.y + clipB.h; ++y) {
            const size_t row = static_cast<size_t>(y) * kCanvasW;
            for (int x = clipB.x; x < clipB.x + clipB.w; ++x) {
                bgBuf565[row + x] = argbTo565(bgPtr[row + x]);
            }
        }

        // Pass B: flag dynamic widgets whose bbox overlaps any other dynamic widget.
        for (size_t i = 0; i < nw; ++i) {
            if (!active[i] || ctxBaked[i]) continue;
            for (size_t j = i + 1; j < nw; ++j) {
                if (!active[j] || ctxBaked[j]) continue;
                if (boxIntersects(boxes[i], boxes[j])) {
                    ctxHasOverlap[i] = 1;
                    ctxHasOverlap[j] = 1;
                }
            }
        }
    }

    void renderChargingTabOverlay(const hk_telem::Snapshot &snap, uint8_t tabBit) {
        if (tabBit != TB_HOME) {
            // Render active non-Home function tab card & widgets over the charging canvas!
            for (size_t wi = 0; wi < widgets.size(); ++wi) {
                WidgetSpec &w = widgets[wi];
                if (!w.visible || w.type == WT_TabRail) continue;
                if (w.tabMask == TB_ALL || (w.tabMask & TB_HOME) != 0u) continue;
                if ((w.tabMask & tabBit) == 0u) continue;
                bool dummy = false;
                DirtyBox dbox{ 0, 0, 0, 0 };
                // Render static cards/labels/images too because we're on the charging canvas.
                const bool savedBaked = w.staticBaked;
                w.staticBaked = false;
                renderWidget(w, snap, snap, true, false, false, false, dummy, dbox, 255u);
                w.staticBaked = savedBaked;
            }
        }
        // Always draw left WT_TabRail icons cleanly synced to the current tab
        for (size_t wi = 0; wi < widgets.size(); ++wi) {
            if (widgets[wi].type == WT_TabRail && widgets[wi].visible) {
                const int savedSlide = widgets[wi].railSlideMs;
                widgets[wi].railSlideMs = 0;
                bool dummy = false;
                DirtyBox dbox{ 0, 0, 0, 0 };
                renderWidget(widgets[wi], snap, snap, true, false, false, false, dummy, dbox, 255u);
                widgets[wi].railSlideMs = savedSlide;
            }
        }
    }

    static uint32_t scaleRgb(uint32_t col, float f) {
        const uint32_t a = (col >> 24) & 0xFFu;
        const uint32_t r = std::min(255u, static_cast<uint32_t>(std::lround(((col >> 16) & 0xFFu) * f)));
        const uint32_t g = std::min(255u, static_cast<uint32_t>(std::lround(((col >> 8) & 0xFFu) * f)));
        const uint32_t b = std::min(255u, static_cast<uint32_t>(std::lround((col & 0xFFu) * f)));
        return (a << 24) | (r << 16) | (g << 8) | b;
    }

    void drawVboxAeroChargePulseDot(uint32_t *fb, bool isFull, float pulse, uint32_t ac1, uint32_t ac2,
                                    const std::string &statusStr) {
        drawAeroGlassPill(fb, canvasH, 368, 66, 348, 48, 8,
                          isFull ? 0xFF42AE62u : 0xFF3E98DEu,
                          isFull ? 0xFF288244u : 0xFF2272B4u,
                          isFull ? 0xFF18602Eu : 0xFF144E82u,
                          isFull ? 0xFF104220u : 0xFF0C345Au,
                          isFull ? 0xFF9AE8B0u : 0xFF9AD4FAu,
                          isFull ? 0xFF1E5C32u : 0xFF184C78u, 255u);
        const uint32_t dc = isFull ? ac2 : ac1;
        drawCircleAA(fb, canvasH, 393.0f, 90.0f, 11.0f, true, 1.0f, scaleAlpha(dc, static_cast<uint8_t>(45 + pulse * 85)));
        drawCircleAA(fb, canvasH, 393.0f, 90.0f, 6.2f, true, 1.0f, scaleAlpha(isFull ? 0xFF7BFFAAu : 0xFF8BE2FFu, static_cast<uint8_t>(185 + pulse * 70)));
        drawCircleAA(fb, canvasH, 391.0f, 88.0f, 2.2f, true, 1.0f, 0xFFFFFFFFu);
        font.drawText(fb, canvasH, statusStr.c_str(), 416, 66, 212, 48, 20, 0, 0xFFFFFFFFu);
        FontAtlas &bigF = digitFont.wasLoaded() ? digitFont : font;
        bigF.drawText(fb, canvasH, isFull ? "FULL" : "SOC", 632, 66, 70, 48, 13, 2, 0xFFDCEEFFu);
    }

    void drawVboxAeroChargeBoltHero(uint32_t *fb, bool isFull, float pulse, uint32_t ac1, uint32_t ac2) {
        // Redraw interior glow + bolt cleanly inside left hero card (x=140..288, y=142..262)
        drawAeroGlassPill(fb, canvasH, 146, 146, 136, 118, 18,
                          isFull ? 0xFF287C44u : 0xFF246EA8u,
                          isFull ? 0xFF18562Eu : 0xFF144B7Bu,
                          isFull ? 0xFF0E381Du : 0xFF0B3054u,
                          isFull ? 0xFF0A2815u : 0xFF08223Eu,
                          isFull ? 0xFF56A872u : 0xFF4B96CEu,
                          isFull ? 0xFF164A2Au : 0xFF12406Eu, 255u);
        const uint32_t ringCol = isFull ? ac2 : 0xFF68C8FFu;
        drawCircleAA(fb, canvasH, 214.0f, 205.0f, 44.0f, false, 2.0f, scaleAlpha(ringCol, static_cast<uint8_t>(70 + pulse * 105)));
        drawCircleAA(fb, canvasH, 214.0f, 205.0f, 34.0f, false, 3.5f, scaleAlpha(isFull ? 0xFF70F0A4u : 0xFF8BE2FFu, static_cast<uint8_t>(120 + pulse * 115)));
        // Crisp bold white lightning bolt icon
        const uint32_t bCol = 0xFFF4FBFFu;
        drawLineAA(fb, canvasH, 220.0f, 179.0f, 201.0f, 207.0f, 6.0f, bCol);
        drawLineAA(fb, canvasH, 201.0f, 207.0f, 216.0f, 207.0f, 5.5f, bCol);
        drawLineAA(fb, canvasH, 216.0f, 207.0f, 206.0f, 231.0f, 6.0f, bCol);
        drawLineAA(fb, canvasH, 206.0f, 231.0f, 227.0f, 201.0f, 5.5f, bCol);
        drawLineAA(fb, canvasH, 227.0f, 201.0f, 212.0f, 201.0f, 5.0f, bCol);
        drawLineAA(fb, canvasH, 212.0f, 201.0f, 220.0f, 179.0f, 4.5f, bCol);
    }

    void drawVboxAeroChargeBar(uint32_t *fb, float soc, bool isFull, float phase, float pulse) {
        // Beveled dark smoked-glass trough at (368, 304, 642, 52)
        drawAeroGlassPill(fb, canvasH, 368, 304, 642, 52, 10,
                          0xFF222830u, 0xFF14181Eu, 0xFF0A0C10u, 0xFF050709u,
                          0xFF8C98A6u, 0xFF343C46u, 255u);
        const int bx = 380, by = 313, bw = 618, bh = 34;
        const int segs = 20, gap = 5;
        const int sw = (bw - gap * (segs - 1)) / segs; // 26 px
        const int totalW = segs * sw + (segs - 1) * gap;
        const int ox = bx + (bw - totalW) / 2;
        const int lit = static_cast<int>(std::lround((soc / 100.0f) * segs));
        const int cometPos = static_cast<int>(phase * static_cast<float>(segs + 3)) - 1;
        for (int i = 0; i < segs; ++i) {
            const int sx = ox + i * (sw + gap);
            if (i < lit) {
                const float frac = static_cast<float>(i) / static_cast<float>(segs - 1);
                // Smooth Aero emerald -> aqua -> sapphire gradient (emerald-rich when full)
                const uint32_t baseMid = isFull
                    ? blendPixel(0xFF1FA64Eu, 0xFF4BE48Au, static_cast<uint8_t>(frac * 180.0f))
                    : blendPixel(0xFF1A7AD0u, 0xFF28C87Au, static_cast<uint8_t>(frac * 255.0f));
                uint32_t cTop = blendPixel(baseMid, 0xFFFFFFFFu, 118u);
                uint32_t cHi  = blendPixel(baseMid, 0xFFFFFFFFu, 52u);
                uint32_t cLo  = scaleRgb(baseMid, 0.78f);
                uint32_t cBot = scaleRgb(baseMid, 0.52f);
                uint32_t rTop = blendPixel(baseMid, 0xFFFFFFFFu, 168u);
                uint32_t rBot = scaleRgb(baseMid, 0.44f);
                if (!isFull) {
                    const int d = std::abs(i - cometPos);
                    if (d <= 1) {
                        const uint8_t boost = (d == 0) ? 148u : 64u;
                        cTop = blendPixel(cTop, 0xFFFFFFFFu, boost);
                        cHi  = blendPixel(cHi,  0xFFFFFFFFu, boost);
                        cLo  = blendPixel(cLo,  0xFFE6FAFFu, static_cast<uint8_t>(boost / 2));
                        rTop = 0xFFFFFFFFu;
                    }
                }
                drawAeroGlassPill(fb, canvasH, sx, by, sw, bh, 5, cTop, cHi, cLo, cBot, rTop, rBot, 255u);
            } else if (!isFull && i == lit) {
                const uint8_t pa = static_cast<uint8_t>(55 + pulse * 105);
                drawAeroGlassPill(fb, canvasH, sx, by, sw, bh, 5,
                                  0xFF405468u, 0xFF263442u, 0xFF161E28u, 0xFF0E141Cu,
                                  0xFF607890u, 0xFF28323Eu, 255u);
                drawAeroGlassPill(fb, canvasH, sx, by, sw, bh, 5,
                                  0xFF7CD4FFu, 0xFF3EA4E6u, 0xFF1A6CA8u, 0xFF104878u,
                                  0xFFB6E8FFu, 0xFF1E6CA8u, pa);
            } else {
                drawAeroGlassPill(fb, canvasH, sx, by, sw, bh, 5,
                                  0xFF2E343Cu, 0xFF1E2228u, 0xFF12151Au, 0xFF0A0C10u,
                                  0xFF4A525Cu, 0xFF1C2026u, 255u);
            }
        }
    }

    void renderChargingFrame(uint32_t *fb, const hk_telem::Snapshot &snap, uint64_t nowMs,
                             bool fullChg = true, std::vector<DirtyBox> *dirtyOut = nullptr) {
        ScopedClip fullClip(0, 0, kCanvasW, canvasH);
        const size_t nPix = static_cast<size_t>(kCanvasW) * static_cast<size_t>(canvasH);
        const bool isEn = (snap.home_lang_en != 0u);
        const uint8_t chgTabBit = tabNameToBit(hk_telem::homeTabName(snap.home_toolbar_state ? snap.home_toolbar_state : 12u));
        const bool showTabCard = (chgTabBit != TB_HOME);
        const float soc = std::max(0.0f, std::min(100.0f, snap.soc_pct));
        const bool isFull = (soc >= 99.5f);
        const float chgKw = (snap.charge_power_w >= 10.0f) ? (snap.charge_power_w * 0.001f) : std::fabs(snap.power_kw);
        const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(nowMs % 2400ULL) * (2.0f * kPi / 2400.0f));
        const float phase = static_cast<float>(nowMs % 2000ULL) / 2000.0f;
        const uint32_t ac1 = isFull ? chargingAccent2 : chargingAccent;
        const uint32_t ac2 = chargingAccent2;
        const uint16_t ac1_565 = argbTo565(ac1);
        const uint16_t ac2_565 = argbTo565(ac2);

        const std::string statusStr = isFull
            ? (isEn ? "FULL" : "\xE5\xB7\xB2\xE5\x85\x85\xE6\xBB\xA1")
            : (chargingTitle.empty()
                ? (isEn ? "CHARGING" : "\xE6\xAD\xA3\xE5\x9C\xA8\xE5\x85\x85\xE7\x94\xB5")
                : pickText(chargingTitle, chargingTitleEn, isEn));

        char socBuf[16], pwrBuf[32], voltBuf[32], currBuf[32], etaBuf[32], rngBuf[32], tempBuf[32];
        std::snprintf(socBuf, sizeof(socBuf), "%.0f", static_cast<double>(soc));
        if (chgKw >= 0.01f) std::snprintf(pwrBuf, sizeof(pwrBuf), "%.2f kW", static_cast<double>(chgKw));
        else std::snprintf(pwrBuf, sizeof(pwrBuf), "-- kW");
        if (snap.pack_voltage_v > 1.0f) std::snprintf(voltBuf, sizeof(voltBuf), "%.1f V", static_cast<double>(snap.pack_voltage_v));
        else std::snprintf(voltBuf, sizeof(voltBuf), "-- V");
        if (std::fabs(snap.pack_current_a) >= 0.05f) std::snprintf(currBuf, sizeof(currBuf), "%.1f A", static_cast<double>(std::fabs(snap.pack_current_a)));
        else std::snprintf(currBuf, sizeof(currBuf), "-- A");
        const bool hasEta = (snap.has_charge_remain != 0u && snap.charge_remain_min > 0u);
        if (hasEta) {
            const unsigned h = snap.charge_remain_min / 60u;
            const unsigned m = snap.charge_remain_min % 60u;
            if (h > 0u) std::snprintf(etaBuf, sizeof(etaBuf), "%uh %02um", h, m);
            else std::snprintf(etaBuf, sizeof(etaBuf), "%um", m);
        } else {
            std::snprintf(etaBuf, sizeof(etaBuf), "--");
        }
        if (snap.est_range_km > 0.0f) std::snprintf(rngBuf, sizeof(rngBuf), "%.0f km", static_cast<double>(snap.est_range_km));
        else std::snprintf(rngBuf, sizeof(rngBuf), "-- km");
        const bool hasTemp = (snap.valid_mask & hk_telem::HAS_PACK_TEMP) != 0u;
        if (hasTemp) std::snprintf(tempBuf, sizeof(tempBuf), "%.0f\xC2\xB0""C", static_cast<double>(snap.pack_temp_c));
        else std::snprintf(tempBuf, sizeof(tempBuf), "--\xC2\xB0""C");

        FontAtlas &bigF = digitFont.wasLoaded() ? digitFont : font;
        const bool useCfmotoTach = (chargingStyle == "cfmoto_tach" ||
                                    (chargingStyle == "cyan_tech" && chgRibbonIdx >= 0));

        if (useCfmotoTach && chgRibbonIdx >= 0 && chgRibbonIdx < static_cast<int>(widgets.size()) &&
            widgets[chgRibbonIdx].maskW > 0 && baseBg565.size() == nPix) {
            // CFMOTO 8AJ1/6HVA style: pure-black diagonal-hatch background + curved tach ribbon as 0..100% SOC bar
            for (size_t i = 0; i < nPix; ++i) fb[i] = rgb565ToArgb(baseBg565[i]);

            const WidgetSpec &rb = widgets[chgRibbonIdx];
            const int dw = rb.w > 0 ? rb.w : rb.maskW;
            const int dh = rb.h > 0 ? rb.h : rb.maskH;
            const int minX = (chgRibbonMaxX > chgRibbonMinX) ? chgRibbonMinX : rb.x;
            const int maxX = (chgRibbonMaxX > chgRibbonMinX) ? chgRibbonMaxX : (rb.x + dw - 1);
            const int spanX = std::max(1, maxX - minX);
            const int fillX = minX + static_cast<int>(std::lround((soc / 100.0f) * static_cast<float>(spanX)));
            const int fillLen = std::max(1, fillX - minX);
            const int cometCenter = minX + static_cast<int>(phase * static_cast<float>(fillLen));
            const int x0 = std::max(0, rb.x), y0 = std::max(0, rb.y);
            const int x1 = std::min(kCanvasW, rb.x + dw), y1 = std::min(canvasH, rb.y + dh);
            for (int py = y0; py < y1; ++py) {
                const int sy = ((py - rb.y) * rb.maskH) / dh;
                const uint8_t *srow = rb.ribbonMask.data() + static_cast<size_t>(sy) * rb.maskW;
                const uint8_t *sUp = (sy > 0) ? (rb.ribbonMask.data() + static_cast<size_t>(sy - 1) * rb.maskW) : nullptr;
                const uint8_t *sDn = (sy + 1 < rb.maskH) ? (rb.ribbonMask.data() + static_cast<size_t>(sy + 1) * rb.maskW) : nullptr;
                uint32_t *drow = fb + static_cast<size_t>(py) * kCanvasW;
                for (int px = x0; px < x1; ++px) {
                    const int sx = ((px - rb.x) * rb.maskW) / dw;
                    const uint8_t ma = srow[sx];
                    if (!ma) continue;
                    const bool isEdge = (!sUp || sUp[sx] < 20u || !sDn || sDn[sx] < 20u);
                    const bool filled = (px <= fillX);
                    uint32_t tint = 0xFF132630u;
                    uint8_t effA = ma;
                    if (filled) {
                        const float gT = std::max(0.0f, std::min(1.0f, static_cast<float>(px - minX) / static_cast<float>(spanX)));
                        tint = blendRgb565(ac1_565, ac2_565, static_cast<uint8_t>(gT * 255.0f));
                        if (!isFull) {
                            const int dist = std::abs(px - cometCenter);
                            if (dist < 44) {
                                const uint8_t ga = static_cast<uint8_t>(((44 - dist) * 145) / 44);
                                tint = blendPixel(tint, 0xFFFFFFFFu, ga);
                            }
                        }
                        if (isEdge) tint = blendPixel(tint, 0xFFFFFFFFu, 110u);
                    } else if (isEdge) {
                        tint = 0xFF3E6574u;
                    }
                    // Subtle 20% tick divider notches
                    for (int pct = 20; pct <= 80; pct += 20) {
                        const int tx = minX + (spanX * pct) / 100;
                        if (std::abs(px - tx) <= 1) {
                            tint = 0xFF060C10u;
                            effA = ma;
                            break;
                        }
                    }
                    drow[px] = blendPixel(drow[px], tint, effA);
                }
            }

            // Clean 0..100% SOC scale labels matching the exact 8AJ1 curved tach contour
            static const struct { const char *t; int x, y, w, h, align; uint32_t col; } kSocTicks[6] = {
                { "0",   76, 304, 32, 22, 0, 0xFF9CBBC6u },
                { "20", 242,  66, 44, 24, 1, 0xFFC6DCE4u },
                { "40", 432,  66, 44, 24, 1, 0xFFC6DCE4u },
                { "60", 621,  66, 44, 24, 1, 0xFFC6DCE4u },
                { "80", 811,  66, 44, 24, 1, 0xFF90E8D4u },
                { "100",960,  66, 56, 24, 2, 0xFF00E5A0u }
            };
            for (int i = 0; i < 6; ++i) {
                bigF.drawText(fb, canvasH, kSocTicks[i].t, kSocTicks[i].x, kSocTicks[i].y,
                              kSocTicks[i].w, kSocTicks[i].h, 18, kSocTicks[i].align, kSocTicks[i].col);
            }
            bigF.drawText(fb, canvasH, "SOC %", 916, 154, 100, 22, 14, 2, 0xFF9CBBC6u);

            // Left-center status badge & secondary bar (hidden when a non-Home function tab card occupies that slot)
            if (!showTabCard) {
                fillRoundRect(fb, canvasH, 146, 266, 250, 44, 22, 0xFF0A141Au);
                strokeRoundRect(fb, canvasH, 146, 266, 250, 44, 22, 1.5f, scaleAlpha(ac1, static_cast<uint8_t>(145 + pulse * 95)));
                drawCircleAA(fb, canvasH, 174.0f, 288.0f, 6.0f, true, 1.0f, scaleAlpha(isFull ? ac2 : ac1, static_cast<uint8_t>(155 + pulse * 100)));
                font.drawText(fb, canvasH, statusStr.c_str(), 188, 266, 194, 44, 20, 1, isFull ? ac2 : ac1);

                fillRoundRect(fb, canvasH, 146, 326, 250, 6, 3, 0xFF132229u);
                const int sfw = std::max(8, static_cast<int>(std::lround((soc / 100.0f) * 250.0f)));
                fillRoundRect(fb, canvasH, 146, 326, sfw, 6, 3, ac1);
                if (!isFull) {
                    const int gx = 146 + static_cast<int>(phase * static_cast<float>(std::max(1, sfw - 56)));
                    fillRoundRect(fb, canvasH, gx, 326, std::min(56, 146 + sfw - gx), 6, 3, scaleAlpha(ac2, 235));
                }
                char rngLine[48];
                std::snprintf(rngLine, sizeof(rngLine), "%s  %s", isEn ? "RANGE" : "\xE9\xA2\x84\xE8\xAE\xA1\xE7\xBB\xAD\xE8\x88\xAA", rngBuf);
                font.drawText(fb, canvasH, rngLine, 146, 344, 250, 26, 16, 1, 0xFF9CBBC6u);
            }

            // Right hero slanted SOC% (same heroic geometry as speed_num!)
            bigF.drawText(fb, canvasH, socBuf, 468, 186, 412, 166, 156, 2, isFull ? ac2 : 0xFFFFFFFFu);
            bigF.drawText(fb, canvasH, "%", 888, 286, 56, 56, 42, 0, ac1);
            bigF.drawText(fb, canvasH, isFull ? "FULL" : "SOC", 818, 354, 100, 28, 18, 2, 0xFFB8D0DAu);

            // Bottom frosted shelf (full 4-col when Home; crisp 2x2 right panel when a tab card is open!)
            if (!showTabCard) {
                if (chgShelfIdx >= 0 && chgShelfIdx < static_cast<int>(widgets.size()) &&
                    (!widgets[chgShelfIdx].sparsePx.empty() || widgets[chgShelfIdx].img.w > 0)) {
                    const WidgetSpec &sh = widgets[chgShelfIdx];
                    if (!sh.sparsePx.empty()) {
                        blitSparsePx(fb, canvasH, sh.sparsePx, sh.sparseW, sh.sparseH, sh.x, sh.y, sh.w, sh.h, 0xFFFFFFFFu, false);
                    } else {
                        blitImageScaled(fb, canvasH, sh.img, sh.x, sh.y, sh.w, sh.h, 255);
                    }
                } else {
                    fillRoundRect(fb, canvasH, 74, 424, 946, 100, 14, 0xE60B1E26u);
                    strokeRoundRect(fb, canvasH, 74, 424, 946, 100, 14, 1.0f, 0xFF265260u);
                }
                static const int kColX[4] = { 86, 322, 559, 796 };
                const char *cLbls[4] = {
                    isEn ? "POWER"     : "\xE5\x85\x85\xE7\x94\xB5\xE5\x8A\x9F\xE7\x8E\x87",
                    isEn ? "CURRENT"   : "\xE5\x85\x85\xE7\x94\xB5\xE7\x94\xB5\xE6\xB5\x81",
                    isEn ? "VOLTAGE"   : "\xE7\x94\xB5\xE6\xB1\xA0\xE7\x94\xB5\xE5\x8E\x8B",
                    isEn ? "EST. TIME" : "\xE9\xA2\x84\xE8\xAE\xA1\xE8\x80\x97\xE6\x97\xB6"
                };
                const char *cVals[4] = { pwrBuf, currBuf, voltBuf, etaBuf };
                const uint32_t cCols[4] = { ac2, ac1, 0xFFFFFFFFu, hasEta ? 0xFFFFB020u : 0xFF7B8E98u };
                for (int c = 0; c < 4; ++c) {
                    font.drawText(fb, canvasH, cLbls[c], kColX[c], 438, 212, 20, 13, 1, 0xFF95B4C2u);
                    font.drawText(fb, canvasH, cVals[c], kColX[c], 462, 212, 40, 26, 1, cCols[c]);
                }
            } else {
                // Keep all 4 charging metrics legible right beside the open tab card (zero overlap!)
                fillRoundRect(fb, canvasH, 472, 412, 540, 104, 14, 0xE607141Bu);
                strokeRoundRect(fb, canvasH, 472, 412, 540, 104, 14, 1.0f, 0xFF265260u);
                fillRect(fb, canvasH, 742, 424, 1, 80, 0xFF1A3A46u);
                fillRect(fb, canvasH, 488, 464, 508, 1, 0xFF1A3A46u);
                const char *cLbls[4] = {
                    isEn ? "POWER"     : "\xE5\x8A\x9F\xE7\x8E\x87",
                    isEn ? "CURRENT"   : "\xE7\x94\xB5\xE6\xB5\x81",
                    isEn ? "VOLTAGE"   : "\xE7\x94\xB5\xE5\x8E\x8B",
                    isEn ? "EST. TIME" : "\xE8\x80\x97\xE6\x97\xB6"
                };
                const char *cVals[4] = { pwrBuf, currBuf, voltBuf, etaBuf };
                const uint32_t cCols[4] = { ac2, ac1, 0xFFFFFFFFu, hasEta ? 0xFFFFB020u : 0xFF7B8E98u };
                for (int c = 0; c < 4; ++c) {
                    const int gx = (c & 1) ? 756 : 490;
                    const int gy = (c >= 2) ? 470 : 422;
                    font.drawText(fb, canvasH, cLbls[c], gx, gy, 92, 34, 13, 0, 0xFF8AA8B6u);
                    font.drawText(fb, canvasH, cVals[c], gx + 94, gy, 146, 34, 20, 2, cCols[c]);
                }
            }
            // Keep left WT_TabRail icons AND active non-Home function tab card visible during charging
            renderChargingTabOverlay(snap, chgTabBit);
            return;
        }

        if (chargingStyle == "vbox_grid") {
            const int socQ  = static_cast<int>(std::lround(soc));
            const int pwrQ  = static_cast<int>(std::lround(chgKw * 100.0f));
            const int voltQ = static_cast<int>(std::lround(snap.pack_voltage_v * 10.0f));
            const int currQ = static_cast<int>(std::lround(std::fabs(snap.pack_current_a) * 10.0f));
            const int etaQ  = hasEta ? static_cast<int>(snap.charge_remain_min) : -1;
            const int rngQ  = static_cast<int>(std::lround(snap.est_range_km));
            const int tmpQ  = hasTemp ? static_cast<int>(std::lround(snap.pack_temp_c)) : -999;

            if (fullChg) {
                for (size_t i = 0; i < nPix; ++i) fb[i] = 0xFF000000u;
                // Subtle outer DDU-10 bezel frame inside strictly safe y=60..543 region
                strokeRoundRect(fb, canvasH, 64, 61, 954, 477, 8, 1.0f, 0xFF1E242Cu);

                // Left column header pill (strictly clears Cast QR y=114!)
                drawAeroGlassPill(fb, canvasH, 74, 66, 280, 44, 7,
                                  0xFF444C56u, 0xFF282E36u, 0xFF181C22u, 0xFF101216u,
                                  0xFF9EA8B4u, 0xFF3E4650u, 255u);
                font.drawText(fb, canvasH,
                              showTabCard ? (isEn ? "CHARGING · TAB" : "\xE5\x85\x85\xE7\x94\xB5\xE4\xB8\xAD \xC2\xB7 \xE5\x8A\x9F\xE8\x83\xBD\xE9\xA1\xB5")
                                          : (isEn ? "EV CHARGER · MODE" : "EV CHARGER \xC2\xB7 \xE5\x85\x85\xE7\x94\xB5\xE6\xA8\xA1\xE5\xBC\x8F"),
                              80, 66, 268, 44, 13, 1, 0xFFE6EEF6u);

                // Right top Aero status bar + pulse dot (x=368..716, y=66..114)
                drawVboxAeroChargePulseDot(fb, isFull, pulse, ac1, ac2, statusStr);

                // Right top Range pill (x=730..1010, y=66..114) — always visible on every tab!
                drawAeroGlassPill(fb, canvasH, 730, 66, 280, 48, 8,
                                  0xFF4C545Eu, 0xFF2A2F36u, 0xFF181B20u, 0xFF101216u,
                                  0xFFA8B4C0u, 0xFF3C444Eu, 255u);
                font.drawText(fb, canvasH, isEn ? "RANGE" : "\xE9\xA2\x84\xE8\xAE\xA1\xE7\xBB\xAD\xE8\x88\xAA", 746, 66, 108, 48, 13, 0, 0xFFD0DCE8u);
                bigF.drawText(fb, canvasH, rngBuf, 858, 66, 136, 48, 24, 2, 0xFFFFFFFFu);

                if (!showTabCard) {
                    // Upper left glossy Sapphire/Emerald Aero card with pulsing bolt hero
                    drawAeroGlassPill(fb, canvasH, 74, 128, 280, 190, 10,
                                      isFull ? 0xFF3CA45Eu : 0xFF3490D6u,
                                      isFull ? 0xFF22723Cu : 0xFF1A5E9Cu,
                                      isFull ? 0xFF144A26u : 0xFF103E6Cu,
                                      isFull ? 0xFF0C2E18u : 0xFF0A2848u,
                                      isFull ? 0xFF8BE2A8u : 0xFF8ED0FAu,
                                      isFull ? 0xFF184A2Au : 0xFF14446Cu, 255u);
                    font.drawText(fb, canvasH,
                                  isFull ? (isEn ? "CHARGE COMPLETE" : "\xE5\x85\x85\xE7\x94\xB5\xE5\xB7\xB2\xE5\xAE\x8C\xE6\x88\x90")
                                         : (isEn ? "ACTIVE CHARGE"   : "\xE6\xAD\xA3\xE5\x9C\xA8\xE5\x85\x85\xE5\x85\xA5\xE7\x94\xB5\xE9\x87\x8F"),
                                  86, 276, 256, 28, 15, 1, 0xFFEAF6FFu);

                    // Lower left recessed Bosch glass cell: Current Status & Est. Range
                    drawAeroGlassPill(fb, canvasH, 74, 334, 280, 192, 10,
                                      0xFF1C2026u, 0xFF0E1014u, 0xFF07080Bu, 0xFF040507u,
                                      0xFF8A94A0u, 0xFF3A424Cu, 255u);
                    drawAeroGlassPill(fb, canvasH, 76, 336, 276, 28, 7,
                                      0xFF565E68u, 0xFF30353Cu, 0xFF1C1F24u, 0xFF14161Au,
                                      0xFFADB6C2u, 0xFF282C32u, 255u);
                    font.drawText(fb, canvasH, isEn ? "EST. RANGE" : "\xE5\xBD\x93\xE5\x89\x8D\xE7\xBB\xAD\xE8\x88\xAA", 86, 336, 256, 28, 12, 1, 0xFFE4ECF4u);
                    bigF.drawText(fb, canvasH, rngBuf, 86, 376, 256, 62, 32, 1, 0xFFFFFFFFu);
                    fillRect(fb, canvasH, 94, 448, 240, 1, 0xFF2A323Cu);
                    font.drawText(fb, canvasH, isEn ? "BATT TEMP" : "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xB8\xA9\xE5\xBA\xA6", 94, 464, 120, 40, 14, 0, 0xFFAAB8C6u);
                    bigF.drawText(fb, canvasH, tempBuf, 214, 464, 120, 40, 24, 2, hasTemp ? 0xFF8EE0FFu : 0xFF7B8E98u);
                }

                // Giant brushed-white platinum SOC hero tile (matches DDU-10 center speed block!)
                strokeRoundRect(fb, canvasH, 366, 126, 352, 162, 12, 2.0f, isFull ? 0xFF4AD87Au : 0xFF4AA8F0u);
                drawAeroGlassPill(fb, canvasH, 368, 128, 348, 158, 10,
                                  0xFFFCFDFFu, 0xFFEDF2F8u, 0xFFE0E6EEu, 0xFFC2CAD4u,
                                  0xFFFFFFFFu, 0xFF8C98A6u, 255u);
                bigF.drawText(fb, canvasH, socBuf, 384, 142, 248, 126, 110, 2, 0xFF0A0C10u);
                bigF.drawText(fb, canvasH, "%", 638, 198, 58, 60, 42, 0, isFull ? 0xFF1A843Cu : 0xFF1464AAu);

                // Right 2x1 anodized Aero quick tiles: POWER & CURRENT
                drawAeroGlassPill(fb, canvasH, 730, 128, 280, 74, 8,
                                  0xFF48BC6Cu, 0xFF288C48u, 0xFF186832u, 0xFF104822u,
                                  0xFFA4EEB8u, 0xFF1F6636u, 255u);
                font.drawText(fb, canvasH, isEn ? "POWER" : "\xE5\x85\x85\xE7\x94\xB5\xE5\x8A\x9F\xE7\x8E\x87", 746, 134, 248, 20, 12, 1, 0xFFE6FFE8u);
                bigF.drawText(fb, canvasH, pwrBuf, 746, 156, 248, 38, 28, 1, 0xFFFFFFFFu);

                drawAeroGlassPill(fb, canvasH, 730, 212, 280, 74, 8,
                                  0xFF44A4ECu, 0xFF1E70B6u, 0xFF12508Cu, 0xFF0A3662u,
                                  0xFFA6DCFCu, 0xFF1A588Eu, 255u);
                font.drawText(fb, canvasH, isEn ? "CURRENT" : "\xE5\x85\x85\xE7\x94\xB5\xE7\x94\xB5\xE6\xB5\x81", 746, 218, 248, 20, 12, 1, 0xFFE6F4FFu);
                bigF.drawText(fb, canvasH, currBuf, 746, 240, 248, 38, 28, 1, 0xFFFFFFFFu);

                // Bottom 3-tile anodized glossy telemetry row (368..1010, y=374..526)
                // Tile 1: Smoked graphite recessed VOLTAGE
                drawAeroGlassPill(fb, canvasH, 368, 374, 204, 152, 10,
                                  0xFF1C2026u, 0xFF0E1014u, 0xFF07080Bu, 0xFF040507u,
                                  0xFF8A94A0u, 0xFF3A424Cu, 255u);
                drawAeroGlassPill(fb, canvasH, 370, 376, 200, 28, 7,
                                  0xFF565E68u, 0xFF30353Cu, 0xFF1C1F24u, 0xFF14161Au,
                                  0xFFADB6C2u, 0xFF282C32u, 255u);
                font.drawText(fb, canvasH, isEn ? "VOLTAGE" : "\xE7\x94\xB5\xE6\xB1\xA0\xE7\x94\xB5\xE5\x8E\x8B", 376, 376, 188, 28, 12, 1, 0xFFE4ECF4u);
                bigF.drawText(fb, canvasH, voltBuf, 376, 434, 188, 52, 32, 1, 0xFFFFFFFFu);

                // Tile 2: Brushed Gold EST. TIME
                drawAeroGlassPill(fb, canvasH, 587, 374, 204, 152, 10,
                                  0xFFF0D076u, 0xFFCFA248u, 0xFFB08230u, 0xFF805C1Eu,
                                  0xFFFFF2C4u, 0xFF846426u, 255u);
                font.drawText(fb, canvasH, isEn ? "EST. TIME" : "\xE9\xA2\x84\xE8\xAE\xA1\xE8\x80\x97\xE6\x97\xB6", 595, 382, 188, 24, 12, 1, 0xFF261E0Cu);
                bigF.drawText(fb, canvasH, etaBuf, 595, 434, 188, 52, 28, 1, 0xFF141008u);

                // Tile 3: Steel Blue BATT TEMP
                drawAeroGlassPill(fb, canvasH, 806, 374, 204, 152, 10,
                                  0xFF42A2EAu, 0xFF1E72B6u, 0xFF12528Cu, 0xFF0B3864u,
                                  0xFFA8DCFCu, 0xFF18568Au, 255u);
                font.drawText(fb, canvasH, isEn ? "BATT TEMP" : "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xB8\xA9\xE5\xBA\xA6", 814, 382, 188, 24, 12, 1, 0xFFE6F4FFu);
                bigF.drawText(fb, canvasH, tempBuf, 814, 434, 188, 52, 32, 1, 0xFFFFFFFFu);

                // Draw dynamic bolt hero, energy ribbon, and tab rail / active tab card
                if (!showTabCard) drawVboxAeroChargeBoltHero(fb, isFull, pulse, ac1, ac2);
                drawVboxAeroChargeBar(fb, soc, isFull, phase, pulse);
                renderChargingTabOverlay(snap, chgTabBit);
                if (dirtyOut) dirtyOut->push_back({ 0, 0, kCanvasW, canvasH });
            } else {
                // Fast incremental update (zero extra heap buffer, ~90% less blit traffic!)
                drawVboxAeroChargePulseDot(fb, isFull, pulse, ac1, ac2, statusStr);
                if (dirtyOut) dirtyOut->push_back({ 368, 66, 348, 48 });

                if (!showTabCard) {
                    drawVboxAeroChargeBoltHero(fb, isFull, pulse, ac1, ac2);
                    if (dirtyOut) dirtyOut->push_back({ 144, 144, 140, 122 });
                }

                drawVboxAeroChargeBar(fb, soc, isFull, phase, pulse);
                if (dirtyOut) dirtyOut->push_back({ 368, 304, 642, 52 });

                if (socQ != lastChgSoc) {
                    drawAeroGlassPill(fb, canvasH, 368, 128, 348, 158, 10,
                                      0xFFFCFDFFu, 0xFFEDF2F8u, 0xFFE0E6EEu, 0xFFC2CAD4u,
                                      0xFFFFFFFFu, 0xFF8C98A6u, 255u);
                    bigF.drawText(fb, canvasH, socBuf, 384, 142, 248, 126, 110, 2, 0xFF0A0C10u);
                    bigF.drawText(fb, canvasH, "%", 638, 198, 58, 60, 42, 0, isFull ? 0xFF1A843Cu : 0xFF1464AAu);
                    if (dirtyOut) dirtyOut->push_back({ 368, 128, 348, 158 });
                }
                if (pwrQ != lastChgPwr) {
                    drawAeroGlassPill(fb, canvasH, 730, 128, 280, 74, 8,
                                      0xFF48BC6Cu, 0xFF288C48u, 0xFF186832u, 0xFF104822u,
                                      0xFFA4EEB8u, 0xFF1F6636u, 255u);
                    font.drawText(fb, canvasH, isEn ? "POWER" : "\xE5\x85\x85\xE7\x94\xB5\xE5\x8A\x9F\xE7\x8E\x87", 746, 134, 248, 20, 12, 1, 0xFFE6FFE8u);
                    bigF.drawText(fb, canvasH, pwrBuf, 746, 156, 248, 38, 28, 1, 0xFFFFFFFFu);
                    if (dirtyOut) dirtyOut->push_back({ 730, 128, 280, 74 });
                }
                if (currQ != lastChgCurr) {
                    drawAeroGlassPill(fb, canvasH, 730, 212, 280, 74, 8,
                                      0xFF44A4ECu, 0xFF1E70B6u, 0xFF12508Cu, 0xFF0A3662u,
                                      0xFFA6DCFCu, 0xFF1A588Eu, 255u);
                    font.drawText(fb, canvasH, isEn ? "CURRENT" : "\xE5\x85\x85\xE7\x94\xB5\xE7\x94\xB5\xE6\xB5\x81", 746, 218, 248, 20, 12, 1, 0xFFE6F4FFu);
                    bigF.drawText(fb, canvasH, currBuf, 746, 240, 248, 38, 28, 1, 0xFFFFFFFFu);
                    if (dirtyOut) dirtyOut->push_back({ 730, 212, 280, 74 });
                }
                if (voltQ != lastChgVolt) {
                    drawAeroGlassPill(fb, canvasH, 368, 374, 204, 152, 10,
                                      0xFF1C2026u, 0xFF0E1014u, 0xFF07080Bu, 0xFF040507u,
                                      0xFF8A94A0u, 0xFF3A424Cu, 255u);
                    drawAeroGlassPill(fb, canvasH, 370, 376, 200, 28, 7,
                                      0xFF565E68u, 0xFF30353Cu, 0xFF1C1F24u, 0xFF14161Au,
                                      0xFFADB6C2u, 0xFF282C32u, 255u);
                    font.drawText(fb, canvasH, isEn ? "VOLTAGE" : "\xE7\x94\xB5\xE6\xB1\xA0\xE7\x94\xB5\xE5\x8E\x8B", 376, 376, 188, 28, 12, 1, 0xFFE4ECF4u);
                    bigF.drawText(fb, canvasH, voltBuf, 376, 434, 188, 52, 32, 1, 0xFFFFFFFFu);
                    if (dirtyOut) dirtyOut->push_back({ 368, 374, 204, 152 });
                }
                if (etaQ != lastChgEta) {
                    drawAeroGlassPill(fb, canvasH, 587, 374, 204, 152, 10,
                                      0xFFF0D076u, 0xFFCFA248u, 0xFFB08230u, 0xFF805C1Eu,
                                      0xFFFFF2C4u, 0xFF846426u, 255u);
                    font.drawText(fb, canvasH, isEn ? "EST. TIME" : "\xE9\xA2\x84\xE8\xAE\xA1\xE8\x80\x97\xE6\x97\xB6", 595, 382, 188, 24, 12, 1, 0xFF261E0Cu);
                    bigF.drawText(fb, canvasH, etaBuf, 595, 434, 188, 52, 28, 1, 0xFF141008u);
                    if (dirtyOut) dirtyOut->push_back({ 587, 374, 204, 152 });
                }
                if (tmpQ != lastChgTemp) {
                    drawAeroGlassPill(fb, canvasH, 806, 374, 204, 152, 10,
                                      0xFF42A2EAu, 0xFF1E72B6u, 0xFF12528Cu, 0xFF0B3864u,
                                      0xFFA8DCFCu, 0xFF18568Au, 255u);
                    font.drawText(fb, canvasH, isEn ? "BATT TEMP" : "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xB8\xA9\xE5\xBA\xA6", 814, 382, 188, 24, 12, 1, 0xFFE6F4FFu);
                    bigF.drawText(fb, canvasH, tempBuf, 814, 434, 188, 52, 32, 1, 0xFFFFFFFFu);
                    if (dirtyOut) dirtyOut->push_back({ 806, 374, 204, 152 });
                }
                if (rngQ != lastChgRng) {
                    drawAeroGlassPill(fb, canvasH, 730, 66, 280, 48, 8,
                                      0xFF4C545Eu, 0xFF2A2F36u, 0xFF181B20u, 0xFF101216u,
                                      0xFFA8B4C0u, 0xFF3C444Eu, 255u);
                    font.drawText(fb, canvasH, isEn ? "RANGE" : "\xE9\xA2\x84\xE8\xAE\xA1\xE7\xBB\xAD\xE8\x88\xAA", 746, 66, 108, 48, 13, 0, 0xFFD0DCE8u);
                    bigF.drawText(fb, canvasH, rngBuf, 858, 66, 136, 48, 24, 2, 0xFFFFFFFFu);
                    if (dirtyOut) dirtyOut->push_back({ 730, 66, 280, 48 });
                }
                if ((rngQ != lastChgRng || tmpQ != lastChgTemp) && !showTabCard) {
                    drawAeroGlassPill(fb, canvasH, 74, 334, 280, 192, 10,
                                      0xFF1C2026u, 0xFF0E1014u, 0xFF07080Bu, 0xFF040507u,
                                      0xFF8A94A0u, 0xFF3A424Cu, 255u);
                    drawAeroGlassPill(fb, canvasH, 76, 336, 276, 28, 7,
                                      0xFF565E68u, 0xFF30353Cu, 0xFF1C1F24u, 0xFF14161Au,
                                      0xFFADB6C2u, 0xFF282C32u, 255u);
                    font.drawText(fb, canvasH, isEn ? "EST. RANGE" : "\xE5\xBD\x93\xE5\x89\x8D\xE7\xBB\xAD\xE8\x88\xAA", 86, 336, 256, 28, 12, 1, 0xFFE4ECF4u);
                    bigF.drawText(fb, canvasH, rngBuf, 86, 376, 256, 62, 32, 1, 0xFFFFFFFFu);
                    fillRect(fb, canvasH, 94, 448, 240, 1, 0xFF2A323Cu);
                    font.drawText(fb, canvasH, isEn ? "BATT TEMP" : "\xE7\x94\xB5\xE6\xB1\xA0\xE6\xB8\xA9\xE5\xBA\xA6", 94, 464, 120, 40, 14, 0, 0xFFAAB8C6u);
                    bigF.drawText(fb, canvasH, tempBuf, 214, 464, 120, 40, 24, 2, hasTemp ? 0xFF8EE0FFu : 0xFF7B8E98u);
                    if (dirtyOut) dirtyOut->push_back({ 74, 334, 280, 192 });
                }
                // Tab rail & active tab card stay fresh on every incremental charging tick
                if (showTabCard) {
                    renderChargingTabOverlay(snap, chgTabBit);
                    if (dirtyOut) dirtyOut->push_back({ 72, 116, 284, 414 });
                }
            }
            lastChgFull = isFull ? 1u : 0u;
            lastChgVolt = voltQ;
            lastChgCurr = currQ;
            lastChgEta  = etaQ;
            lastChgRng  = rngQ;
            lastChgTemp = tmpQ;
            chgFullDrawn = true;
            return;
        } else {
            // Solid black base & top pill badge for fallback cyan_tech ring style
            for (size_t i = 0; i < nPix; ++i) fb[i] = 0xFF000000u;
            fillRoundRect(fb, canvasH, 422, 100, 180, 36, 18, 0xFF0E181Eu);
            strokeRoundRect(fb, canvasH, 422, 100, 180, 36, 18, 1.5f, scaleAlpha(ac1, static_cast<uint8_t>(160 + pulse * 80)));
            font.drawText(fb, canvasH, statusStr.c_str(), 422, 100, 180, 36, 20, 1, ac1);
            // Fallback concentric energy ring + sleek telemetry card + bottom wave
            const float cx = 312.0f, cy = 324.0f, rad = 128.0f;
            drawCircleAA(fb, canvasH, cx, cy, rad + 18.0f, false, 1.5f, scaleAlpha(ac1, static_cast<uint8_t>(26 + pulse * 44)));
            drawCircleAA(fb, canvasH, cx, cy, rad, false, 14.0f, 0xFF16242Cu);
            const int arcSegs = 96;
            const int litSegs = std::max(1, static_cast<int>(std::lround((soc / 100.0f) * arcSegs)));
            const float startA = -kPi * 0.5f;
            for (int i = 0; i < litSegs; ++i) {
                const float a0 = startA + (static_cast<float>(i) / arcSegs) * (2.0f * kPi);
                const float a1 = startA + (static_cast<float>(i + 1) / arcSegs) * (2.0f * kPi);
                const float t = static_cast<float>(i) / static_cast<float>(std::max(1, litSegs));
                const uint32_t col = blendRgb565(ac1_565, ac2_565, static_cast<uint8_t>(t * 255.0f));
                drawLineAA(fb, canvasH, cx + std::cos(a0) * rad, cy + std::sin(a0) * rad,
                           cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 13.0f, col);
            }
            if (!isFull) {
                const float cometA = startA + phase * 2.0f * kPi;
                for (int k = 0; k < 10; ++k) {
                    const float a0 = cometA - static_cast<float>(k) * 0.06f;
                    const uint8_t ca = static_cast<uint8_t>(220 - k * 20);
                    drawCircleAA(fb, canvasH, cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 6.0f, true, 1.0f, scaleAlpha(0xFFFFFFFFu, ca));
                }
            }
            bigF.drawText(fb, canvasH, socBuf, 190, 268, 174, 96, 76, 2, 0xFFFFFFFFu);
            font.drawText(fb, canvasH, "%", 370, 314, 42, 42, 28, 0, ac1);

            const int kx = 516, ky = 196, kw = 416, kh = 256;
            fillRoundRect(fb, canvasH, kx, ky, kw, kh, 18, 0xFF0A141Au);
            strokeRoundRect(fb, canvasH, kx, ky, kw, kh, 18, 1.5f, 0xFF204856u);
            const char *rLbls[4] = {
                isEn ? "POWER"     : "\xE5\x85\x85\xE7\x94\xB5\xE5\x8A\x9F\xE7\x8E\x87",
                isEn ? "CURRENT"   : "\xE5\x85\x85\xE7\x94\xB5\xE7\x94\xB5\xE6\xB5\x81",
                isEn ? "VOLTAGE"   : "\xE7\x94\xB5\xE6\xB1\xA0\xE7\x94\xB5\xE5\x8E\x8B",
                isEn ? "EST. TIME" : "\xE9\xA2\x84\xE8\xAE\xA1\xE8\x80\x97\xE6\x97\xB6"
            };
            const char *rVals[4] = { pwrBuf, currBuf, voltBuf, etaBuf };
            const uint32_t rCols[4] = { ac2, ac1, 0xFFFFFFFFu, hasEta ? 0xFFFFB020u : 0xFF7B8E98u };
            for (int r = 0; r < 4; ++r) {
                const int ry = ky + 22 + r * 56;
                if (r > 0) fillRect(fb, canvasH, kx + 24, ry - 8, kw - 48, 1, 0xFF1A323Cu);
                font.drawText(fb, canvasH, rLbls[r], kx + 26, ry, 170, 36, 18, 0, 0xFF8FB4C2u);
                font.drawText(fb, canvasH, rVals[r], kx + 196, ry, 194, 36, 24, 2, rCols[r]);
            }

            const int fx = 104, fy = 496, fw = 816, fh = 12;
            fillRoundRect(fb, canvasH, fx, fy, fw, fh, 6, 0xFF132229u);
            const int fillW = std::max(12, static_cast<int>(std::lround((soc / 100.0f) * fw)));
            fillRoundRect(fb, canvasH, fx, fy, fillW, fh, 6, ac1);
            if (!isFull) {
                const int gx = fx + static_cast<int>(phase * static_cast<float>(std::max(1, fillW - 96)));
                fillRoundRect(fb, canvasH, gx, fy, std::min(96, fx + fillW - gx), fh, 6, scaleAlpha(ac2, 220));
            }
        }
        // Keep left WT_TabRail icons AND active non-Home function tab card visible during charging
        renderChargingTabOverlay(snap, chgTabBit);
    }

    void computeRibbonMetrics(const WidgetSpec &w, float v, int &dw, int &dh, int &zeroX, int &critX,
                              int &fillX, int &peakPosX, int &peakNegX, uint32_t &posMainCol, bool &isPos) const {
        const float spanPos = std::max(1.0f, w.maxVal - w.zeroVal);
        const float spanNeg = std::max(1.0f, w.zeroVal - w.minVal);
        const float zFrac = (w.zeroFrac >= 0.05f && w.zeroFrac <= 0.95f)
                          ? w.zeroFrac
                          : (spanNeg / (spanPos + spanNeg));
        dw = w.w > 0 ? w.w : w.maskW;
        dh = w.h > 0 ? w.h : w.maskH;
        zeroX = w.x + static_cast<int>(std::lround(dw * zFrac));
        critX = w.x + static_cast<int>(std::lround(dw * (zFrac + (1.0f - zFrac) * std::min(1.0f, (w.critVal - w.zeroVal) / spanPos))));
        if (v >= w.zeroVal) {
            const float f = std::min(1.0f, (v - w.zeroVal) / spanPos);
            fillX = zeroX + static_cast<int>(std::lround((w.x + dw - zeroX) * f));
            isPos = true;
        } else {
            const float f = std::min(1.0f, (w.zeroVal - v) / spanNeg);
            fillX = zeroX - static_cast<int>(std::lround((zeroX - w.x) * f));
            isPos = false;
        }
        peakPosX = (w.peakHold && w.peakHoldPos > 10.0f)
                 ? (zeroX + static_cast<int>(std::lround((w.x + dw - zeroX) * std::min(1.0f, w.peakHoldPos / spanPos))))
                 : -1;
        peakNegX = (w.peakHold && w.bidirectional && w.peakHoldNeg > 10.0f)
                 ? (zeroX - static_cast<int>(std::lround((zeroX - w.x) * std::min(1.0f, w.peakHoldNeg / spanNeg))))
                 : -1;
        posMainCol = evalThresholdColor(w, std::min(v, w.critVal - 1.0f), w.color);
    }

    void drawMaskedRibbon(uint32_t *fb, const WidgetSpec &w, float v) {
        int dw, dh, zeroX, critX, fillX, peakPosX, peakNegX;
        uint32_t posMainCol;
        bool isPos;
        computeRibbonMetrics(w, v, dw, dh, zeroX, critX, fillX, peakPosX, peakNegX, posMainCol, isPos);
        const uint8_t bgA = static_cast<uint8_t>((w.bgColor >> 24) & 0xFFu);
        const bool transparentEmpty = (bgA == 0u);
        const bool showZeroTick = !transparentEmpty || (w.bidirectional && w.minVal < w.zeroVal);
        const uint32_t posCritCol = w.colorCrit;
        const int x0 = std::max(g_clip.x0, w.x), y0 = std::max(g_clip.y0, w.y);
        const int x1 = std::min(std::min(kCanvasW, g_clip.x1), w.x + dw);
        const int y1 = std::min(std::min(canvasH, g_clip.y1), w.y + dh);
        if (x0 >= x1 || y0 >= y1) return;
        const bool exact1to1 = (w.maskW == dw && w.maskH == dh);
        for (int py = y0; py < y1; ++py) {
            const int sy = exact1to1 ? (py - w.y) : (((py - w.y) * w.maskH) / dh);
            const uint8_t *srow = w.ribbonMask.data() + static_cast<size_t>(sy) * w.maskW;
            uint32_t *drow = fb + py * kCanvasW;
            for (int px = x0; px < x1; ++px) {
                const int sx = exact1to1 ? (px - w.x) : (((px - w.x) * w.maskW) / dw);
                const uint8_t ma = srow[sx];
                if (!ma) continue;
                bool draw = !transparentEmpty;
                uint32_t tint = (px >= critX) ? 0xFF3E1820u : w.bgColor;
                uint8_t effA = (px >= critX) ? ma : div255(static_cast<uint32_t>(ma) * bgA);
                if (v > w.zeroVal && px >= zeroX && px <= fillX) {
                    tint = (px >= critX) ? posCritCol : posMainCol;
                    effA = ma;
                    draw = true;
                } else if (v < w.zeroVal && px <= zeroX && px >= fillX) {
                    tint = w.colorNeg;
                    effA = ma;
                    draw = true;
                }
                if (showZeroTick && (px == zeroX || px == zeroX + 1)) {
                    tint = transparentEmpty ? 0xFF688A98u : 0xFF7FA6B5u;
                    effA = transparentEmpty ? div255(static_cast<uint32_t>(ma) * 140u) : ma;
                    draw = true;
                } else if (peakPosX >= 0 && px >= peakPosX && px <= peakPosX + 2) {
                    tint = 0xFFFFFFFFu;
                    effA = ma;
                    draw = true;
                } else if (peakNegX >= 0 && px >= peakNegX - 2 && px <= peakNegX) {
                    tint = w.colorNeg;
                    effA = ma;
                    draw = true;
                }
                if (draw && effA) drow[px] = blendPixel(drow[px], tint, effA);
            }
        }
    }

    void drawSegmentedBar(uint32_t *fb, const WidgetSpec &w, float v) {
        const int segs = std::max(2, std::min(40, w.segments));
        const int gap = 3;
        if (!w.vertical) {
            const int segW = std::max(2, (w.w - gap * (segs - 1)) / segs);
            if (w.bidirectional) {
                const float spanPos = std::max(1.0f, w.maxVal - w.zeroVal);
                const float spanNeg = std::max(1.0f, w.zeroVal - w.minVal);
                const int negSegs = std::max(1, static_cast<int>(std::lround(segs * (spanNeg / (spanPos + spanNeg)))));
                const int posSegs = segs - negSegs;
                const float pf = (v >= w.zeroVal) ? std::min(1.0f, (v - w.zeroVal) / spanPos) : 0.0f;
                const float nf = (v < w.zeroVal)  ? std::min(1.0f, (w.zeroVal - v) / spanNeg) : 0.0f;
                const int litPos = static_cast<int>(std::lround(pf * posSegs));
                const int litNeg = static_cast<int>(std::lround(nf * negSegs));
                for (int i = 0; i < segs; ++i) {
                    const int sx = w.x + i * (segW + gap);
                    uint32_t c = w.bgColor;
                    if (i < negSegs && (negSegs - 1 - i) < litNeg) c = w.colorNeg;
                    else if (i >= negSegs && (i - negSegs) < litPos) {
                        const float segVal = w.zeroVal + (static_cast<float>(i - negSegs + 1) / posSegs) * spanPos;
                        c = evalThresholdColor(w, segVal, w.color);
                    }
                    fillRoundRect(fb, canvasH, sx, w.y, segW, w.h, 2, c);
                }
            } else {
                const float f = std::max(0.0f, std::min(1.0f, (v - w.minVal) / std::max(1e-3f, w.maxVal - w.minVal)));
                const int lit = static_cast<int>(std::lround(f * segs));
                for (int i = 0; i < segs; ++i) {
                    const int sx = w.x + i * (segW + gap);
                    const float segVal = w.minVal + (static_cast<float>(i + 1) / segs) * (w.maxVal - w.minVal);
                    const uint32_t c = (i < lit) ? evalThresholdColor(w, segVal, w.color) : w.bgColor;
                    fillRoundRect(fb, canvasH, sx, w.y, segW, w.h, 2, c);
                }
            }
        } else {
            const int segH = std::max(2, (w.h - gap * (segs - 1)) / segs);
            const float f = std::max(0.0f, std::min(1.0f, (v - w.minVal) / std::max(1e-3f, w.maxVal - w.minVal)));
            const int lit = static_cast<int>(std::lround(f * segs));
            for (int i = 0; i < segs; ++i) {
                const int sy = w.y + w.h - (i + 1) * segH - i * gap;
                const float segVal = w.minVal + (static_cast<float>(i + 1) / segs) * (w.maxVal - w.minVal);
                const uint32_t c = (i < lit) ? evalThresholdColor(w, segVal, w.color) : w.bgColor;
                fillRoundRect(fb, canvasH, w.x, sy, w.w, segH, 2, c);
            }
        }
    }

    void renderWidget(WidgetSpec &w, const hk_telem::Snapshot &snap, const hk_telem::Snapshot &damped,
                      bool force, bool eraseBg, bool probeOnly, bool commitSig, bool &changed, DirtyBox &dirtyBox,
                      uint8_t introAlpha = 255u) {
        changed = false;
        uint32_t *fb = targetFb();
        if (!fb || !w.visible || w.staticBaked || introAlpha == 0u) return;
        dirtyBox = widgetBBox(w, canvasH);
        if (dirtyBox.w <= 0 || dirtyBox.h <= 0) return;

        auto clearIfNeeded = [&]() {
            if (eraseBg) restoreBgRect(fb, bgBuf565.data(), canvasH, dirtyBox);
        };
        auto checkSig = [&](const char *sig) -> bool {
            if (!force && w.lastSig == sig) return false;
            if (probeOnly) { changed = true; return false; }
            if (commitSig) w.lastSig = sig;
            return true;
        };

        char sigBuf[192] = {};

        if (w.type == WT_Card) {
            std::snprintf(sigBuf, sizeof(sigBuf), "CARD:%08x:%08x", w.color, w.borderColor);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, w.radius, w.color);
            if ((w.borderColor >> 24) > 0) strokeRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, w.radius, 1.0f, w.borderColor);
            changed = true;
            return;
        }

        if (w.type == WT_Image) {
            const uint32_t effCol = scaleAlpha(w.color, introAlpha);
            const ImageBuf *ip = w.getImg();
            const int iw = !w.sparsePx.empty() ? w.sparseW : (ip ? ip->w : 0);
            const int ih = !w.sparsePx.empty() ? w.sparseH : (ip ? ip->h : 0);
            std::snprintf(sigBuf, sizeof(sigBuf), "IMG:%d:%d:%d:%08x", iw, ih, w.tint ? 1 : 0, effCol);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            if (!w.sparsePx.empty()) {
                blitSparsePx(fb, canvasH, w.sparsePx, w.sparseW, w.sparseH, w.x, w.y, w.w, w.h, effCol, w.tint);
            } else if (ip && ip->w > 0) {
                if (w.tint) blitTintedAlphaScaled(fb, canvasH, *ip, w.x, w.y, w.w, w.h, effCol);
                else blitImageScaled(fb, canvasH, *ip, w.x, w.y, w.w, w.h, static_cast<uint8_t>((effCol >> 24) & 0xFFu));
            } else fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, w.radius, effCol);
            changed = true;
            return;
        }

        if (w.type == WT_Text) {
            std::string full;
            uint32_t col = w.color;
            if (w.bind.empty()) {
                full = pickText(w.label, w.labelEn, snap.home_lang_en != 0u);
            } else {
                char valStr[128] = {};
                const bool ok = hk_telem::Reader::queryString(damped, w.bind.c_str(), w.fmt.c_str(), valStr, sizeof(valStr));
                full = valStr;
                if (ok && !w.suffix.empty()) full += w.suffix;
                float numVal = 0.0f;
                (void)hk_telem::Reader::queryNumber(damped, w.bind.c_str(), numVal);
                col = ok ? evalThresholdColor(w, numVal, w.color) : 0xFF66707Au;
            }
            col = scaleAlpha(col, introAlpha);
            std::snprintf(sigBuf, sizeof(sigBuf), "T:%s:%08x", full.c_str(), col);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            pickFont(w).drawText(fb, canvasH, full, w.x, w.y, w.w, w.h, w.fontSize, w.align, col);
            changed = true;
            return;
        }

        if (w.type == WT_TabRail) {
            static const char *kTabKeys[6]   = { "cast", "phone", "music", "home", "settings", "harukaze" };
            static const char *kTabLabels[6] = {
                "\xE6\x8A\x95\xE5\xB1\x8F", "\xE9\x80\x9A\xE8\xAF\x9D", "\xE9\x9F\xB3\xE4\xB9\x90",
                "\xE4\xB8\xBB\xE9\xA1\xB5", "\xE8\xAE\xBE\xE7\xBD\xAE", "HaruKaze"
            };
            const std::string curTab = hk_telem::homeTabName(snap.home_toolbar_state ? snap.home_toolbar_state : 12u);
            int targetIdx = 3;
            for (int i = 0; i < 6; ++i) {
                if ((curTab == kTabKeys[i]) || (i == 1 && (curTab == "call" || curTab == "call_log"))) {
                    targetIdx = i;
                    break;
                }
            }
            float animPos = static_cast<float>(targetIdx);
            if (w.railSlideMs <= 0 || w.curRailPos < 0.0f) {
                w.curRailPos = animPos;
            } else if (!probeOnly && std::fabs(animPos - w.curRailPos) > 0.008f) {
                const float tau = std::max(0.018f, static_cast<float>(w.railSlideMs) * 0.00032f);
                const float alpha = 1.0f - std::exp(-lastDt / tau);
                w.curRailPos += (animPos - w.curRailPos) * alpha;
                if (std::fabs(animPos - w.curRailPos) <= 0.008f) w.curRailPos = animPos;
            }
            const bool sliding = (std::fabs(animPos - w.curRailPos) > 0.008f);
            if (sliding) railAnimating = true;
            const int qPos = static_cast<int>(std::lround(w.curRailPos * 100.0f));
            std::snprintf(sigBuf, sizeof(sigBuf), "TAB:%s:%d:%u", curTab.c_str(), qPos, introAlpha);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();

            const bool aeroRail = (w.railStyle == "aero");
            const bool vert = w.vertical || (w.h >= w.w);
            const int totalSpan = vert ? w.h : w.w;
            const int step = (w.slotSize > 0 && w.slotSize * 6 <= totalSpan) ? w.slotSize : (totalSpan / 6);
            const int baseOff = (totalSpan - step * 6) / 2;

            if (aeroRail) {
                // Cached 2010s Frutiger Aero / Office 2007 glossy frosted sapphire-slate tab housing
                if (w.aeroHousingBuf.w != w.w || w.aeroHousingBuf.h != w.h) {
                    w.aeroHousingBuf.w = w.w;
                    w.aeroHousingBuf.h = w.h;
                    w.aeroHousingBuf.argb.assign(static_cast<size_t>(w.w) * static_cast<size_t>(w.h), 0u);
                    // Render housing at local origin by temporarily shifting onto a scratch canvas view
                    ImageBuf tmp(w.aeroHousingBuf);
                    std::vector<uint32_t> scratch(static_cast<size_t>(kCanvasW) * static_cast<size_t>(w.h), 0u);
                    drawAeroGlassPill(scratch.data(), w.h, 0, 0, w.w, w.h, w.radius + 2,
                                      0xFF425468u, 0xFF222E3Cu, 0xFF121822u, 0xFF0A0E14u,
                                      0xFFA8C2DCu, 0xFF3A4A5Cu, 255u);
                    for (int i = 1; i < 6; ++i) {
                        if (vert) {
                            const int dy = baseOff + i * step;
                            fillRect(scratch.data(), w.h, 6, dy, w.w - 12, 1, 0x557EA0BEu);
                            fillRect(scratch.data(), w.h, 6, dy + 1, w.w - 12, 1, 0x66060A10u);
                        } else {
                            const int dx = baseOff + i * step;
                            fillRect(scratch.data(), w.h, dx, 6, 1, w.h - 12, 0x557EA0BEu);
                        }
                    }
                    for (int py = 0; py < w.h; ++py) {
                        std::memcpy(w.aeroHousingBuf.argb.data() + static_cast<size_t>(py) * w.w,
                                    scratch.data() + static_cast<size_t>(py) * kCanvasW,
                                    static_cast<size_t>(w.w) * 4u);
                    }
                    (void)tmp;
                }
                blitImageScaled(fb, canvasH, w.aeroHousingBuf, w.x, w.y, w.w, w.h, introAlpha);
            } else if ((w.railBgColor >> 24) > 0) {
                fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, w.radius + 4, scaleAlpha(w.railBgColor, introAlpha));
            }

            // Active tab capsule behind icons (instant snap when slide_ms == 0)
            int prx, pry, prw, prh;
            if (vert) {
                prx = w.x + (aeroRail ? 3 : 2); prw = w.w - (aeroRail ? 6 : 4);
                pry = w.y + baseOff + static_cast<int>(std::lround(w.curRailPos * step)) + (aeroRail ? 3 : 2);
                prh = step - (aeroRail ? 6 : 4);
            } else {
                prx = w.x + baseOff + static_cast<int>(std::lround(w.curRailPos * step)) + (aeroRail ? 3 : 2);
                prw = step - (aeroRail ? 6 : 4);
                pry = w.y + (aeroRail ? 3 : 2); prh = w.h - (aeroRail ? 6 : 4);
            }
            if (aeroRail) {
                // Cached iconic Office 2007 / Windows Vista glossy jewel glass active tab button
                const uint32_t core = (w.color & 0x00FFFFFFu) | 0xFF000000u;
                if (w.aeroActiveBuf.w != prw || w.aeroActiveBuf.h != prh || w.aeroActiveColor != core) {
                    w.aeroActiveBuf.w = prw;
                    w.aeroActiveBuf.h = prh;
                    w.aeroActiveColor = core;
                    w.aeroActiveBuf.argb.assign(static_cast<size_t>(prw) * static_cast<size_t>(prh), 0u);
                    const uint32_t aTop = blendPixel(core, 0xFFFFFFFFu, 152u);
                    const uint32_t aHi  = blendPixel(core, 0xFFFFFFFFu, 72u);
                    const uint32_t aLo  = scaleRgb(core, 0.72f);
                    const uint32_t aBot = scaleRgb(core, 0.44f);
                    const uint32_t rTop = blendPixel(core, 0xFFFFFFFFu, 200u);
                    const uint32_t rBot = scaleRgb(core, 0.56f);
                    std::vector<uint32_t> scratch(static_cast<size_t>(kCanvasW) * static_cast<size_t>(prh), 0u);
                    drawAeroGlassPill(scratch.data(), prh, 0, 0, prw, prh, std::max(4, w.radius - 1),
                                      aTop, aHi, aLo, aBot, rTop, rBot, 255u);
                    for (int py = 0; py < prh; ++py) {
                        std::memcpy(w.aeroActiveBuf.argb.data() + static_cast<size_t>(py) * prw,
                                    scratch.data() + static_cast<size_t>(py) * kCanvasW,
                                    static_cast<size_t>(prw) * 4u);
                    }
                }
                blitImageScaled(fb, canvasH, w.aeroActiveBuf, prx, pry, prw, prh, introAlpha);
            } else {
                fillRoundRect(fb, canvasH, prx, pry, prw, prh, w.radius, scaleAlpha(w.bgColor, introAlpha));
                if ((w.borderColor >> 24) > 0) {
                    strokeRoundRect(fb, canvasH, prx, pry, prw, prh, w.radius, 1.5f, scaleAlpha(w.borderColor, introAlpha));
                }
            }

            for (int i = 0; i < 6; ++i) {
                const bool active = (i == targetIdx);
                int rx, ry, rw, rh;
                if (vert) {
                    rx = w.x + 2; rw = w.w - 4;
                    ry = w.y + baseOff + i * step + 2; rh = step - 4;
                } else {
                    rx = w.x + baseOff + i * step + 2; rw = step - 4;
                    ry = w.y + 2; rh = w.h - 4;
                }
                const uint32_t fg = scaleAlpha(active ? (aeroRail ? 0xFFFFFFFFu : w.color) : w.colorNeg, introAlpha);
                const int icx = rx + rw / 2;
                const int icy = w.showLabels ? (ry + (rh * 37) / 100) : (ry + rh / 2);
                const int autoSz = w.showLabels ? std::max(18, (std::min(rw, rh) * 44) / 100)
                                                : std::max(20, (std::min(rw, rh) * 56) / 100);
                const int isz = (w.iconSize > 0) ? w.iconSize : autoSz;
                const ImageBuf *actIp = w.tabIconActivePtrs[i] ? w.tabIconActivePtrs[i] : (w.tabIconsActive[i].w > 0 ? &w.tabIconsActive[i] : nullptr);
                const ImageBuf *inIp  = w.tabIconPtrs[i] ? w.tabIconPtrs[i] : (w.tabIcons[i].w > 0 ? &w.tabIcons[i] : nullptr);
                if (active && actIp) {
                    blitImageScaled(fb, canvasH, *actIp, icx - isz / 2, icy - isz / 2, isz, isz, introAlpha);
                } else if (inIp) {
                    blitTintedAlphaScaled(fb, canvasH, *inIp, icx - isz / 2, icy - isz / 2, isz, isz, fg);
                } else {
                    drawTabVectorIcon(fb, canvasH, i, icx, icy, std::max(8, std::min(rw, rh) / 4), fg);
                }
                if (w.showLabels) {
                    const std::string zhLbl = w.tabLabels[i].empty() ? kTabLabels[i] : w.tabLabels[i];
                    const std::string dispLbl = pickText(zhLbl, w.tabLabelsEn[i], snap.home_lang_en != 0u);
                    font.drawText(fb, canvasH, dispLbl, rx, ry + (rh * 60) / 100, rw, (rh * 38) / 100,
                                  w.labelSize > 0 ? w.labelSize : 11, 1, fg);
                }
            }
            changed = true;
            return;
        }

        if (w.type == WT_GearRail) {
            const char *gCur = snap.vehicle_online ? hk_telem::gearLabel(snap.gear) : "P";
            std::snprintf(sigBuf, sizeof(sigBuf), "GR:%s:%u", gCur, introAlpha);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            static const char *kGears[4] = { "D", "P", "R", "H" };
            const bool vert = w.vertical || (w.h >= w.w);
            if (vert) {
                fillRect(fb, canvasH, w.x, w.y + 6, 3, w.h - 12, scaleAlpha(0xFF1E262Eu, introAlpha));
                const int step = w.h / 4;
                for (int i = 0; i < 4; ++i) {
                    const bool active = (std::strcmp(gCur, kGears[i]) == 0);
                    const int gy = w.y + i * step;
                    uint32_t col = active ? w.color : 0xFF404A54u;
                    if (active) {
                        if (kGears[i][0] == 'P') col = 0xFFFFB020u;
                        else if (kGears[i][0] == 'R') col = 0xFFFF4466u;
                        else if (kGears[i][0] == 'H') col = 0xFF00D4FFu;
                        fillRoundRect(fb, canvasH, w.x, gy + 10, 4, step - 20, 2, scaleAlpha(col, introAlpha));
                    }
                    pickFont(w).drawText(fb, canvasH, kGears[i], w.x + 8, gy, w.w - 8, step,
                                         active ? w.fontSize : std::max(22, (w.fontSize * 75) / 100), 1, scaleAlpha(col, introAlpha));
                }
            } else {
                const int step = w.w / 4;
                for (int i = 0; i < 4; ++i) {
                    const bool active = (std::strcmp(gCur, kGears[i]) == 0);
                    const int gx = w.x + i * step;
                    uint32_t col = active ? w.color : 0xFF404A54u;
                    if (active) fillRoundRect(fb, canvasH, gx + 4, w.y + w.h - 4, step - 8, 3, 1, scaleAlpha(col, introAlpha));
                    pickFont(w).drawText(fb, canvasH, kGears[i], gx, w.y, step, w.h - 4,
                                         active ? w.fontSize : std::max(20, (w.fontSize * 75) / 100), 1, scaleAlpha(col, introAlpha));
                }
            }
            changed = true;
            return;
        }

        if (w.type == WT_Bar) {
            float v = 0.0f;
            const bool ok = hk_telem::Reader::queryNumber(damped, w.bind.c_str(), v);
            if (!ok) v = w.zeroVal;
            if (w.peakHold && (eraseBg || probeOnly)) {
                const float dp = (v > w.zeroVal) ? (v - w.zeroVal) : 0.0f;
                const float dn = (w.bidirectional && v < w.zeroVal) ? (w.zeroVal - v) : 0.0f;
                if (dp >= w.peakHoldPos) w.peakHoldPos = dp;
                else {
                    w.peakHoldPos *= 0.992f;
                    if (w.peakHoldPos - dp < 5.0f) w.peakHoldPos = dp;
                }
                if (dn >= w.peakHoldNeg) w.peakHoldNeg = dn;
                else {
                    w.peakHoldNeg *= 0.992f;
                    if (w.peakHoldNeg - dn < 5.0f) w.peakHoldNeg = dn;
                }
            }
            if (!w.ribbonMask.empty() && w.maskW > 0 && w.maskH > 0) {
                int dw, dh, zeroX, critX, fillX, peakPosX, peakNegX;
                uint32_t posMainCol;
                bool isPos;
                computeRibbonMetrics(w, v, dw, dh, zeroX, critX, fillX, peakPosX, peakNegX, posMainCol, isPos);
                std::snprintf(sigBuf, sizeof(sigBuf), "RB:%d:%d:%d:%d:%08x",
                              fillX, peakPosX, peakNegX, isPos ? 1 : 0, posMainCol);
                if (!force && w.lastSig == sigBuf) return;
                if (probeOnly) {
                    if (w.hasPrevRibbon && !force && w.prevPos == isPos && w.prevRibbonCol == posMainCol &&
                        w.prevPeakPosX == peakPosX && w.prevPeakNegX == peakNegX &&
                        peakPosX < 0 && peakNegX < 0) {
                        const int sx0 = std::max(dirtyBox.x, std::min(w.prevFillX, fillX) - 3);
                        const int sx1 = std::min(dirtyBox.x + dirtyBox.w, std::max(w.prevFillX, fillX) + 4);
                        dirtyBox = { sx0, dirtyBox.y, std::max(0, sx1 - sx0), dirtyBox.h };
                    }
                    changed = (dirtyBox.w > 0 && dirtyBox.h > 0);
                    return;
                }
                if (commitSig) {
                    w.lastSig = sigBuf;
                    w.hasPrevRibbon = true;
                    w.prevFillX = fillX;
                    w.prevPeakPosX = peakPosX;
                    w.prevPeakNegX = peakNegX;
                    w.prevPos = isPos;
                    w.prevRibbonCol = posMainCol;
                }
                clearIfNeeded();
                drawMaskedRibbon(fb, w, v);
                changed = true;
                return;
            }
            const int qv  = static_cast<int>(std::lround(v * 10.0f));
            const int qpp = static_cast<int>(std::lround(w.peakHoldPos * 10.0f));
            const int qpn = static_cast<int>(std::lround(w.peakHoldNeg * 10.0f));
            std::snprintf(sigBuf, sizeof(sigBuf), "B:%d:%d:%d", qv, qpp, qpn);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();

            if (w.segments > 0) {
                drawSegmentedBar(fb, w, v);
                changed = true;
                return;
            }

            fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, std::min(6, std::min(w.w, w.h) / 2), w.bgColor);
            if (w.bidirectional) {
                const float spanPos = std::max(1.0f, w.maxVal - w.zeroVal);
                const float spanNeg = std::max(1.0f, w.zeroVal - w.minVal);
                if (!w.vertical) {
                    const int midX = w.x + static_cast<int>(w.w * (spanNeg / (spanPos + spanNeg)));
                    if (v >= w.zeroVal) {
                        const float f = std::min(1.0f, (v - w.zeroVal) / spanPos);
                        const int bw = static_cast<int>(f * (w.x + w.w - midX));
                        fillRect(fb, canvasH, midX, w.y + 1, bw, w.h - 2, evalThresholdColor(w, v, w.color));
                    } else {
                        const float f = std::min(1.0f, (w.zeroVal - v) / spanNeg);
                        const int bw = static_cast<int>(f * (midX - w.x));
                        fillRect(fb, canvasH, midX - bw, w.y + 1, bw, w.h - 2, w.colorNeg);
                    }
                    fillRect(fb, canvasH, midX - 1, w.y, 2, w.h, 0xFF888888u);
                    if (w.peakHold && w.peakHoldPos > 10.0f) {
                        const float pf = std::min(1.0f, w.peakHoldPos / spanPos);
                        const int px = midX + static_cast<int>(pf * (w.x + w.w - midX - 2));
                        fillRect(fb, canvasH, px, w.y, 3, w.h, 0xFFFFFFFFu);
                    }
                    if (w.peakHold && w.peakHoldNeg > 10.0f) {
                        const float nf = std::min(1.0f, w.peakHoldNeg / spanNeg);
                        const int nx = midX - static_cast<int>(nf * (midX - w.x));
                        fillRect(fb, canvasH, nx, w.y, 3, w.h, w.colorNeg);
                    }
                } else {
                    const int midY = w.y + static_cast<int>(w.h * (spanPos / (spanPos + spanNeg)));
                    if (v >= w.zeroVal) {
                        const float f = std::min(1.0f, (v - w.zeroVal) / spanPos);
                        const int bh = static_cast<int>(f * (midY - w.y));
                        fillRect(fb, canvasH, w.x + 1, midY - bh, w.w - 2, bh, evalThresholdColor(w, v, w.color));
                    } else {
                        const float f = std::min(1.0f, (w.zeroVal - v) / spanNeg);
                        const int bh = static_cast<int>(f * (w.y + w.h - midY));
                        fillRect(fb, canvasH, w.x + 1, midY, w.w - 2, bh, w.colorNeg);
                    }
                    fillRect(fb, canvasH, w.x, midY - 1, w.w, 2, 0xFF888888u);
                }
            } else {
                const float f = std::max(0.0f, std::min(1.0f, (v - w.minVal) / std::max(1e-3f, w.maxVal - w.minVal)));
                const uint32_t col = evalThresholdColor(w, v, w.color);
                if (!w.vertical) fillRoundRect(fb, canvasH, w.x, w.y, static_cast<int>(w.w * f), w.h, 4, col);
                else {
                    const int bh = static_cast<int>(w.h * f);
                    fillRoundRect(fb, canvasH, w.x, w.y + w.h - bh, w.w, bh, 4, col);
                }
            }
            changed = true;
            return;
        }

        if (w.type == WT_Arc) {
            float v = 0.0f;
            (void)hk_telem::Reader::queryNumber(damped, w.bind.c_str(), v);
            const float f = std::max(0.0f, std::min(1.0f, (v - w.minVal) / std::max(1e-3f, w.maxVal - w.minVal)));
            const int cut = static_cast<int>(std::lround(f * 1000.0f));
            const uint32_t col = evalThresholdColor(w, v, w.color);
            std::snprintf(sigBuf, sizeof(sigBuf), "A:%d:%08x", cut, col);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            if (w.arcAngleLut.empty()) prebakeArcLut(w, fb, canvasH);
            const int ry0 = std::max(0, g_clip.y0 - dirtyBox.y);
            const int ry1 = std::min(dirtyBox.h, std::min(canvasH, g_clip.y1) - dirtyBox.y);
            const int rx0 = std::max(0, g_clip.x0 - dirtyBox.x);
            const int rx1 = std::min(dirtyBox.w, std::min(kCanvasW, g_clip.x1) - dirtyBox.x);
            for (int ry = ry0; ry < ry1; ++ry) {
                uint32_t *drow = fb + (dirtyBox.y + ry) * kCanvasW + dirtyBox.x;
                const size_t base = static_cast<size_t>(ry) * dirtyBox.w;
                for (int rx = rx0; rx < rx1; ++rx) {
                    const int16_t aVal = w.arcAngleLut[base + rx];
                    if (aVal >= 0 && aVal <= cut) {
                        drow[rx] = blendPixel(drow[rx], col, w.arcAlphaLut[base + rx]);
                    }
                }
            }
            changed = true;
            return;
        }

        if (w.type == WT_ImageRotate) {
            float v = 0.0f;
            (void)hk_telem::Reader::queryNumber(damped, w.bind.c_str(), v);
            const float f = std::max(0.0f, std::min(1.0f, (v - w.minVal) / std::max(1e-3f, w.maxVal - w.minVal)));
            const int q = static_cast<int>(std::lround(f * 360.0f));
            std::snprintf(sigBuf, sizeof(sigBuf), "R:%d", q);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            drawRotatedSpriteOrNeedle(fb, canvasH, w, f);
            changed = true;
            return;
        }

        if (w.type == WT_LeanGauge) {
            const int qRoll = snap.imu_online ? static_cast<int>(std::lround(damped.imu_roll_deg * 2.0f)) : 9999;
            const int qL    = static_cast<int>(std::lround(snap.max_left_lean_deg));
            const int qR    = static_cast<int>(std::lround(snap.max_right_lean_deg));
            std::snprintf(sigBuf, sizeof(sigBuf), "L:%d:%d:%d:%d", qRoll, qL, qR, snap.imu_calibrated ? 1 : 0);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();

            const float maxD = std::max(30.0f, w.maxVal > 10.0f ? w.maxVal : 60.0f);
            const float roll = snap.imu_online ? std::max(-maxD, std::min(maxD, damped.imu_roll_deg)) : 0.0f;
            const float absR = std::fabs(roll);
            const uint32_t col = !snap.imu_online ? 0xFF66707Au
                               : ((absR >= w.critDeg) ? w.colorCrit : ((absR >= w.warnDeg) ? w.colorWarn : w.color));

            if (w.style == "bar") {
                // Minimal horizontal center-zero lean bar (8AJ1/6HVA coolant-bar style)
                const int lblH = 22;
                const int barY = w.y + lblH + 4;
                const int barH = std::max(8, std::min(14, w.h - lblH - 22));
                const std::string zhTitle = w.label.empty() ? "\xE5\x80\xBE\xE8\xA7\x92" : w.label;
                const std::string title = pickText(zhTitle, w.labelEn, snap.home_lang_en != 0u);
                font.drawText(fb, canvasH, title, w.x, w.y, w.w / 2, lblH, 15, 0, 0xFFB0BCC8u);
                char numBuf[32];
                if (snap.imu_online) std::snprintf(numBuf, sizeof(numBuf), "%+.0f\xC2\xB0", static_cast<double>(roll));
                else std::snprintf(numBuf, sizeof(numBuf), "--");
                font.drawText(fb, canvasH, numBuf, w.x + w.w / 2, w.y, w.w / 2, lblH, 20, 2, col);
                fillRoundRect(fb, canvasH, w.x, barY, w.w, barH, barH / 2, w.bgColor);
                const int midX = w.x + w.w / 2;
                if (snap.imu_online) {
                    const int bw = static_cast<int>((std::fabs(roll) / maxD) * (w.w / 2));
                    if (roll >= 0.0f) fillRoundRect(fb, canvasH, midX, barY, bw, barH, 3, col);
                    else fillRoundRect(fb, canvasH, midX - bw, barY, bw, barH, 3, col);
                    if (snap.max_left_lean_deg >= 1.0f) {
                        const int lx = midX - static_cast<int>((std::min(maxD, snap.max_left_lean_deg) / maxD) * (w.w / 2));
                        fillRect(fb, canvasH, lx, barY - 1, 2, barH + 2, 0xFF00D4FFu);
                    }
                    if (snap.max_right_lean_deg >= 1.0f) {
                        const int rx = midX + static_cast<int>((std::min(maxD, snap.max_right_lean_deg) / maxD) * (w.w / 2));
                        fillRect(fb, canvasH, rx, barY - 1, 2, barH + 2, 0xFFFFB020u);
                    }
                }
                fillRect(fb, canvasH, midX - 1, barY - 2, 2, barH + 4, 0xFFDCE4EEu);
                font.drawText(fb, canvasH, "L", w.x, barY + barH + 2, 24, 14, 11, 0, 0xFF667482u);
                font.drawText(fb, canvasH, "R", w.x + w.w - 24, barY + barH + 2, 24, 14, 11, 2, 0xFF667482u);
                changed = true;
                return;
            } else if (w.style == "minimal_bar") {
                // Ultra-minimal 8AJ1 single-row horizontal center-zero lean bar (no title, no L/R)
                const int barW = std::max(16, w.w - 64);
                const int barH = 8;
                const int barY = w.y + (w.h - barH) / 2;
                const int midX = w.x + barW / 2;
                const int numPx = (w.fontSize == 24) ? 18 : w.fontSize;
                fillRoundRect(fb, canvasH, w.x, barY, barW, barH, 4, w.bgColor);
                if (snap.imu_online) {
                    const int halfW = barW / 2;
                    const int bw = static_cast<int>(std::lround((std::fabs(roll) / maxD) * halfW));
                    if (bw > 0) {
                        if (roll >= 0.0f) {
                            fillRoundRect(fb, canvasH, midX, barY, std::min(bw, w.x + barW - midX), barH, 4, col);
                        } else {
                            const int clamped = std::min(bw, midX - w.x);
                            fillRoundRect(fb, canvasH, midX - clamped, barY, clamped, barH, 4, col);
                        }
                    }
                    if (snap.max_left_lean_deg >= 1.0f) {
                        const int lx = std::max(w.x, midX - static_cast<int>(std::lround((std::min(maxD, snap.max_left_lean_deg) / maxD) * halfW)));
                        fillRect(fb, canvasH, lx, barY - 1, 2, barH + 2, 0xFF00D4FFu);
                    }
                    if (snap.max_right_lean_deg >= 1.0f) {
                        const int rx = std::min(w.x + barW - 2, midX + static_cast<int>(std::lround((std::min(maxD, snap.max_right_lean_deg) / maxD) * halfW)));
                        fillRect(fb, canvasH, rx, barY - 1, 2, barH + 2, 0xFFFFB020u);
                    }
                }
                fillRect(fb, canvasH, midX - 1, barY - 2, 2, barH + 4, 0xFFBFD4DCu);
                char numBuf[32];
                if (snap.imu_online) std::snprintf(numBuf, sizeof(numBuf), "%+.0f\xC2\xB0", static_cast<double>(roll));
                else std::snprintf(numBuf, sizeof(numBuf), "--");
                pickFont(w).drawText(fb, canvasH, numBuf, w.x + barW + 4, w.y, std::max(0, w.w - barW - 4), w.h, numPx, 2, col);
                changed = true;
                return;
            }

            const float cx = w.x + w.w * 0.5f;
            const float cy = w.y + w.h * 0.72f;
            const float rad = std::min(w.w * 0.42f, w.h * 0.58f);
            if (!snap.imu_online) {
                font.drawText(fb, canvasH, "IMU OFFLINE", w.x, w.y + w.h / 2 - 12, w.w, 24, 16, 1, 0xFF666666u);
                changed = true;
                return;
            }
            const int steps = std::max(1, static_cast<int>(std::fabs(roll)));
            for (int s = 0; s <= steps; s += 2) {
                const float deg = (roll >= 0.0f) ? static_cast<float>(s) : static_cast<float>(-s);
                const float a = (-90.0f + deg) * (kPi / 180.0f);
                drawLineAA(fb, canvasH, cx + std::cos(a) * (rad * 0.55f), cy + std::sin(a) * (rad * 0.55f),
                           cx + std::cos(a) * (rad - 2.0f), cy + std::sin(a) * (rad - 2.0f), 2.5f,
                           (col & 0x00FFFFFFu) | 0x99000000u);
            }
            const float hRad = roll * (kPi / 180.0f);
            const float hx = std::cos(hRad) * (rad * 0.62f), hy = std::sin(hRad) * (rad * 0.62f);
            drawLineAA(fb, canvasH, cx - hx, cy - hy, cx + hx, cy + hy, 3.0f, col);
            if (snap.max_left_lean_deg >= 1.0f) {
                const float a = (-90.0f - std::min(maxD, snap.max_left_lean_deg)) * (kPi / 180.0f);
                drawCircleAA(fb, canvasH, cx + std::cos(a) * rad, cy + std::sin(a) * rad, 3.5f, true, 1.0f, 0xFF00D4FFu);
            }
            if (snap.max_right_lean_deg >= 1.0f) {
                const float a = (-90.0f + std::min(maxD, snap.max_right_lean_deg)) * (kPi / 180.0f);
                drawCircleAA(fb, canvasH, cx + std::cos(a) * rad, cy + std::sin(a) * rad, 3.5f, true, 1.0f, 0xFFFF6B35u);
            }
            char numBuf[32];
            std::snprintf(numBuf, sizeof(numBuf), "%+.0f\xC2\xB0", static_cast<double>(roll));
            font.drawText(fb, canvasH, numBuf, w.x, w.y + w.h - 40, w.w, 30, 26, 1, col);
            char pkBuf[40];
            std::snprintf(pkBuf, sizeof(pkBuf), "L%.0f  R%.0f%s",
                          static_cast<double>(snap.max_left_lean_deg),
                          static_cast<double>(snap.max_right_lean_deg),
                          snap.imu_calibrated ? "" : " UNCAL");
            font.drawText(fb, canvasH, pkBuf, w.x, w.y + 4, w.w, 18, 13, 1,
                          snap.imu_calibrated ? 0xFF99A3B0u : 0xFFFFB020u);
            changed = true;
            return;
        }

        if (w.type == WT_GBall) {
            const int qLon = snap.imu_online ? static_cast<int>(std::lround(damped.imu_lon_g * 50.0f)) : 9999;
            const int qLat = snap.imu_online ? static_cast<int>(std::lround(damped.imu_lat_g * 50.0f)) : 9999;
            const int qPk  = static_cast<int>(std::lround(snap.peak_g * 50.0f));
            std::snprintf(sigBuf, sizeof(sigBuf), "G:%d:%d:%d:%u", qLon, qLat, qPk, (unsigned)snap.g_trail_len);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();

            const float maxG = std::max(0.5f, w.maxG);
            const float cg = snap.imu_online ? std::hypotf(damped.imu_lon_g, damped.imu_lat_g) : 0.0f;
            const uint32_t bcol = !snap.imu_online ? 0xFF66707Au
                                : ((cg >= 0.85f) ? w.colorCrit : ((cg >= 0.50f) ? w.colorWarn : w.color));

            if (w.style == "bar") {
                // Minimal horizontal 0..maxG bar (8AJ1/6HVA fuel-bar style)
                const int lblH = 22;
                const int barY = w.y + lblH + 4;
                const int barH = std::max(8, std::min(14, w.h - lblH - 22));
                const std::string zhTitle = w.label.empty() ? "G \xE5\x80\xBC" : w.label;
                const std::string title = pickText(zhTitle, w.labelEn, snap.home_lang_en != 0u);
                font.drawText(fb, canvasH, title, w.x, w.y, w.w / 2, lblH, 15, 0, 0xFFB0BCC8u);
                char gtxt[24];
                if (snap.imu_online) std::snprintf(gtxt, sizeof(gtxt), "%.2f G", static_cast<double>(cg));
                else std::snprintf(gtxt, sizeof(gtxt), "--");
                font.drawText(fb, canvasH, gtxt, w.x + w.w / 2, w.y, w.w / 2, lblH, 20, 2, bcol);
                fillRoundRect(fb, canvasH, w.x, barY, w.w, barH, barH / 2, w.bgColor);
                if (snap.imu_online) {
                    const int bw = static_cast<int>(std::min(1.0f, cg / maxG) * w.w);
                    fillRoundRect(fb, canvasH, w.x, barY, bw, barH, barH / 2, bcol);
                    const int px = w.x + static_cast<int>(std::min(1.0f, snap.peak_g / maxG) * (w.w - 2));
                    fillRect(fb, canvasH, px, barY - 1, 2, barH + 2, 0xFFFFFFFFu);
                }
                fillRect(fb, canvasH, w.x + w.w / 2, barY, 1, barH, 0xFF55606Cu);
                font.drawText(fb, canvasH, "0", w.x, barY + barH + 2, 24, 14, 11, 0, 0xFF667482u);
                font.drawText(fb, canvasH, "0.5", w.x + w.w / 2 - 16, barY + barH + 2, 32, 14, 11, 1, 0xFF667482u);
                font.drawText(fb, canvasH, "1.0G", w.x + w.w - 40, barY + barH + 2, 40, 14, 11, 2, 0xFF667482u);
                changed = true;
                return;
            } else if (w.style == "minimal_bar") {
                // Ultra-minimal 8AJ1 single-row horizontal 0..maxG bar (no title, no scale labels)
                const int barW = std::max(16, w.w - 64);
                const int barH = 8;
                const int barY = w.y + (w.h - barH) / 2;
                const int numPx = (w.fontSize == 24) ? 18 : w.fontSize;
                fillRoundRect(fb, canvasH, w.x, barY, barW, barH, 4, w.bgColor);
                if (snap.imu_online) {
                    const int bw = static_cast<int>(std::lround(std::min(1.0f, cg / maxG) * barW));
                    if (bw > 0) fillRoundRect(fb, canvasH, w.x, barY, std::min(bw, barW), barH, 4, bcol);
                    if (snap.peak_g > 0.02f) {
                        const int px = w.x + static_cast<int>(std::lround(std::min(1.0f, snap.peak_g / maxG) * std::max(0, barW - 2)));
                        fillRect(fb, canvasH, px, barY - 1, 2, barH + 2, 0xFFFFFFFFu);
                    }
                }
                char gtxt[24];
                if (snap.imu_online) std::snprintf(gtxt, sizeof(gtxt), "%.2fG", static_cast<double>(cg));
                else std::snprintf(gtxt, sizeof(gtxt), "--");
                pickFont(w).drawText(fb, canvasH, gtxt, w.x + barW + 4, w.y, std::max(0, w.w - barW - 4), w.h, numPx, 2, bcol);
                changed = true;
                return;
            }

            const float r = static_cast<float>(w.rOuter);
            if (!snap.imu_online) {
                font.drawText(fb, canvasH, "G --", w.cx - 40, w.cy - 10, 80, 20, 15, 1, 0xFF666666u);
                changed = true;
                return;
            }
            for (int i = static_cast<int>(snap.g_trail_len) - 1; i >= 1; --i) {
                const float gx = std::max(-1.0f, std::min(1.0f, snap.g_trail[i].lat_g / maxG));
                const float gy = std::max(-1.0f, std::min(1.0f, -snap.g_trail[i].lon_g / maxG));
                const uint8_t ta = static_cast<uint8_t>(220 - i * 26);
                const float tr = std::max(2.0f, 6.0f - i * 0.5f);
                drawCircleAA(fb, canvasH, w.cx + gx * (r - 6.0f), w.cy + gy * (r - 6.0f),
                             tr, true, 1.0f, (w.color & 0x00FFFFFFu) | (static_cast<uint32_t>(ta) << 24));
            }
            const float bx = w.cx + std::max(-1.0f, std::min(1.0f, damped.imu_lat_g / maxG)) * (r - 6.0f);
            const float by = w.cy + std::max(-1.0f, std::min(1.0f, -damped.imu_lon_g / maxG)) * (r - 6.0f);
            drawCircleAA(fb, canvasH, bx, by, 10.0f, true, 1.0f, (bcol & 0x00FFFFFFu) | 0x44000000u);
            drawCircleAA(fb, canvasH, bx, by, 6.5f, true, 1.0f, bcol);
            char gtxt[24];
            std::snprintf(gtxt, sizeof(gtxt), "%.2fG", static_cast<double>(cg));
            font.drawText(fb, canvasH, gtxt, w.cx - 42, w.cy + w.rOuter - 18, 84, 18, 14, 1, 0xFFDDDDDDu);
            changed = true;
            return;
        }

        if (w.type == WT_Sparkline) {
            uint32_t hash = (static_cast<uint32_t>(snap.ring_head) << 16) | snap.ring_count;
            if (w.source == "speed_ring") {
                for (uint16_t i = 0; i < snap.ring_count; ++i) hash = hash * 33u + snap.speed_ring_10x[i];
            } else {
                for (uint16_t i = 0; i < snap.ring_count; ++i) hash = hash * 33u + static_cast<uint16_t>(snap.power_ring_10w[i]);
            }
            std::snprintf(sigBuf, sizeof(sigBuf), "SP:%08x", hash);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            if (!w.backdropBaked) {
                fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, 10, w.bgColor);
                const int midY = w.y + w.h / 2;
                drawLineAA(fb, canvasH, static_cast<float>(w.x + 6), static_cast<float>(midY),
                           static_cast<float>(w.x + w.w - 6), static_cast<float>(midY), 1.0f, 0xFF333333u);
            }
            if (snap.ring_count < 2) { changed = true; return; }

            const int pad = 6;
            const int pw = std::max(4, w.w - pad * 2);
            const int ph = std::max(4, w.h - pad * 2);
            const int midY = w.y + pad + ph / 2;
            const float maxV = std::max(10.0f, w.maxVal);
            const uint16_t n = snap.ring_count;
            const uint16_t start = (snap.ring_head + HK_VEHICLE_RING_LEN - n) % HK_VEHICLE_RING_LEN;
            float prevX = 0.0f, prevY = 0.0f;
            for (uint16_t i = 0; i < n; ++i) {
                const uint16_t idx = (start + i) % HK_VEHICLE_RING_LEN;
                const float x = static_cast<float>(w.x + pad) + (static_cast<float>(i) * pw) / static_cast<float>(HK_VEHICLE_RING_LEN - 1);
                float y = static_cast<float>(midY);
                uint32_t col = w.color;
                if (w.source == "speed_ring") {
                    const float spd = static_cast<float>(snap.speed_ring_10x[idx]) * 0.1f;
                    const float f = std::max(0.0f, std::min(1.0f, spd / maxV));
                    y = static_cast<float>(w.y + pad + ph) - f * ph;
                } else {
                    const float pwr = static_cast<float>(snap.power_ring_10w[idx]) * 10.0f;
                    const float f = std::max(-1.0f, std::min(1.0f, pwr / maxV));
                    y = static_cast<float>(midY) - f * (ph * 0.46f);
                    col = (pwr < -10.0f) ? w.colorNeg : w.color;
                }
                if (i > 0) drawLineAA(fb, canvasH, prevX, prevY, x, y, 2.0f, col);
                prevX = x; prevY = y;
            }
            changed = true;
            return;
        }

        if (w.type == WT_StateSwitch) {
            char cur[32] = {};
            (void)hk_telem::Reader::queryString(snap, w.bind.c_str(), nullptr, cur, sizeof(cur));
            std::string disp = cur;
            uint32_t col = w.color, bgc = w.bgColor;
            for (size_t i = 0; i < w.cases.size(); ++i) {
                if (w.cases[i].match == cur) {
                    disp = pickText(w.cases[i].text, w.cases[i].textEn, snap.home_lang_en != 0u);
                    col = w.cases[i].color;
                    if (w.cases[i].bgColor) bgc = w.cases[i].bgColor;
                    break;
                }
            }
            std::snprintf(sigBuf, sizeof(sigBuf), "SW:%s:%08x:%08x", disp.c_str(), col, bgc);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            if ((bgc >> 24) > 0) fillRoundRect(fb, canvasH, w.x, w.y, w.w, w.h, 10, bgc);
            pickFont(w).drawText(fb, canvasH, disp, w.x, w.y, w.w, w.h, w.fontSize, w.align, col);
            changed = true;
            return;
        }

        if (w.type == WT_AdaptiveSlot) {
            const bool isEn = (snap.home_lang_en != 0u);
            std::string chosenLbl = w.label.empty() ? "--" : pickText(w.label, w.labelEn, isEn);
            std::string chosenVal = "--";
            uint32_t col = 0xFF888888u;
            for (size_t i = 0; i < w.candidates.size(); ++i) {
                const AdaptiveCand &c = w.candidates[i];
                if (c.fmt == "%s") {
                    char vb[64] = {};
                    if (hk_telem::Reader::queryString(snap, c.bind.c_str(), "%s", vb, sizeof(vb))) {
                        chosenLbl = pickText(c.label, c.labelEn, isEn);
                        chosenVal = std::string(vb) + c.unit;
                        col = c.color;
                        break;
                    }
                    continue;
                }
                float v = 0.0f;
                if (hk_telem::Reader::queryNumber(snap, c.bind.c_str(), v)) {
                    char vb[48];
                    std::snprintf(vb, sizeof(vb), c.fmt.c_str(), static_cast<double>(v));
                    chosenLbl = pickText(c.label, c.labelEn, isEn);
                    chosenVal = std::string(vb) + c.unit;
                    col = c.color;
                    break;
                }
            }
            std::snprintf(sigBuf, sizeof(sigBuf), "AD:%s:%s:%08x", chosenLbl.c_str(), chosenVal.c_str(), col);
            if (!checkSig(sigBuf)) return;
            clearIfNeeded();
            const int lh = std::max(16, std::min(22, w.labelSize + 5));
            font.drawText(fb, canvasH, chosenLbl, w.x, w.y, w.w, lh, w.labelSize > 0 ? w.labelSize : 13, w.align, 0xFF8E9AA8u);
            font.drawText(fb, canvasH, chosenVal, w.x, w.y + lh, w.w, std::max(20, w.h - lh), w.fontSize, w.align, col);
            changed = true;
            return;
        }
    }
};

ThemeRenderer::ThemeRenderer() : impl_(new Impl()) {}
ThemeRenderer::~ThemeRenderer() { delete impl_; }

bool ThemeRenderer::loadThemeDir(const std::string &themeDir, std::string &errOut) {
    return loadThemeDirWithConfig(themeDir, "", errOut);
}

bool ThemeRenderer::loadThemeDirWithConfig(const std::string &themeDir, const std::string &cfgPath, std::string &errOut) {
    impl_->themeDir = themeDir;
    impl_->overrideCfgPath = cfgPath;
    impl_->frameCounter = 0;
    impl_->dampInit = false;
    impl_->lastTabBit = 0;
    impl_->lastGroupBit = 0;
    impl_->lastLangEn = 2;
    impl_->wasCharging = false;
    return impl_->parseLayoutFile(themeDir, errOut, true, false);
}

bool ThemeRenderer::loadThemeDirFast(const std::string &themeDir, std::string &errOut) {
    impl_->themeDir = themeDir;
    impl_->overrideCfgPath.clear();
    impl_->frameCounter = 0;
    impl_->dampInit = false;
    impl_->lastTabBit = 0;
    impl_->lastGroupBit = 0;
    impl_->lastLangEn = 2;
    impl_->wasCharging = false;
    return impl_->parseLayoutFile(themeDir, errOut, true, true);
}

void ThemeRenderer::finishDeferredPrewarm() {
    impl_->finishDeferredPrewarm();
}

bool ThemeRenderer::isElfMode() const { return impl_->homeMode == "elf"; }
const std::string &ThemeRenderer::elfExecPath() const { return impl_->elfExec; }
const std::string &ThemeRenderer::themeId() const { return impl_->themeId; }
int  ThemeRenderer::schemaVersion() const { return impl_->schemaVer; }
int  ThemeRenderer::canvasW() const { return kCanvasW; }
int  ThemeRenderer::canvasH() const { return impl_->canvasH; }
bool ThemeRenderer::wantsFps60() const { return impl_->fps60; }
bool ThemeRenderer::wantsChargingView() const { return impl_->chargingEnabled; }
bool ThemeRenderer::wantsSysStats() const { return impl_->wantsSysStats; }
bool ThemeRenderer::isChargingActive() const { return impl_->wasCharging; }
bool ThemeRenderer::isIntroActive() const { return (!impl_->introDone && impl_->introEnabled); }
bool ThemeRenderer::isCardAnimActive() const { return impl_->cardAnimActive; }
bool ThemeRenderer::isAnimating() const { return (!impl_->introDone && impl_->introEnabled) || impl_->railAnimating || impl_->dampPending || impl_->wasCharging || impl_->cardAnimActive; }
bool ThemeRenderer::wantsCustomTabBar() const { return impl_->customTabBar; }
bool ThemeRenderer::wantsKeepOnTabs() const { return impl_->keepOnTabs; }
uint32_t ThemeRenderer::statusLayerMask() const { return impl_->statusMask; }
int16_t  ThemeRenderer::gearPosX() const { return impl_->gearPosX; }
int16_t  ThemeRenderer::gearPosY() const { return impl_->gearPosY; }
bool ThemeRenderer::freetypeLoaded() const { return impl_->font.wasLoaded(); }
bool ThemeRenderer::digitFontLoaded() const { return impl_->digitFont.wasLoaded(); }
bool ThemeRenderer::pngLoaded() const { return impl_->png.loaded; }
const std::string &ThemeRenderer::loadedFontPath() const { return impl_->font.fontPath(); }
const std::string &ThemeRenderer::loadedDigitFontPath() const { return impl_->digitFont.fontPath(); }
const uint32_t *ThemeRenderer::pixels() const { return impl_->targetFb(); }
uint32_t ThemeRenderer::frameCounter() const { return impl_->frameCounter; }

void ThemeRenderer::attachExternalFb(uint32_t *extPixels)
{
    impl_->extFb = extPixels;
    if (extPixels) {
        std::vector<uint32_t>().swap(impl_->fbBuf);
#ifdef __GLIBC__
        ::malloc_trim(0);
#endif
    }
}

void ThemeRenderer::setExternalFbTarget(uint32_t *extPixels)
{
    impl_->extFb = extPixels;
}

bool ThemeRenderer::hasCachedGlyph(uint32_t codepoint, int px) const
{
    return impl_->font.hasCachedGlyph(codepoint, px);
}

bool ThemeRenderer::hasCachedDigitGlyph(uint32_t codepoint, int px) const
{
    return impl_->digitFont.hasCachedGlyph(codepoint, px);
}

static bool rectsIntersect(const DirtyBox &a, const DirtyBox &b)
{
    return a.w > 0 && a.h > 0 && b.w > 0 && b.h > 0 &&
           a.x < (b.x + b.w) && (a.x + a.w) > b.x &&
           a.y < (b.y + b.h) && (a.y + a.h) > b.y;
}

static void mergeDirtyBoxes(std::vector<DirtyBox> &boxes)
{
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < boxes.size() && !merged; ++i) {
            for (size_t j = i + 1; j < boxes.size(); ++j) {
                if (rectsIntersect(boxes[i], boxes[j])) {
                    const int x0 = std::min(boxes[i].x, boxes[j].x);
                    const int y0 = std::min(boxes[i].y, boxes[j].y);
                    const int x1 = std::max(boxes[i].x + boxes[i].w, boxes[j].x + boxes[j].w);
                    const int y1 = std::max(boxes[i].y + boxes[i].h, boxes[j].y + boxes[j].h);
                    const size_t uArea = static_cast<size_t>(x1 - x0) * static_cast<size_t>(y1 - y0);
                    const size_t aArea = static_cast<size_t>(boxes[i].w) * static_cast<size_t>(boxes[i].h);
                    const size_t bArea = static_cast<size_t>(boxes[j].w) * static_cast<size_t>(boxes[j].h);
                    // Only merge if it doesn't blow up empty interior (e.g. giant ribbon + small tab card).
                    if (uArea <= aArea + bArea + 4096u) {
                        boxes[i] = { x0, y0, x1 - x0, y1 - y0 };
                        boxes.erase(boxes.begin() + static_cast<ptrdiff_t>(j));
                        merged = true;
                        break;
                    }
                }
            }
        }
    }
}

void ThemeRenderer::stepFrame(const hk_telem::Snapshot &snap, uint64_t nowMs, bool forceFull,
                              bool &didRasterize, std::vector<DirtyBox> &dirtyOut)
{
    didRasterize = false;
    dirtyOut.clear();
    uint32_t *fb = impl_->targetFb();
    if (!fb) return;

    // Dedicated in-system charging view (renders cleanly when parked & ChargeWidget or charging flag active).
    // Throttle charging comet/pulse to ~10 FPS (100 ms) so ARMv7 CPU & DirectFB stay cool.
    const bool wantCharge = impl_->chargingEnabled && (snap.charging || snap.home_charge_widget != 0u);
    if (wantCharge) {
        const uint8_t chgTabBit = tabNameToBit(hk_telem::homeTabName(snap.home_toolbar_state ? snap.home_toolbar_state : 12u));
        const bool isFullNow = (std::max(0.0f, std::min(100.0f, snap.soc_pct)) >= 99.5f);
        const int chgSocQ = static_cast<int>(std::lround(snap.soc_pct));
        const int chgPwrQ = static_cast<int>(std::lround(snap.charge_power_w * 0.1f));
        const bool isVboxChg = (impl_->chargingStyle == "vbox_grid");
        const bool stateChangedChg = forceFull || !impl_->wasCharging ||
                                     chgTabBit != impl_->lastChgTabBit ||
                                     snap.home_lang_en != impl_->lastChgLang ||
                                     (isFullNow ? 1u : 0u) != impl_->lastChgFull ||
                                     (isVboxChg && !impl_->chgFullDrawn);
        const bool needFullChg = !isVboxChg || stateChangedChg;
        const bool chgMustDraw = stateChangedChg ||
                                 chgSocQ != impl_->lastChgSoc ||
                                 chgPwrQ != impl_->lastChgPwr ||
                                 (nowMs >= impl_->lastChgMs + 95ULL);
        impl_->wasCharging = true;
        impl_->introDone = true;
        impl_->railAnimating = false;
        impl_->dampPending = false;
        impl_->cardAnimActive = false;
        if (!chgMustDraw) return;
        impl_->lastChgMs = nowMs;
        impl_->lastChgTabBit = chgTabBit;
        impl_->lastChgLang = snap.home_lang_en;
        impl_->lastChgFull = isFullNow ? 1u : 0u;
        impl_->lastChgSoc = chgSocQ;
        impl_->lastChgPwr = chgPwrQ;
        impl_->renderChargingFrame(fb, snap, nowMs, needFullChg, &dirtyOut);
        if (dirtyOut.empty()) dirtyOut.push_back({ 0, 0, kCanvasW, impl_->canvasH });
        didRasterize = true;
        ++impl_->frameCounter;
        return;
    }
    const bool leftCharging = impl_->wasCharging;
    impl_->wasCharging = false;
    impl_->chgFullDrawn = false;
    impl_->lastChgTabBit = 0;

    const std::string tabStr = hk_telem::homeTabName(snap.home_toolbar_state ? snap.home_toolbar_state : 12u);
    const uint8_t tabBit = tabNameToBit(tabStr);
    const uint8_t groupBit = static_cast<uint8_t>(1u << (snap.home_info_group % 3u));
    const bool tabChanged = (impl_->lastTabBit != 0 && tabBit != impl_->lastTabBit);
    const bool ctxSwitched = (impl_->lastTabBit != 0 &&
                              (tabBit != impl_->lastTabBit || groupBit != impl_->lastGroupBit));
    const bool langChanged = (impl_->lastLangEn != 2 && snap.home_lang_en != impl_->lastLangEn);
    impl_->lastLangEn = snap.home_lang_en;
    bool full = forceFull || leftCharging || langChanged || (impl_->lastTabBit == 0);
    if (langChanged) {
        impl_->bakedTabBit = 0;
        impl_->bakedGroupBit = 0;
        impl_->cardAnimActive = false;
    }
    if (wantCharge || !impl_->introDone || tabBit == TB_HOME) {
        impl_->cardAnimActive = false;
    }
    impl_->lastTabBit = tabBit;
    impl_->lastGroupBit = groupBit;

    // Partial-dirty bake on (tab, group) switches: re-bakes ONLY the changed region (0 extra RAM!).
    bool partialBake = false;
    DirtyBox bakeBox{ 0, 0, kCanvasW, impl_->canvasH };
    impl_->bakeContextBg(tabBit, groupBit, snap.home_lang_en != 0u, partialBake, bakeBox);
    if (ctxSwitched && !full && !partialBake) {
        full = true;
    }
    // Lightweight card fade-in on non-Home tab switches (zero extra FB allocation)
    if (impl_->tabTransitionMs > 0 && tabChanged && tabBit != TB_HOME && impl_->introDone && !wantCharge) {
        DirtyBox cbox{ 0, 0, 0, 0 };
        for (size_t i = 0; i < impl_->widgets.size(); ++i) {
            const WidgetSpec &w = impl_->widgets[i];
            if (!isWidgetActive(w, tabBit, groupBit)) continue;
            if (w.tabMask != TB_ALL && (w.tabMask & TB_HOME) == 0u && w.type != WT_TabRail) {
                cbox = Impl::unionBox(cbox, widgetBBox(w, impl_->canvasH));
            }
        }
        if (cbox.w > 0 && cbox.h > 0) {
            impl_->cardAnimActive = true;
            impl_->cardAnimStartMs = nowMs;
            impl_->cardAnimTabBit = tabBit;
            impl_->cardAnimBox = cbox;
        } else {
            impl_->cardAnimActive = false;
        }
    }
    impl_->railAnimating = false;
    impl_->dampPending = false;

    if (!impl_->dampInit) {
        impl_->dampInit = true;
        impl_->lastStepMs = nowMs;
        impl_->lastDt = 0.016f;
        impl_->dSpeed = snap.speed_kmh;
        impl_->dPower = snap.power_w;
        impl_->dRoll  = snap.imu_roll_deg;
        impl_->dLonG  = snap.imu_lon_g;
        impl_->dLatG  = snap.imu_lat_g;
    } else {
        const float dt = (nowMs > impl_->lastStepMs)
                       ? std::min(0.25f, static_cast<float>(nowMs - impl_->lastStepMs) * 0.001f)
                       : 0.016f;
        impl_->lastStepMs = nowMs;
        impl_->lastDt = dt;
        const float aSpd = 1.0f - std::exp(-dt / 0.065f);
        const float aPwr = 1.0f - std::exp(-dt / 0.055f);
        const float aImu = 1.0f - std::exp(-dt / 0.060f);
        auto dampSnap = [&](float &cur, float tgt, float eps, float alpha) {
            if (std::fabs(tgt - cur) <= eps) cur = tgt;
            else {
                cur += (tgt - cur) * alpha;
                impl_->dampPending = true;
            }
        };
        dampSnap(impl_->dSpeed, snap.speed_kmh, 0.05f, aSpd);
        dampSnap(impl_->dPower, snap.power_w, 5.0f, aPwr);
        dampSnap(impl_->dRoll,  snap.imu_roll_deg, 0.15f, aImu);
        dampSnap(impl_->dLonG,  snap.imu_lon_g, 0.008f, aImu);
        dampSnap(impl_->dLatG,  snap.imu_lat_g, 0.008f, aImu);
    }

    hk_telem::Snapshot damped = snap;
    damped.speed_kmh    = impl_->dSpeed;
    damped.power_w      = impl_->dPower;
    damped.power_kw     = impl_->dPower * 0.001f;
    damped.imu_roll_deg = impl_->dRoll;
    damped.imu_lon_g    = impl_->dLonG;
    damped.imu_lat_g    = impl_->dLatG;

    // Seamless one-take startup intro choreography (`intro_anim`):
    // - Only runs when parked in P gear (< 0.5 km/h, not charging).
    // - Aborts instantly to live telemetry if the rider shifts out of P or moves.
    const bool ridingGuard = (snap.gear != 0u || snap.speed_kmh >= 0.5f || snap.charging || ctxSwitched);
    if (!impl_->introDone) {
        if (ridingGuard) {
            impl_->introDone = true;
            full = true;
        } else {
            if (!impl_->introStarted) {
                impl_->introStarted = true;
                impl_->introStartMs = nowMs;
            }
            const float dur = static_cast<float>(std::max(300, impl_->introDurationMs));
            const float t = (nowMs >= impl_->introStartMs)
                          ? (static_cast<float>(nowMs - impl_->introStartMs) / dur)
                          : 0.0f;
            if (t >= 1.0f) {
                impl_->introDone = true;
                full = true;
            } else {
                ScopedClip introClip(0, 0, kCanvasW, impl_->canvasH);
                const uint8_t aTop  = windowAlpha(t, 0.00f, 0.28f);
                const uint8_t aRail = windowAlpha(t, 0.22f, 0.62f);
                const uint8_t aMid  = windowAlpha(t, 0.16f, 0.56f);
                const uint8_t aBot  = windowAlpha(t, 0.30f, 0.72f);
                const uint16_t *baseP = impl_->baseBg565.data();
                const uint16_t *ctxP  = impl_->bgBuf565.data();
                for (int y = 0; y < impl_->canvasH; ++y) {
                    const uint8_t rowA = (y < 235) ? aTop : ((y < 405) ? aMid : aBot);
                    uint32_t *drow = fb + y * kCanvasW;
                    const uint16_t *b0 = baseP + y * kCanvasW;
                    const uint16_t *c0 = ctxP + y * kCanvasW;
                    for (int x = 0; x < kCanvasW; ++x) {
                        const uint16_t p0 = b0[x];
                        const uint16_t p1 = c0[x];
                        if (p0 == p1) {
                            drow[x] = rgb565ToArgb(p0);
                        } else {
                            const uint8_t a = (x < 78 && y >= 100 && y < 530) ? aRail : rowA;
                            drow[x] = blendRgb565(p0, p1, a);
                        }
                    }
                }
                const float sweepF = (t < 0.44f)
                                   ? easeInOutCubic(t / 0.44f)
                                   : (1.0f - easeOutCubic((t - 0.44f) / 0.48f));
                hk_telem::Snapshot swept = damped;
                if (impl_->introSweepPower) {
                    swept.power_w = sweepF * 15000.0f;
                    swept.power_kw = swept.power_w * 0.001f;
                }
                if (impl_->introSweepSpeed) {
                    swept.speed_kmh = sweepF * impl_->introSweepSpeedMax;
                }
                if (impl_->introSweepLean) {
                    swept.imu_online = true;
                    swept.imu_calibrated = true;
                    swept.imu_roll_deg = sweepF * 42.0f;
                    swept.imu_lon_g = sweepF * 0.50f;
                    swept.imu_lat_g = sweepF * 0.65f;
                    swept.combined_g = std::hypotf(swept.imu_lon_g, swept.imu_lat_g);
                }
                for (size_t i = 0; i < impl_->widgets.size(); ++i) {
                    WidgetSpec &w = impl_->widgets[i];
                    if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) continue;
                    uint8_t wa = 255u;
                    if (w.type == WT_Bar || w.type == WT_Arc || w.type == WT_ImageRotate) {
                        wa = windowAlpha(t, 0.00f, 0.12f);
                    } else if (w.type == WT_TabRail) {
                        wa = aRail;
                    } else if (w.type == WT_GearRail) {
                        wa = windowAlpha(t, 0.26f, 0.68f);
                    } else if (w.type == WT_LeanGauge || w.type == WT_GBall || w.type == WT_Sparkline) {
                        wa = windowAlpha(t, 0.18f, 0.60f);
                    } else if (w.bind == "speed.kmh") {
                        wa = windowAlpha(t, 0.08f, 0.36f);
                    } else if (w.type == WT_Image) {
                        wa = windowAlpha(t, 0.02f, 0.26f);
                    } else {
                        wa = (w.y < 235) ? windowAlpha(t, 0.06f, 0.34f)
                           : ((w.y < 405) ? windowAlpha(t, 0.24f, 0.60f) : windowAlpha(t, 0.36f, 0.78f));
                    }
                    bool dummy = false;
                    DirtyBox dbox{0, 0, 0, 0};
                    impl_->renderWidget(w, swept, swept, /*force=*/true, /*eraseBg=*/false,
                                        /*probeOnly=*/false, /*commitSig=*/false, dummy, dbox, wa);
                }
                didRasterize = true;
                dirtyOut.push_back({0, 0, kCanvasW, impl_->canvasH});
                ++impl_->frameCounter;
                return;
            }
        }
    }

    ScopedClip fullClip(0, 0, kCanvasW, impl_->canvasH);

    if (full) {
        restoreBgFull(fb, impl_->bgBuf565.data(), impl_->canvasH);
        for (size_t i = 0; i < impl_->widgets.size(); ++i) {
            WidgetSpec &w = impl_->widgets[i];
            if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) {
                w.lastSig.clear();
                continue;
            }
            bool changed = false;
            DirtyBox box{0, 0, 0, 0};
            impl_->renderWidget(w, snap, damped, /*force=*/true, /*eraseBg=*/false,
                                /*probeOnly=*/false, /*commitSig=*/true, changed, box);
        }
        didRasterize = true;
        dirtyOut.push_back({0, 0, kCanvasW, impl_->canvasH});
        ++impl_->frameCounter;
        return;
    }

    // Incremental frame:
    //  - Non-overlapping dynamic widgets: direct 1-pass restore+draw (zero overdraw).
    //  - Overlapping dynamic widgets: probe signatures first, merge dirty rects, then
    //    restore bg + composite intersecting widgets strictly clipped to each dirty rect
    //    in exact z-order (zero holes, zero sibling wipeout!).
    // On partial tab/group switch: restore & re-composite ONLY `bakeBox`, avoiding 2.46 MB full blits.
    // Widgets that only partially intersect `bakeBox` (e.g. power_ribbon) keep their cached signature
    // and are re-drawn strictly clipped to `bakeBox` in the loop below without triggering a full redraw.
    std::vector<DirtyBox> overlapDirty;
    std::vector<DirtyBox> probeBoxes(impl_->widgets.size(), DirtyBox{0, 0, 0, 0});
    if (ctxSwitched && partialBake && bakeBox.w > 0 && bakeBox.h > 0) {
        overlapDirty.push_back(bakeBox);
        for (size_t i = 0; i < impl_->widgets.size(); ++i) {
            WidgetSpec &w = impl_->widgets[i];
            if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) {
                w.lastSig.clear();
                w.hasPrevRibbon = false;
                continue;
            }
            if (rectFullyCovers(bakeBox, widgetBBox(w, impl_->canvasH))) {
                w.lastSig.clear();
                w.hasPrevRibbon = false;
            }
        }
    }
    for (size_t i = 0; i < impl_->widgets.size(); ++i) {
        WidgetSpec &w = impl_->widgets[i];
        if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) continue;
        bool changed = false;
        DirtyBox box{0, 0, 0, 0};
        if ((i < impl_->ctxHasOverlap.size() && impl_->ctxHasOverlap[i]) ||
            (ctxSwitched && partialBake && rectsIntersect(widgetBBox(w, impl_->canvasH), bakeBox))) {
            impl_->renderWidget(w, snap, damped, /*force=*/false, /*eraseBg=*/false,
                                /*probeOnly=*/true, /*commitSig=*/false, changed, box);
            if (changed && box.w > 0 && box.h > 0) {
                probeBoxes[i] = box;
                overlapDirty.push_back(box);
            }
        } else {
            impl_->renderWidget(w, snap, damped, /*force=*/false, /*eraseBg=*/true,
                                /*probeOnly=*/false, /*commitSig=*/true, changed, box);
            if (changed && box.w > 0 && box.h > 0) {
                didRasterize = true;
                dirtyOut.push_back(box);
            }
        }
    }

    if (!overlapDirty.empty()) {
        mergeDirtyBoxes(overlapDirty);
        for (size_t k = 0; k < overlapDirty.size(); ++k) {
            const DirtyBox &d = overlapDirty[k];
            ScopedClip dclip(d.x, d.y, d.x + d.w, d.y + d.h);
            restoreBgRect(fb, impl_->bgBuf565.data(), impl_->canvasH, d);
            for (size_t i = 0; i < impl_->widgets.size(); ++i) {
                WidgetSpec &w = impl_->widgets[i];
                if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) continue;
                const DirtyBox wb = widgetBBox(w, impl_->canvasH);
                if (!rectsIntersect(wb, d)) continue;
                bool dummy = false;
                DirtyBox dbox{0, 0, 0, 0};
                const bool fullCov = rectFullyCovers(d, wb) ||
                                     (probeBoxes[i].w > 0 && rectFullyCovers(d, probeBoxes[i]));
                impl_->renderWidget(w, snap, damped, /*force=*/true, /*eraseBg=*/false,
                                    /*probeOnly=*/false, /*commitSig=*/fullCov, dummy, dbox);
            }
            dirtyOut.push_back(d);
            didRasterize = true;
        }
    }

    // Lightweight card ease-out fade strictly scoped to cardAnimBox (0 extra FB allocation!)
    if (impl_->cardAnimActive) {
        const float dur = static_cast<float>(std::max(1, impl_->tabTransitionMs));
        const float t = (nowMs >= impl_->cardAnimStartMs)
                      ? (static_cast<float>(nowMs - impl_->cardAnimStartMs) / dur)
                      : 0.0f;
        const DirtyBox &cb = impl_->cardAnimBox;
        if (t >= 1.0f || impl_->cardAnimTabBit != tabBit || cb.w <= 0 || cb.h <= 0) {
            impl_->cardAnimActive = false;
            if (cb.w > 0 && cb.h > 0) {
                ScopedClip cclip(cb.x, cb.y, cb.x + cb.w, cb.y + cb.h);
                restoreBgRect(fb, impl_->bgBuf565.data(), impl_->canvasH, cb);
                for (size_t i = 0; i < impl_->widgets.size(); ++i) {
                    WidgetSpec &w = impl_->widgets[i];
                    if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) continue;
                    const DirtyBox wb = widgetBBox(w, impl_->canvasH);
                    if (!rectsIntersect(wb, cb)) continue;
                    bool dummy = false;
                    DirtyBox dbox{0, 0, 0, 0};
                    impl_->renderWidget(w, snap, damped, /*force=*/true, /*eraseBg=*/false,
                                        /*probeOnly=*/false, /*commitSig=*/rectFullyCovers(cb, wb), dummy, dbox, 255u);
                }
                dirtyOut.push_back(cb);
                didRasterize = true;
            }
        } else {
            const uint8_t cardA = static_cast<uint8_t>(std::lround((0.35f + 0.65f * easeOutCubic(t)) * 255.0f));
            ScopedClip cclip(cb.x, cb.y, cb.x + cb.w, cb.y + cb.h);
            const uint16_t *baseP = impl_->baseBg565.data();
            const uint16_t *ctxP  = impl_->bgBuf565.data();
            for (int y = cb.y; y < cb.y + cb.h; ++y) {
                uint32_t *drow = fb + static_cast<size_t>(y) * kCanvasW;
                const uint16_t *b0 = baseP + static_cast<size_t>(y) * kCanvasW;
                const uint16_t *c0 = ctxP + static_cast<size_t>(y) * kCanvasW;
                for (int x = cb.x; x < cb.x + cb.w; ++x) {
                    const uint16_t p0 = b0[x];
                    const uint16_t p1 = c0[x];
                    drow[x] = (p0 == p1) ? rgb565ToArgb(p0) : blendRgb565(p0, p1, cardA);
                }
            }
            for (size_t i = 0; i < impl_->widgets.size(); ++i) {
                WidgetSpec &w = impl_->widgets[i];
                if (!isWidgetActive(w, tabBit, groupBit) || w.staticBaked) continue;
                const DirtyBox wb = widgetBBox(w, impl_->canvasH);
                if (!rectsIntersect(wb, cb)) continue;
                const bool isTabCardWidget = (w.tabMask != TB_ALL && (w.tabMask & TB_HOME) == 0u && w.type != WT_TabRail);
                bool dummy = false;
                DirtyBox dbox{0, 0, 0, 0};
                impl_->renderWidget(w, snap, damped, /*force=*/true, /*eraseBg=*/false,
                                    /*probeOnly=*/false, /*commitSig=*/false, dummy, dbox, isTabCardWidget ? cardA : 255u);
            }
            dirtyOut.push_back(cb);
            didRasterize = true;
        }
    }

    if (didRasterize) {
        ++impl_->frameCounter;
    }
}

// ============================================================================
// Runtime Loop (`hkd --theme <theme_dir>`) + Bridge SHM / DirtyShm Publisher
// ============================================================================
namespace {

static volatile sig_atomic_t g_themeStop    = 0;
static volatile sig_atomic_t g_themeSuspend = 0;
static volatile sig_atomic_t g_themeWake    = 0;

static void themeSigHandler(int sig)
{
    if (sig == SIGTERM || sig == SIGINT) g_themeStop = 1;
    else if (sig == SIGHUP) g_themeSuspend = 1;
    else if (sig == SIGUSR1) { g_themeSuspend = 0; g_themeWake = 1; }
}

static HkBridgeShm *mapBridgeRw(const char *path)
{
    const int fd = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return nullptr;
    struct stat st;
    if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(HkBridgeShm)) {
        if (::ftruncate(fd, sizeof(HkBridgeShm)) != 0) { ::close(fd); return nullptr; }
    }
    void *m = ::mmap(nullptr, sizeof(HkBridgeShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    return (m == MAP_FAILED) ? nullptr : static_cast<HkBridgeShm *>(m);
}

static void publishBridgeTheme(HkBridgeShm *shm, const ThemeRenderer &r, uint32_t flags, uint32_t pollMs)
{
    if (!shm) return;
    const uint32_t s = (shm->theme_state_seq + 1u) | 1u;
    shm->theme_state_seq = s;
    __sync_synchronize();
    shm->theme_magic        = HK_THEME_MAGIC;
    shm->theme_heartbeat_ms = hk_monotonic_ms();
    shm->theme_pid          = static_cast<int32_t>(::getpid());
    shm->theme_flags        = flags;
    shm->theme_poll_ms      = pollMs;
    shm->theme_status_mask  = r.statusLayerMask();
    shm->theme_canvas_w     = static_cast<uint16_t>(r.canvasW());
    shm->theme_canvas_h     = static_cast<uint16_t>(r.canvasH());
    shm->theme_gear_x       = r.gearPosX();
    shm->theme_gear_y       = r.gearPosY();
    std::snprintf(shm->active_theme_id, sizeof(shm->active_theme_id), "%s", r.themeId().c_str());
    __sync_synchronize();
    shm->theme_state_seq = s + 1u;
}

static void publishBridgeStock(HkBridgeShm *shm)
{
    if (!shm) return;
    const uint32_t s = (shm->theme_state_seq + 1u) | 1u;
    shm->theme_state_seq = s;
    __sync_synchronize();
    shm->theme_magic        = HK_THEME_MAGIC;
    shm->theme_heartbeat_ms = 0ULL;
    shm->theme_pid          = -1;
    shm->theme_flags        = 0u;
    shm->theme_poll_ms      = 100u;
    shm->theme_status_mask  = 0u;
    shm->theme_canvas_w     = 0u;
    shm->theme_canvas_h     = 0u;
    shm->theme_gear_x       = -1;
    shm->theme_gear_y       = -1;
    shm->theme_fb_active_slot = 0u;
    std::snprintf(shm->active_theme_id, sizeof(shm->active_theme_id), "stock");
    __sync_synchronize();
    shm->theme_state_seq = s + 1u;
}

static bool writeAtomicFbInitialDouble(const char *fbPath, int cw, int ch, const uint32_t *pixels, uint32_t frame)
{
    std::string tmpPath = std::string(fbPath) + ".tmp";
    const int fd = ::open(tmpPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const size_t slotBytes = static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u;
    const size_t totalBytes = 16u + slotBytes * 2u;
    if (::ftruncate(fd, static_cast<off_t>(totalBytes)) != 0) {
        ::close(fd);
        ::unlink(tmpPath.c_str());
        return false;
    }
    void *m = ::mmap(nullptr, totalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (m == MAP_FAILED) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    uint32_t *hdr = static_cast<uint32_t *>(m);
    hdr[0] = kFbMagic;
    hdr[1] = static_cast<uint32_t>(cw);
    hdr[2] = static_cast<uint32_t>(ch);
    hdr[3] = frame;
    // Populate slot 0 only before atomic rename (cuts synchronous boot write in half);
    // slot 1 is mirrored right after publishing HK_TFLAG_READY while active_slot remains 0.
    std::memcpy(static_cast<uint8_t *>(m) + 16, pixels, slotBytes);
    ::munmap(m, totalBytes);
    if (::rename(tmpPath.c_str(), fbPath) != 0) { ::unlink(tmpPath.c_str()); return false; }
    return true;
}

static void copyDirtyRectsBetweenSlots(uint32_t *dst, const uint32_t *src, int cw, int ch,
                                       const std::vector<DirtyBox> &rects)
{
    for (size_t k = 0; k < rects.size(); ++k) {
        const DirtyBox &b = rects[k];
        const int x0 = std::max(0, b.x);
        const int y0 = std::max(0, b.y);
        const int x1 = std::min(cw, b.x + b.w);
        const int y1 = std::min(ch, b.y + b.h);
        if (x0 >= x1 || y0 >= y1) continue;
        if (x0 == 0 && x1 == cw) {
            std::memcpy(dst + static_cast<size_t>(y0) * cw,
                        src + static_cast<size_t>(y0) * cw,
                        static_cast<size_t>(y1 - y0) * static_cast<size_t>(cw) * 4u);
        } else {
            const size_t rowBytes = static_cast<size_t>(x1 - x0) * 4u;
            for (int y = y0; y < y1; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * cw + x0,
                            src + static_cast<size_t>(y) * cw + x0, rowBytes);
            }
        }
    }
}

static void installNoRestartSig(int sig, void (*fn)(int))
{
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = 0; // Deliberately NO SA_RESTART so SIGUSR1 interrupts poll() in < 1 ms.
    sigemptyset(&sa.sa_mask);
    ::sigaction(sig, &sa, nullptr);
}

static void themeLogConsole(const char *line)
{
    std::fprintf(stderr, "%s\n", line);
    std::fflush(stderr);
    int cfd = ::open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (cfd >= 0) {
        if (::write(cfd, line, std::strlen(line)) < 0) {}
        if (::write(cfd, "\n", 1) < 0) {}
        ::close(cfd);
    }
}

} // namespace
} // namespace hk_theme

extern "C" int hk_theme_validate_dir(const char *theme_dir, char *err_buf, size_t err_cap)
{
    if (!theme_dir || !theme_dir[0]) {
        if (err_buf && err_cap) std::snprintf(err_buf, err_cap, "empty theme_dir");
        return 1;
    }
    hk_theme::ThemeRenderer r;
    std::string err;
    if (!r.loadThemeDir(theme_dir, err)) {
        if (err_buf && err_cap) std::snprintf(err_buf, err_cap, "%s", err.c_str());
        return 2;
    }
    return 0;
}

extern "C" int hk_theme_main(int argc, char **argv)
{
    const char *themeDir    = nullptr;
    const char *bridgePath  = HK_BRIDGE_SHM_PATH;
    const char *vehPath     = HK_VEHICLE_SHM_PATH;
    const char *purserPath  = hk_telem::kPurserShmPath;
    const char *homeCtxPath = HK_HOME_CTX_SHM_PATH;
    const char *fbPath      = HK_THEME_FB_PATH;
    const char *dirtyPath   = HK_THEME_DIRTY_PATH;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--theme") == 0 && i + 1 < argc) themeDir = argv[++i];
        else if (std::strcmp(argv[i], "--bridge-shm") == 0 && i + 1 < argc) bridgePath = argv[++i];
        else if (std::strcmp(argv[i], "--veh-shm") == 0 && i + 1 < argc) vehPath = argv[++i];
        else if (std::strcmp(argv[i], "--purser-shm") == 0 && i + 1 < argc) purserPath = argv[++i];
        else if (std::strcmp(argv[i], "--home-ctx") == 0 && i + 1 < argc) homeCtxPath = argv[++i];
        else if (std::strcmp(argv[i], "--fb") == 0 && i + 1 < argc) fbPath = argv[++i];
        else if (std::strcmp(argv[i], "--dirty") == 0 && i + 1 < argc) dirtyPath = argv[++i];
        else if (argv[i][0] != '-' && !themeDir) themeDir = argv[i];
    }
    if (!themeDir || !themeDir[0]) {
        std::fprintf(stderr, "usage: hkd --theme <theme_dir>\n");
        return 2;
    }

    // Temporarily run at nice 0 until frame 1 & startup intro finish, then relax to nice +2.
    ::setpriority(PRIO_PROCESS, 0, 0);
    bool droppedNice = false;
    hk_theme::installNoRestartSig(SIGTERM, hk_theme::themeSigHandler);
    hk_theme::installNoRestartSig(SIGINT,  hk_theme::themeSigHandler);
    hk_theme::installNoRestartSig(SIGHUP,  hk_theme::themeSigHandler);
    hk_theme::installNoRestartSig(SIGUSR1, hk_theme::themeSigHandler);
    std::signal(SIGPIPE, SIG_IGN);

    const uint64_t tBoot0 = hk_monotonic_ms();
    hk_theme::ThemeRenderer renderer;
    std::string err;
    if (!renderer.loadThemeDirFast(themeDir, err)) {
        char buf[320];
        std::snprintf(buf, sizeof(buf), "[HK-THEME] load failed (%s): %s", themeDir, err.c_str());
        hk_theme::themeLogConsole(buf);
        return 3;
    }
    const uint64_t tLoad = hk_monotonic_ms();

    if (renderer.isElfMode()) {
        const std::string execPath = renderer.elfExecPath();
        char *cargv[] = { const_cast<char *>(execPath.c_str()), nullptr };
        hk_close_fds_from(3);
        ::execv(execPath.c_str(), cargv);
        std::fprintf(stderr, "[HK-THEME] execv %s failed errno=%d\n", execPath.c_str(), errno);
        return 127;
    }

    HkBridgeShm *bridge = hk_theme::mapBridgeRw(bridgePath);
    {
        int pfd = ::open(HK_THEME_PID_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (pfd >= 0) {
            char pb[32];
            int pn = std::snprintf(pb, sizeof(pb), "%d\n", static_cast<int>(::getpid()));
            if (pn > 0) { ssize_t w = ::write(pfd, pb, static_cast<size_t>(pn)); (void)w; }
            ::close(pfd);
        }
    }

    hk_telem::Reader telem(vehPath, purserPath, "/tmp/hk-imu-diag.txt", homeCtxPath);
    hk_telem::Snapshot snap{};
    std::vector<hk_theme::DirtyBox> dirty;
    std::vector<hk_theme::DirtyBox> prevDirty;
    bool didRaster = false;
    (void)telem.poll(snap, hk_monotonic_ms());
    renderer.stepFrame(snap, hk_monotonic_ms(), true, didRaster, dirty);
    const uint64_t tFrame1 = hk_monotonic_ms();

    const int cw = renderer.canvasW();
    const int ch = renderer.canvasH();
    if (!hk_theme::writeAtomicFbInitialDouble(fbPath, cw, ch, renderer.pixels(), renderer.frameCounter())) {
        hk_theme::themeLogConsole("[HK-THEME] failed to publish initial fb");
        return 4;
    }
    const uint64_t tFb = hk_monotonic_ms();

    const size_t slotBytes = static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u;
    const size_t fbBytes = 16u + slotBytes * 2u;
    const int fbFd = ::open(fbPath, O_RDWR | O_CLOEXEC);
    uint8_t *fbMap = nullptr;
    uint32_t *slots[2] = { nullptr, nullptr };
    uint8_t activeSlot = 0u;
    if (fbFd >= 0) {
        void *m = ::mmap(nullptr, fbBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fbFd, 0);
        ::close(fbFd);
        if (m != MAP_FAILED) {
            fbMap = static_cast<uint8_t *>(m);
            slots[0] = reinterpret_cast<uint32_t *>(fbMap + 16);
            slots[1] = reinterpret_cast<uint32_t *>(fbMap + 16 + slotBytes);
            renderer.attachExternalFb(slots[0]);
        }
    }
    if (bridge) {
        bridge->theme_fb_write_seq = 0u;
        bridge->theme_fb_active_slot = 0u;
    }

    hk_theme::DirtyShm *dirtyMap = nullptr;
    {
        const int dfd = ::open(dirtyPath, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (dfd >= 0) {
            if (::ftruncate(dfd, sizeof(hk_theme::DirtyShm)) == 0) {
                void *m = ::mmap(nullptr, sizeof(hk_theme::DirtyShm), PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
                if (m != MAP_FAILED) {
                    dirtyMap = static_cast<hk_theme::DirtyShm *>(m);
                    std::memset(dirtyMap, 0, sizeof(*dirtyMap));
                    dirtyMap->magic = hk_theme::kDirtyMagic;
                    dirtyMap->frame = renderer.frameCounter();
                    dirtyMap->flags = 1u;
                }
            }
            ::close(dfd);
        }
    }

    const uint32_t baseFlags = HK_TFLAG_ACTIVE | HK_TFLAG_READY | HK_TFLAG_OPAQUE_FAST_BLIT |
                               HK_TFLAG_DOUBLE_BUF |
                               (renderer.wantsFps60() ? HK_TFLAG_FPS60 : 0u) |
                               (renderer.wantsCustomTabBar() ? HK_TFLAG_CUSTOM_TAB_BAR : 0u) |
                               ((ch == hk_theme::kMaxCanvasH) ? HK_TFLAG_FULLSCREEN_600 : 0u) |
                               (renderer.wantsKeepOnTabs() ? HK_TFLAG_KEEP_ON_TABS : 0u) |
                               (renderer.wantsChargingView() ? HK_TFLAG_HAS_CHARGING : 0u);
    const uint32_t activeMs  = renderer.wantsFps60() ? 33u : 50u;
    hk_theme::publishBridgeTheme(bridge, renderer, baseFlags, activeMs);
    {
        char msg[384];
        std::snprintf(msg, sizeof(msg),
            "[HK-THEME] ready id=%s pid=%d ft=%s font=%s png=%s canvas=%dx%d mask=0x%x keep_tabs=%d dblbuf=1 boot_ms=(load=%llu f1=%llu fb=%llu total=%llu)",
            renderer.themeId().c_str(), static_cast<int>(::getpid()),
            renderer.freetypeLoaded() ? "ok" : "fallback",
            renderer.loadedFontPath().empty() ? "builtin" : renderer.loadedFontPath().c_str(),
            renderer.pngLoaded() ? "ok" : "none",
            cw, ch, renderer.statusLayerMask(), renderer.wantsKeepOnTabs() ? 1 : 0,
            static_cast<unsigned long long>(tLoad - tBoot0),
            static_cast<unsigned long long>(tFrame1 - tLoad),
            static_cast<unsigned long long>(tFb - tFrame1),
            static_cast<unsigned long long>(tFb - tBoot0));
        hk_theme::themeLogConsole(msg);
    }

    // Mirror slot 1 and finish deferred non-Home PNG + CJK/charging glyph prewarm AFTER frame 1 is live.
    if (slots[0] && slots[1]) {
        std::memcpy(slots[1], slots[0], slotBytes);
    }
    const uint64_t tPre0 = hk_monotonic_ms();
    renderer.finishDeferredPrewarm();
#ifdef __GLIBC__
    ::malloc_trim(0);
#endif
    {
        char pmsg[128];
        std::snprintf(pmsg, sizeof(pmsg), "[HK-THEME] deferred_prewarm=%llums",
                      static_cast<unsigned long long>(hk_monotonic_ms() - tPre0));
        hk_theme::themeLogConsole(pmsg);
    }
    if (!renderer.isIntroActive() && !droppedNice) {
        ::setpriority(PRIO_PROCESS, 0, 2);
        droppedNice = true;
    }

    int idleTicks = 0;
    uint64_t nextTickMs = hk_monotonic_ms();
    // Ultra-lightweight 0.5 Hz /proc system monitor (only active when theme binds "sys.*")
    const bool useSysStats = renderer.wantsSysStats();
    uint64_t lastSysMs = 0;
#ifdef __linux__
    uint64_t prevCpuTot = 0, prevCpuIdle = 0;
#endif
    uint8_t sysValid = 0u;
    float sysCpu = 0.0f, sysMem = 0.0f, sysRss = 0.0f;
    auto sampleSysStats = [&](uint64_t now) {
        if (!useSysStats) return;
        if (lastSysMs != 0 && now < lastSysMs + 2000ULL) return;
        lastSysMs = now;
#ifdef __linux__
        FILE *fs = std::fopen("/proc/stat", "r");
        if (fs) {
            unsigned long long u=0, n=0, sy=0, id=0, io=0, ir=0, so=0;
            if (std::fscanf(fs, "cpu %llu %llu %llu %llu %llu %llu %llu", &u, &n, &sy, &id, &io, &ir, &so) >= 4) {
                const uint64_t idle = static_cast<uint64_t>(id + io);
                const uint64_t tot  = static_cast<uint64_t>(u + n + sy + id + io + ir + so);
                if (prevCpuTot > 0 && tot > prevCpuTot) {
                    const double dt = static_cast<double>(tot - prevCpuTot);
                    const double di = static_cast<double>(idle >= prevCpuIdle ? idle - prevCpuIdle : 0);
                    sysCpu = static_cast<float>(std::max(0.0, std::min(100.0, (dt - di) * 100.0 / dt)));
                    sysValid = 1u;
                }
                prevCpuTot = tot;
                prevCpuIdle = idle;
            }
            std::fclose(fs);
        }
        FILE *fm = std::fopen("/proc/meminfo", "r");
        if (fm) {
            char line[128];
            unsigned long long mTot = 0, mAvail = 0, mFree = 0, mBuf = 0, mCache = 0;
            while (std::fgets(line, sizeof(line), fm)) {
                if (std::sscanf(line, "MemTotal: %llu kB", &mTot) == 1) continue;
                if (std::sscanf(line, "MemAvailable: %llu kB", &mAvail) == 1) continue;
                if (std::sscanf(line, "MemFree: %llu kB", &mFree) == 1) continue;
                if (std::sscanf(line, "Buffers: %llu kB", &mBuf) == 1) continue;
                if (std::sscanf(line, "Cached: %llu kB", &mCache) == 1) continue;
            }
            std::fclose(fm);
            if (mTot > 0) {
                const unsigned long long avail = (mAvail > 0) ? mAvail : std::min(mTot, mFree + mBuf + mCache);
                sysMem = static_cast<float>(std::max(0.0, std::min(100.0, static_cast<double>(mTot - avail) * 100.0 / static_cast<double>(mTot))));
                sysValid = 1u;
            }
        }
        FILE *fp = std::fopen("/proc/self/statm", "r");
        if (fp) {
            unsigned long vsize = 0, rssPages = 0;
            if (std::fscanf(fp, "%lu %lu", &vsize, &rssPages) == 2) {
                const long pg = ::sysconf(_SC_PAGESIZE);
                if (pg > 0) sysRss = static_cast<float>(static_cast<double>(rssPages) * static_cast<double>(pg) / (1024.0 * 1024.0));
            }
            std::fclose(fp);
        }
#endif
    };
    while (!hk_theme::g_themeStop) {
        if (hk_theme::g_themeSuspend) {
            hk_theme::publishBridgeTheme(bridge, renderer, baseFlags | HK_TFLAG_SUSPENDED, 100u);
            while (hk_theme::g_themeSuspend && !hk_theme::g_themeStop) {
                ::poll(nullptr, 0, 250);
                if (bridge) bridge->theme_heartbeat_ms = hk_monotonic_ms();
            }
            if (hk_theme::g_themeStop) break;
            idleTicks = 0;
            nextTickMs = hk_monotonic_ms();
            hk_theme::publishBridgeTheme(bridge, renderer, baseFlags, activeMs);
        }

        const uint64_t nowMs = hk_monotonic_ms();
        if (bridge) bridge->theme_heartbeat_ms = nowMs;
        (void)telem.poll(snap, nowMs);
        sampleSysStats(nowMs);
        snap.sys_valid = sysValid;
        snap.sys_cpu_pct = sysCpu;
        snap.sys_mem_pct = sysMem;
        snap.sys_rss_mb = sysRss;
        const bool forceFull = (hk_theme::g_themeWake != 0);
        hk_theme::g_themeWake = 0;

        // Ping-pong lock-free double buffer: render into inactive `backSlot` while
        // Launcher reads completed `activeSlot` with zero paint-skips and zero tearing.
        uint8_t backSlot = activeSlot;
        if (fbMap && slots[0] && slots[1]) {
            backSlot = static_cast<uint8_t>(activeSlot ^ 1u);
            if (!forceFull && !prevDirty.empty()) {
                hk_theme::copyDirtyRectsBetweenSlots(slots[backSlot], slots[activeSlot], cw, ch, prevDirty);
                prevDirty.clear();
            }
            renderer.setExternalFbTarget(slots[backSlot]);
        }

        renderer.stepFrame(snap, nowMs, forceFull, didRaster, dirty);
        if (didRaster && fbMap) {
            idleTicks = 0;
            const bool emitFull = forceFull ||
                                  (dirty.size() == 1 && dirty[0].x == 0 && dirty[0].y == 0 &&
                                   dirty[0].w == cw && dirty[0].h == ch) ||
                                  dirty.size() > static_cast<size_t>(hk_theme::kDirtyMaxRects);
            if (emitFull) {
                if (dirtyMap) {
                    dirtyMap->magic = hk_theme::kDirtyMagic;
                    dirtyMap->flags = 1u;
                    dirtyMap->count = 0u;
                    dirtyMap->frame = renderer.frameCounter();
                }
            } else {
                for (size_t i = 0; i < dirty.size(); ++i) {
                    const hk_theme::DirtyBox &b = dirty[i];
                    if (dirtyMap) {
                        dirtyMap->r[i] = { static_cast<uint16_t>(b.x), static_cast<uint16_t>(b.y),
                                           static_cast<uint16_t>(b.w), static_cast<uint16_t>(b.h) };
                    }
                }
                if (dirtyMap) {
                    dirtyMap->magic = hk_theme::kDirtyMagic;
                    dirtyMap->flags = 0u;
                    dirtyMap->count = static_cast<uint32_t>(dirty.size());
                    dirtyMap->frame = renderer.frameCounter();
                }
            }
            __sync_synchronize();
            if (bridge) {
                bridge->theme_fb_active_slot = backSlot;
            }
            __sync_synchronize();
            reinterpret_cast<volatile uint32_t *>(fbMap)[3] = renderer.frameCounter();
            __sync_synchronize();
            activeSlot = backSlot;
            prevDirty = dirty;
        } else {
            ++idleTicks;
        }

        // True monotonic deadline pacing tuned for ARMv7 Cortex-A7 software rendering:
        //  - 100ms (10 FPS) for charging animations & stationary idle
        //  - 33ms  (30 FPS) for intro, card fade, rail slides & active riding damping
        const bool introAnim = renderer.isIntroActive();
        const bool chgAnim   = renderer.isChargingActive();
        const bool cardAnim  = renderer.isCardAnimActive();
        const bool fastAnim  = renderer.isAnimating() && !introAnim && !chgAnim && !cardAnim;
        if (!introAnim && !droppedNice) {
            ::setpriority(PRIO_PROCESS, 0, 2);
            droppedNice = true;
        }
        const uint32_t targetMs = chgAnim ? 100u : ((fastAnim || introAnim || cardAnim) ? 33u : ((idleTicks >= 6) ? 100u : activeMs));
        hk_theme::publishBridgeTheme(bridge, renderer, baseFlags, targetMs);
        const uint64_t afterMs = hk_monotonic_ms();
        nextTickMs += targetMs;
        if (afterMs > nextTickMs + static_cast<uint64_t>(targetMs) * 2ULL) {
            nextTickMs = afterMs + targetMs;
        }
        const int waitMs = (nextTickMs > afterMs) ? static_cast<int>(nextTickMs - afterMs) : 1;
        ::poll(nullptr, 0, waitMs);
    }

    if (bridge) {
        hk_theme::publishBridgeStock(bridge);
        ::munmap(bridge, sizeof(HkBridgeShm));
    }
    if (fbMap) ::munmap(fbMap, fbBytes);
    if (dirtyMap) ::munmap(dirtyMap, sizeof(hk_theme::DirtyShm));
    ::unlink(HK_THEME_PID_PATH);
    return 0;
}
