// Offline host unit tests for Zero-Qt ThemeRenderer, Safety Validator & PART Header (v0.11.6)
#include "hk_anim_apply.hpp"
#include "hk_theme_engine.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static void writeBytes(const std::string &path, const uint8_t *data, size_t len)
{
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    size_t off = 0;
    while (off < len) {
        ssize_t w = ::write(fd, data + off, len - off);
        assert(w > 0);
        off += static_cast<size_t>(w);
    }
    ::close(fd);
}

static void writePpm(const std::string &path, const uint32_t *px, int w, int h)
{
    FILE *fp = std::fopen(path.c_str(), "wb");
    assert(fp != nullptr);
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 3u);
    for (int y = 0; y < h; ++y) {
        const uint32_t *src = px + static_cast<size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = static_cast<uint8_t>((src[x] >> 16) & 0xFFu);
            row[x * 3 + 1] = static_cast<uint8_t>((src[x] >> 8) & 0xFFu);
            row[x * 3 + 2] = static_cast<uint8_t>(src[x] & 0xFFu);
        }
        std::fwrite(row.data(), 1, row.size(), fp);
    }
    std::fclose(fp);
}

static bool copyFile(const std::string &src, const std::string &dst)
{
    int inFd = ::open(src.c_str(), O_RDONLY);
    if (inFd < 0) return false;
    struct stat st{};
    if (::fstat(inFd, &st) != 0 || st.st_size <= 0) { ::close(inFd); return false; }
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < buf.size()) {
        ssize_t r = ::read(inFd, buf.data() + got, buf.size() - got);
        if (r <= 0) { ::close(inFd); return false; }
        got += static_cast<size_t>(r);
    }
    ::close(inFd);
    writeBytes(dst, buf.data(), buf.size());
    return true;
}

static uint32_t pngCrc32(const uint8_t *buf, size_t len)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c ^= buf[i];
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

static void appendBe32(std::vector<uint8_t> &out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

static void appendPngChunk(std::vector<uint8_t> &out, const char type[4], const uint8_t *data, size_t len)
{
    appendBe32(out, static_cast<uint32_t>(len));
    const size_t crcStart = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0) out.insert(out.end(), data, data + len);
    appendBe32(out, pngCrc32(out.data() + crcStart, 4u + len));
}

// Minimal deterministic RGBA PNG writer (single uncompressed DEFLATE block; raw <= 65535 B)
static void writeSolidWhiteRgbaPng(const std::string &path, int w, int h)
{
    const size_t stride = 1u + static_cast<size_t>(w) * 4u;
    const size_t rawLen = stride * static_cast<size_t>(h);
    assert(rawLen <= 65535u);
    std::vector<uint8_t> raw(rawLen, 0xFFu);
    for (int y = 0; y < h; ++y) raw[static_cast<size_t>(y) * stride] = 0x00u; // filter None

    uint32_t s1 = 1u, s2 = 0u;
    for (size_t i = 0; i < rawLen; ++i) {
        s1 = (s1 + raw[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    const uint32_t adler = (s2 << 16) | s1;

    std::vector<uint8_t> zlibBuf;
    zlibBuf.push_back(0x78u);
    zlibBuf.push_back(0x01u);
    zlibBuf.push_back(0x01u); // BFINAL=1, BTYPE=00 (stored)
    const uint16_t ulen = static_cast<uint16_t>(rawLen);
    const uint16_t nlen = static_cast<uint16_t>(~ulen);
    zlibBuf.push_back(static_cast<uint8_t>(ulen & 0xFFu));
    zlibBuf.push_back(static_cast<uint8_t>(ulen >> 8));
    zlibBuf.push_back(static_cast<uint8_t>(nlen & 0xFFu));
    zlibBuf.push_back(static_cast<uint8_t>(nlen >> 8));
    zlibBuf.insert(zlibBuf.end(), raw.begin(), raw.end());
    appendBe32(zlibBuf, adler);

    static const uint8_t kSig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    std::vector<uint8_t> png(kSig, kSig + 8);
    std::vector<uint8_t> ihdr;
    appendBe32(ihdr, static_cast<uint32_t>(w));
    appendBe32(ihdr, static_cast<uint32_t>(h));
    ihdr.push_back(8u); // bit depth
    ihdr.push_back(6u); // RGBA
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    appendPngChunk(png, "IHDR", ihdr.data(), ihdr.size());
    appendPngChunk(png, "IDAT", zlibBuf.data(), zlibBuf.size());
    appendPngChunk(png, "IEND", nullptr, 0);
    writeBytes(path, png.data(), png.size());
}

static uint32_t rgb565RoundTrip(uint32_t argb)
{
    const uint32_t r = (argb >> 16) & 0xFFu;
    const uint32_t g = (argb >> 8) & 0xFFu;
    const uint32_t b = argb & 0xFFu;
    const uint16_t p = static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    const uint32_t r5 = (p >> 11) & 0x1Fu;
    const uint32_t g6 = (p >> 5) & 0x3Fu;
    const uint32_t b5 = p & 0x1Fu;
    return 0xFF000000u |
           (((r5 << 3) | (r5 >> 2)) << 16) |
           (((g6 << 2) | (g6 >> 4)) << 8) |
           ((b5 << 3) | (b5 >> 2));
}

static void writeFile(const std::string &path, const std::string &content)
{
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    ssize_t w = ::write(fd, content.data(), content.size());
    assert(w == (ssize_t)content.size());
    ::close(fd);
}

static size_t countNonBlackPixels(const uint32_t *px, int x0, int y0, int w, int h)
{
    size_t c = 0;
    for (int y = y0; y < y0 + h; ++y) {
        for (int x = x0; x < x0 + w; ++x) {
            if ((px[y * hk_theme::kCanvasW + x] & 0x00FFFFFFu) != 0u) ++c;
        }
    }
    return c;
}

static size_t countDiffInRect(const std::vector<uint32_t> &a, const uint32_t *b, int x0, int y0, int w, int h)
{
    size_t d = 0;
    for (int y = y0; y < y0 + h; ++y) {
        for (int x = x0; x < x0 + w; ++x) {
            const size_t idx = static_cast<size_t>(y) * hk_theme::kCanvasW + static_cast<size_t>(x);
            if (a[idx] != b[idx]) ++d;
        }
    }
    return d;
}

static size_t countDiffPixels(const std::vector<uint32_t> &a, const uint32_t *b, int ch)
{
    const size_t n = static_cast<size_t>(hk_theme::kCanvasW) * static_cast<size_t>(ch);
    size_t d = 0;
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) ++d;
    }
    return d;
}

static void verifyThemeSchema2(const std::string &dir, const std::string &expectedId, int speedX, int speedY, int speedW, int speedH)
{
    hk_theme::ThemeRenderer r;
    std::string err;
    bool ok = r.loadThemeDir(dir, err);
    if (!ok) std::fprintf(stderr, "loadThemeDir(%s) failed: %s\n", dir.c_str(), err.c_str());
    assert(ok);
    assert(r.themeId() == expectedId);
    assert(r.schemaVersion() == 2);
    assert(r.canvasW() == 1024);
    assert(r.canvasH() == 600);
    assert(r.wantsKeepOnTabs());
    assert(r.wantsCustomTabBar());
    assert((r.statusLayerMask() & HK_SLAYER_BATTERY) != 0u);
    assert((r.statusLayerMask() & HK_SLAYER_CLOCK) != 0u);
    assert((r.statusLayerMask() & HK_SLAYER_GEAR) == 0u); // theme-drawn by default
    if (expectedId == "com.harukaze.theme.cf6hva") {
        assert((r.statusLayerMask() & HK_SLAYER_CRUISE) == 0u); // mapped into theme in 1.8.0
    }
    assert(!r.isElfMode());

    hk_telem::Snapshot snap{};
    snap.vehicle_online = true;
    snap.home_toolbar_state = 12; // Home
    snap.home_info_group = 0;
    snap.gear = 0; // P
    snap.ride_mode = 0;
    snap.speed_kmh = 0.0f;
    snap.power_w = 0.0f;
    snap.pack_voltage_v = 78.5f;
    snap.soc_pct = 85.0f;
    snap.imu_online = true;
    snap.imu_calibrated = true;
    snap.imu_roll_deg = 0.0f;
    snap.g_trail_len = 1;
    snap.valid_mask = hk_telem::HAS_VEHICLE | hk_telem::HAS_IMU_ONLINE | hk_telem::HAS_IMU_CAL;

    bool didRaster = false;
    std::vector<hk_theme::DirtyBox> dirty;
    r.stepFrame(snap, 1000, true, didRaster, dirty);
    assert(didRaster);
    // v0.11.6: themes with intro_anim start sweeping in P gear at 60 Hz and settle by t=2200 ms.
    if (r.isAnimating()) {
        assert(r.wantsFps60());
        // Peak sweep mid-intro (~500 ms in) must draw active sweep pixels & keep animating.
        r.stepFrame(snap, 1500, false, didRaster, dirty);
        assert(didRaster);
        assert(r.isAnimating());
        assert(countNonBlackPixels(r.pixels(), 0, 0, 1024, 600) > 1000);
        // After duration_ms, intro settles cleanly to live telemetry.
        r.stepFrame(snap, 2250, false, didRaster, dirty);
        assert(didRaster);
        assert(!r.isAnimating());
    }
    const uint32_t initSettledFrame = r.frameCounter();
    assert(initSettledFrame >= 1);
    assert(countNonBlackPixels(r.pixels(), speedX, speedY, speedW, speedH) > 100);
    // Top Layer-2 status bar band (y=0..60) must remain pure black
    assert(countNonBlackPixels(r.pixels(), 0, 0, 1024, 60) == 0);
    // Bottom Layer-2 status bar band (y=544..600) must remain pure black
    assert(countNonBlackPixels(r.pixels(), 0, 544, 1024, 56) == 0);

    // Idle identical frames -> ZERO rasterization!
    r.stepFrame(snap, 2300, false, didRaster, dirty);
    assert(!didRaster);
    assert(dirty.empty());
    assert(r.frameCounter() == initSettledFrame);

    // Dynamic riding + IMU + TPMS + Purser cell stats
    const size_t pxCount = static_cast<size_t>(1024) * 600;
    std::vector<uint32_t> homeG0(r.pixels(), r.pixels() + pxCount);

    snap.gear = 2; // D
    snap.ride_mode = 1; // SPORT
    snap.ready = true;
    snap.speed_kmh = 68.5f;
    snap.power_w = 4850.0f;
    snap.power_kw = 4.85f;
    snap.pack_current_a = 61.8f;
    snap.imu_roll_deg = 38.5f;
    snap.max_right_lean_deg = 38.5f;
    snap.imu_lon_g = 0.35f;
    snap.imu_lat_g = 0.55f;
    snap.combined_g = 0.65f;
    snap.peak_g = 0.65f;
    snap.g_trail_len = 4;
    snap.g_trail[0] = { 0.35f, 0.55f };
    snap.g_trail[1] = { 0.25f, 0.40f };
    snap.g_trail[2] = { 0.15f, 0.20f };
    snap.g_trail[3] = { 0.05f, 0.05f };
    snap.front_tire_kpa = 230; snap.front_tire_bar = 2.30f; snap.front_tire_c = 28;
    snap.rear_tire_kpa  = 250; snap.rear_tire_bar  = 2.50f; snap.rear_tire_c  = 31;
    snap.ring_head = 4; snap.ring_count = 4;
    snap.power_ring_10w[0] = 100; snap.power_ring_10w[1] = 350;
    snap.power_ring_10w[2] = 485; snap.power_ring_10w[3] = -120;
    snap.cell_max_v = 4.10f; snap.cell_min_v = 4.082f; snap.vdiff_mv = 18.0f;
    snap.valid_mask |= hk_telem::HAS_FRONT_TIRE | hk_telem::HAS_REAR_TIRE |
                       hk_telem::HAS_WAVEFORM_RING | hk_telem::HAS_CELL_STATS;

    r.stepFrame(snap, 1200, false, didRaster, dirty);
    assert(didRaster);
    assert(!dirty.empty());
    uint64_t t = 1250;
    for (int i = 0; i < 20; ++i, t += 50) {
        r.stepFrame(snap, t, false, didRaster, dirty);
    }
    const uint32_t settledFrame = r.frameCounter();
    r.stepFrame(snap, t + 50, false, didRaster, dirty);
    assert(!didRaster);
    assert(r.frameCounter() == settledFrame);
    assert(countDiffPixels(homeG0, r.pixels(), 600) > 2000);

    // CRITICAL v0.11.2 REGRESSION: Sibling-preservation on incremental dirty updates!
    // Updating a SINGLE widget on a conditional card or overlapping region MUST NEVER
    // wipe out unchanged sibling widgets (which happened in v0.11.0/v0.11.1).
    {
        const std::vector<uint32_t> fullSnap(r.pixels(), r.pixels() + pxCount);
        hk_telem::Snapshot oneChange = snap;
        oneChange.pack_current_a = snap.pack_current_a + 12.5f; // changes ONLY current slot!
        r.stepFrame(oneChange, t + 60, false, didRaster, dirty);
        assert(didRaster);
        if (expectedId == "com.harukaze.theme.cf6hva") {
            assert(r.digitFontLoaded());
            // d0_c3_sub changed -> d0_c1 (front tire), d0_c2 (rear tire), d0_c4 (right slot),
            // lean_bar, g_bar, gear_rail, and tick labels MUST remain 100% pixel-identical!
            assert(countDiffInRect(fullSnap, r.pixels(), 86, 434, 212, 76) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 322, 434, 212, 76) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 796, 434, 212, 76) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 224, 270, 234, 28) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 946, 198, 68, 196) == 0);
            // Now change ONLY speed_num (which overlaps power_ribbon bbox) ->
            // lean_bar (224,270,234,28), tick_0 (240,66,36,24), tick_2 (342,66,36,24) MUST stay identical!
            const std::vector<uint32_t> preSpd(r.pixels(), r.pixels() + pxCount);
            oneChange.speed_kmh = 92.0f;
            r.stepFrame(oneChange, t + 90, false, didRaster, dirty);
            assert(didRaster);
            assert(countDiffInRect(preSpd, r.pixels(), 224, 270, 234, 28) == 0);
            assert(countDiffInRect(preSpd, r.pixels(), 240, 66, 36, 24) == 0);
            assert(countDiffInRect(preSpd, r.pixels(), 342, 66, 36, 24) == 0);
            // Verify speed_num actually updated and was NOT wiped out
            assert(countNonBlackPixels(r.pixels(), 468, 186, 452, 166) > 200);
        } else if (expectedId == "com.harukaze.theme.vbox") {
            // vbox v3.3.0: v_g0_1 changed -> left tire cards, bottom trip/odo, gear_badge, status_badge stay identical!
            assert(countDiffInRect(fullSnap, r.pixels(), 74, 140, 136, 98) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 218, 140, 136, 98) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 74, 446, 280, 84) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 490, 398, 104, 62) == 0);
            assert(countDiffInRect(fullSnap, r.pixels(), 368, 472, 348, 56) == 0);
            // Now change ONLY speed_num (372,182,340,176) ->
            // gear_badge (490,398,104,62), top_mode (76,68,154,38), status_badge (368,472,348,56) MUST stay identical!
            const std::vector<uint32_t> preSpd(r.pixels(), r.pixels() + pxCount);
            oneChange.speed_kmh = 95.0f;
            r.stepFrame(oneChange, t + 90, false, didRaster, dirty);
            assert(didRaster);
            assert(countDiffInRect(preSpd, r.pixels(), 490, 398, 104, 62) == 0);
            assert(countDiffInRect(preSpd, r.pixels(), 76, 68, 154, 38) == 0);
            assert(countDiffInRect(preSpd, r.pixels(), 368, 472, 348, 56) == 0);
            // Verify speed_unit "KM/H" (490,360,104,22) is still drawn and NOT wiped out!
            assert(countNonBlackPixels(r.pixels(), 490, 360, 104, 22) > 40);
        }
        // Restore settled state before FN7 tests
        r.stepFrame(snap, t + 95, true, didRaster, dirty);
    }

    // Verify 24/26/30px CJK & degree glyph prewarm (fixes "未播放" -> "???" in Music tab)
    assert(r.hasCachedGlyph(0x672Au, 26) || r.hasCachedGlyph(0x672Au, 24)); // '未'
    assert(r.hasCachedGlyph(0x64ADu, 26) || r.hasCachedGlyph(0x64ADu, 24)); // '播'
    assert(r.hasCachedGlyph(0x653Eu, 26) || r.hasCachedGlyph(0x653Eu, 24)); // '放'
    assert(r.hasCachedGlyph(0x00B0u, 30) || r.hasCachedGlyph(0x00B0u, 28) || r.hasCachedGlyph(0x00B0u, 26)); // '°'
    assert(r.hasCachedGlyph(0x00D7u, 12)); // '×'

    // FN7 info_group switching (0 -> 1 -> 2) changes rendered pixels
    std::vector<uint32_t> settledG0(r.pixels(), r.pixels() + pxCount);
    snap.home_info_group = 1;
    r.stepFrame(snap, t + 100, false, didRaster, dirty);
    assert(didRaster);
    assert(countDiffPixels(settledG0, r.pixels(), 600) > 1000);
    std::vector<uint32_t> settledG1(r.pixels(), r.pixels() + pxCount);
    snap.home_info_group = 2;
    r.stepFrame(snap, t + 150, false, didRaster, dirty);
    assert(didRaster);
    assert(countDiffPixels(settledG1, r.pixels(), 600) > 1000);

    // Tab switching across ALL 5 non-Home tabs: speedometer MUST stay rendered and live!
    const uint8_t nonHomeTabs[] = { 1, 3, 9, 13, 14 }; // cast, phone, music, settings, harukaze
    std::snprintf(snap.music_title, sizeof(snap.music_title), "Night Cruise");
    uint64_t tabT = t + 200;
    std::vector<uint32_t> prevTabFb;
    for (size_t ti = 0; ti < sizeof(nonHomeTabs) / sizeof(nonHomeTabs[0]); ++ti) {
        snap.home_toolbar_state = nonHomeTabs[ti];
        r.stepFrame(snap, tabT, false, didRaster, dirty);
        assert(didRaster);
        {
            size_t dArea = 0;
            for (size_t di = 0; di < dirty.size(); ++di) dArea += static_cast<size_t>(dirty[di].w) * static_cast<size_t>(dirty[di].h);
            assert(dArea > 0 && dArea < (1024u * 600u));
        }
        // Speedometer box MUST remain visibly rendered on EVERY tab!
        assert(countNonBlackPixels(r.pixels(), speedX, speedY, speedW, speedH) > 150);
        if (!prevTabFb.empty()) {
            assert(countDiffPixels(prevTabFb, r.pixels(), 600) > 500);
        }
        prevTabFb.assign(r.pixels(), r.pixels() + pxCount);

        // On Music (9) and Settings (13), live speed change (0 -> 88 km/h) MUST redraw speed box!
        if (nonHomeTabs[ti] == 9 || nonHomeTabs[ti] == 13) {
            hk_telem::Snapshot sp0 = snap;
            sp0.speed_kmh = 0.0f;
            for (int k = 0; k < 20; ++k, tabT += 50) r.stepFrame(sp0, tabT, false, didRaster, dirty);
            std::vector<uint32_t> atZero(r.pixels(), r.pixels() + pxCount);
            hk_telem::Snapshot sp88 = snap;
            sp88.speed_kmh = 88.0f;
            for (int k = 0; k < 20; ++k, tabT += 50) r.stepFrame(sp88, tabT, false, didRaster, dirty);
            assert(countDiffInRect(atZero, r.pixels(), speedX, speedY, speedW, speedH) > 150);
            // Restore baseline speed for next tab
            for (int k = 0; k < 20; ++k, tabT += 50) r.stepFrame(snap, tabT, false, didRaster, dirty);
            prevTabFb.assign(r.pixels(), r.pixels() + pxCount);
        } else {
            tabT += 50;
        }
    }
}

int main()
{
    // 1. Built-in schema-2 1024x600 themes
    verifyThemeSchema2("HaruKaze/themes/vbox", "com.harukaze.theme.vbox", 408, 142, 280, 112);
    verifyThemeSchema2("HaruKaze/themes/cf6hva", "com.harukaze.theme.cf6hva", 468, 186, 452, 166);

    // 2. Legacy schema-1 1024x456 backward compatibility
    const std::string legDir = "/tmp/hk-legacy-s1-test";
    ::mkdir(legDir.c_str(), 0755);
    ::mkdir((legDir + "/home").c_str(), 0755);
    writeFile(legDir + "/theme.json", "{\"schema\":1,\"id\":\"legacy.s1\",\"name\":\"Legacy\",\"version\":\"1.0.0\",\"home_mode\":\"declarative\"}");
    writeFile(legDir + "/home/layout.json",
              "{\"schema\":1,\"widgets\":["
              "{\"type\":\"text\",\"bind\":\"speed.kmh\",\"x\":100,\"y\":100,\"w\":220,\"h\":90,\"font_size\":72},"
              "{\"type\":\"text\",\"bind\":\"drive.gear\",\"x\":360,\"y\":100,\"w\":80,\"h\":80,\"font_size\":56}]}");
    {
        hk_theme::ThemeRenderer leg;
        std::string lerr;
        assert(leg.loadThemeDir(legDir, lerr));
        assert(leg.schemaVersion() == 1);
        assert(leg.canvasH() == 456);
        assert(!leg.wantsKeepOnTabs());
    }
    ::unlink((legDir + "/home/layout.json").c_str());
    ::unlink((legDir + "/theme.json").c_str());
    ::rmdir((legDir + "/home").c_str());
    ::rmdir(legDir.c_str());

    // 3. Safety Validator negative tests + native-gear allowed test
    const std::string badDir = "/tmp/hk-bad-theme-test";
    ::mkdir(badDir.c_str(), 0755);
    ::mkdir((badDir + "/home").c_str(), 0755);
    writeFile(badDir + "/theme.json", "{\"schema\":2,\"id\":\"bad.theme\",\"name\":\"Bad\",\"version\":\"1.0.0\",\"home_mode\":\"declarative\"}");

    // 3a: speed.kmh font_size < 48
    writeFile(badDir + "/home/layout.json",
              "{\"schema\":2,\"widgets\":[{\"type\":\"text\",\"bind\":\"speed.kmh\",\"x\":10,\"y\":10,\"w\":120,\"h\":40,\"font_size\":32},"
              "{\"type\":\"text\",\"bind\":\"drive.gear\",\"x\":200,\"y\":10,\"w\":60,\"h\":60,\"font_size\":52}]}");
    {
        hk_theme::ThemeRenderer bad;
        std::string berr;
        assert(!bad.loadThemeDir(badDir, berr));
        assert(berr.find("E_SAFETY") != std::string::npos);
    }

    // 3b: missing drive.gear when status_layer.gear == "theme" (default)
    writeFile(badDir + "/home/layout.json",
              "{\"schema\":2,\"widgets\":[{\"type\":\"text\",\"bind\":\"speed.kmh\",\"x\":10,\"y\":10,\"w\":200,\"h\":80,\"font_size\":64}]}");
    {
        hk_theme::ThemeRenderer bad;
        std::string berr;
        assert(!bad.loadThemeDir(badDir, berr));
        assert(berr.find("E_SAFETY") != std::string::npos);
    }

    // 3c: missing drive.gear IS ALLOWED when status_layer.gear == "native"
    writeFile(badDir + "/home/layout.json",
              "{\"schema\":2,\"status_layer\":{\"gear\":\"native\"},"
              "\"widgets\":[{\"type\":\"text\",\"bind\":\"speed.kmh\",\"x\":100,\"y\":100,\"w\":200,\"h\":80,\"font_size\":64}]}");
    {
        hk_theme::ThemeRenderer okNat;
        std::string nerr;
        assert(okNat.loadThemeDir(badDir, nerr));
        assert((okNat.statusLayerMask() & HK_SLAYER_GEAR) != 0u);
    }

    // 3d: speed.kmh occluded by later opaque global image
    writeFile(badDir + "/home/layout.json",
              "{\"schema\":2,\"widgets\":["
              "{\"type\":\"text\",\"bind\":\"speed.kmh\",\"x\":100,\"y\":100,\"w\":180,\"h\":80,\"font_size\":64},"
              "{\"type\":\"text\",\"bind\":\"drive.gear\",\"x\":300,\"y\":100,\"w\":80,\"h\":80,\"font_size\":54},"
              "{\"type\":\"image\",\"x\":50,\"y\":50,\"w\":300,\"h\":200,\"color\":\"#FF000000\"}]}");
    {
        hk_theme::ThemeRenderer bad;
        std::string berr;
        assert(!bad.loadThemeDir(badDir, berr));
        assert(berr.find("E_SAFETY") != std::string::npos);
    }

    // 3e: keep_on_tabs=true with home-only speed.kmh MUST be rejected
    writeFile(badDir + "/home/layout.json",
              "{\"schema\":2,\"keep_on_tabs\":true,\"widgets\":["
              "{\"type\":\"text\",\"bind\":\"speed.kmh\",\"visible_tabs\":[\"home\"],\"x\":100,\"y\":100,\"w\":180,\"h\":80,\"font_size\":64},"
              "{\"type\":\"text\",\"bind\":\"drive.gear\",\"x\":300,\"y\":100,\"w\":80,\"h\":80,\"font_size\":54}]}");
    {
        hk_theme::ThemeRenderer bad;
        std::string berr;
        assert(!bad.loadThemeDir(badDir, berr));
        assert(berr.find("E_SAFETY") != std::string::npos);
    }

    ::unlink((badDir + "/home/layout.json").c_str());
    ::unlink((badDir + "/theme.json").c_str());
    ::rmdir((badDir + "/home").c_str());
    ::rmdir(badDir.c_str());

    // 4. v0.11.4 Enhancements: digit_font, drawMaskedRibbon (transparent empty + segmented redline),
    //    minimal_bar (lean_gauge + g_ball), and PART header exact factory parity
    {
        const std::string tDir = "/tmp/hk-v0114-test";
        ::mkdir(tDir.c_str(), 0755);
        ::mkdir((tDir + "/home").c_str(), 0755);
        writeFile(tDir + "/theme.json",
                  "{\"schema\":2,\"id\":\"test.v0114\",\"name\":\"V0114\",\"version\":\"1.0.0\",\"home_mode\":\"declarative\"}");
        writeSolidWhiteRgbaPng(tDir + "/home/ribbon_mask.png", 200, 20);

        const std::string baseLayoutHead =
            "\"schema\":2,\"canvas_h\":600,\"background\":\"#112233\",\"top_fade_px\":0,\"bottom_fade_px\":0,"
            "\"keep_on_tabs\":false,\"widgets\":["
            "{\"id\":\"ribbon\",\"type\":\"bar\",\"bind\":\"battery.power_w\",\"src\":\"home/ribbon_mask.png\","
            "\"bidirectional\":true,\"peak_hold\":true,\"x\":100,\"y\":100,\"w\":200,\"h\":20,"
            "\"min\":-4000,\"zero\":0,\"max\":15000,\"zero_frac\":0.2,\"crit_val\":12000,"
            "\"color\":\"#029BB4\",\"color_neg\":\"#00E5A0\",\"color_crit\":\"#FF2438\",\"bg_color\":\"#00000000\"},"
            "{\"id\":\"speed\",\"type\":\"text\",\"bind\":\"speed.kmh\",\"fmt\":\"%.0f\",\"font\":\"digit\","
            "\"x\":400,\"y\":160,\"w\":220,\"h\":100,\"font_size\":84,\"align\":\"right\",\"color\":\"#FFFFFF\"},"
            "{\"id\":\"static_tick\",\"type\":\"text\",\"label\":\"15\",\"font\":\"digit\","
            "\"x\":320,\"y\":100,\"w\":40,\"h\":20,\"font_size\":16,\"align\":\"center\",\"color\":\"#FF2438\"},"
            "{\"id\":\"gear\",\"type\":\"gear_rail\",\"orientation\":\"v\",\"font\":\"digit\","
            "\"x\":860,\"y\":160,\"w\":72,\"h\":180,\"font_size\":48,\"color\":\"#00E5A0\"},"
            "{\"id\":\"mode\",\"type\":\"state_switch\",\"bind\":\"drive.mode\",\"font\":\"digit\","
            "\"x\":400,\"y\":270,\"w\":110,\"h\":32,\"font_size\":18,\"align\":\"center\",\"color\":\"#FFFFFF\",\"bg_color\":\"#162630\","
            "\"cases\":[{\"match\":\"SPORT\",\"text\":\"SPORT\",\"color\":\"#FF5544\",\"bg_color\":\"#301A18\"}]},"
            "{\"id\":\"lean_min\",\"type\":\"lean_gauge\",\"style\":\"minimal_bar\",\"bind\":\"drive.lean_deg\","
            "\"x\":100,\"y\":300,\"w\":220,\"h\":28,\"max\":60,\"warn_deg\":35,\"crit_deg\":45,"
            "\"color\":\"#029BB4\",\"color_warn\":\"#FFB020\",\"color_crit\":\"#FF2438\",\"bg_color\":\"#1B2830\"},"
            "{\"id\":\"g_min\",\"type\":\"g_ball\",\"style\":\"minimal_bar\",\"bind\":\"drive.combined_g\","
            "\"x\":100,\"y\":344,\"w\":220,\"h\":28,\"max_g\":1.0,"
            "\"color\":\"#00E5A0\",\"color_warn\":\"#FFB020\",\"color_crit\":\"#FF2438\",\"bg_color\":\"#1B2830\"}"
            "]";

        // 4a. Missing digit_font & path-traversal guard -> graceful fallback to primary font
        writeFile(tDir + "/home/layout.json", "{\"digit_font\":\"home/nonexistent.ttf\"," + baseLayoutHead + "}");
        std::vector<uint32_t> fallbackFb;
        {
            hk_theme::ThemeRenderer rf;
            std::string ferr;
            assert(rf.loadThemeDir(tDir, ferr));
            assert(!rf.digitFontLoaded());
            assert(rf.pngLoaded());

            hk_telem::Snapshot sn{};
            sn.vehicle_online = true;
            sn.gear = 2; // D
            sn.ride_mode = 1; // SPORT
            sn.speed_kmh = 88.0f;
            sn.power_w = 0.0f;
            sn.imu_online = false;
            bool dr = false;
            std::vector<hk_theme::DirtyBox> d;
            rf.stepFrame(sn, 1000, true, dr, d);
            assert(dr);
            assert(countNonBlackPixels(rf.pixels(), 400, 160, 220, 100) > 100);
            assert(countNonBlackPixels(rf.pixels(), 860, 160, 72, 180) > 50);
            fallbackFb.assign(rf.pixels(), rf.pixels() + static_cast<size_t>(1024) * 600);
        }

        // Path traversal guard ("../...") must be ignored
        writeFile(tDir + "/home/layout.json", "{\"digit_font\":\"../home/digit.ttf\"," + baseLayoutHead + "}");
        {
            hk_theme::ThemeRenderer rTrav;
            std::string terr;
            assert(rTrav.loadThemeDir(tDir, terr));
            assert(!rTrav.digitFontLoaded());
        }

        // 4b. Real digit_font TTF + drawMaskedRibbon + minimal_bar online/offline assertions
        const bool haveHostTtf = copyFile("/System/Library/Fonts/Supplemental/Arial.ttf", tDir + "/home/digit.ttf");
        writeFile(tDir + "/home/layout.json", "{\"digit_font\":\"home/digit.ttf\"," + baseLayoutHead + "}");
        {
            hk_theme::ThemeRenderer r;
            std::string rerr;
            assert(r.loadThemeDir(tDir, rerr));
            assert(r.pngLoaded());
            if (haveHostTtf) {
                assert(r.digitFontLoaded());
                assert(r.loadedDigitFontPath().find("home/digit.ttf") != std::string::npos);
                assert(r.hasCachedDigitGlyph('8', 84));
                assert(r.hasCachedDigitGlyph('1', 16));
                assert(r.hasCachedDigitGlyph('D', 48));
            }

            const uint32_t bgPx = rgb565RoundTrip(0xFF112233u);
            hk_telem::Snapshot sn{};
            sn.vehicle_online = true;
            sn.gear = 2; // D
            sn.ride_mode = 1; // SPORT
            sn.speed_kmh = 88.0f;
            sn.power_w = 0.0f;
            sn.imu_online = false;

            bool dr = false;
            std::vector<hk_theme::DirtyBox> d;
            r.stepFrame(sn, 1000, true, dr, d);
            assert(dr);

            // Real digit_font rendered visibly differently from 5x7 fallback
            if (haveHostTtf) {
                assert(countDiffInRect(fallbackFb, r.pixels(), 400, 160, 220, 100) > 200);
                assert(countDiffInRect(fallbackFb, r.pixels(), 320, 100, 40, 20) > 10);
                assert(countDiffInRect(fallbackFb, r.pixels(), 860, 160, 72, 180) > 50);
            }

            // drawMaskedRibbon at idle (0 W): transparent bgColor (#00000000) preserves bgBuf565!
            // x=100, w=200, zero_frac=0.2 -> zeroX=140, critX=268
            assert(r.pixels()[110 * 1024 + 110] == bgPx); // regen empty untouched
            assert(r.pixels()[110 * 1024 + 200] == bgPx); // main empty untouched
            assert(r.pixels()[110 * 1024 + 285] == bgPx); // redline empty untouched (NOT #3E1820!)

            // minimal_bar offline: track + "--" drawn inside box, zero bleed above/below (no circular backdrop!)
            assert(r.pixels()[314 * 1024 + 120] == 0xFF1B2830u); // lean_min dark track
            assert(r.pixels()[358 * 1024 + 120] == 0xFF1B2830u); // g_min dark track
            assert(r.pixels()[314 * 1024 + 178] == 0xFFBFD4DCu); // lean_min center tick at midX=100+(220-64)/2=178
            for (int x = 100; x < 320; ++x) {
                assert(r.pixels()[296 * 1024 + x] == bgPx); // above lean_min untouched
                assert(r.pixels()[336 * 1024 + x] == bgPx); // between lean_min & g_min untouched
                assert(r.pixels()[376 * 1024 + x] == bgPx); // below g_min untouched
            }
            const std::vector<uint32_t> offlineSnap(r.pixels(), r.pixels() + static_cast<size_t>(1024) * 600);

            // Step to high power (14,000 W > crit_val 12,000 W) + online IMU (lean +24 deg, 0.42 G)
            sn.power_w = 14000.0f;
            sn.imu_online = true;
            sn.imu_calibrated = true;
            sn.imu_roll_deg = 24.0f;
            sn.max_left_lean_deg = 15.0f;
            sn.max_right_lean_deg = 24.0f;
            sn.imu_lon_g = 0.30f;
            sn.imu_lat_g = 0.295f;
            sn.peak_g = 0.65f;
            uint64_t ts = 1050;
            for (int i = 0; i < 30; ++i, ts += 50) r.stepFrame(sn, ts, false, dr, d);

            // Segmented redline check: fillX = 140 + round(160 * 14000/15000) = 289, critX = 268
            assert(r.pixels()[110 * 1024 + 110] == bgPx);        // regen still untouched bg
            assert(r.pixels()[110 * 1024 + 200] == 0xFF029BB4u); // px < critX stays CFMOTO cyan!
            assert(r.pixels()[110 * 1024 + 278] == 0xFFFF2438u); // px >= critX turns colorCrit red!
            assert(r.pixels()[110 * 1024 + 289] == 0xFFFFFFFFu); // peakHold marker crisp white
            assert(r.pixels()[110 * 1024 + 296] == bgPx);        // past fillX & peakX untouched bg

            // minimal_bar online: lean fill cyan right of midX, G fill emerald green, readouts changed
            assert(r.pixels()[314 * 1024 + 195] == 0xFF029BB4u); // lean right-of-center bar fill
            assert(r.pixels()[314 * 1024 + 140] == 0xFF1B2830u); // lean left-of-center still track
            assert(r.pixels()[358 * 1024 + 130] == 0xFF00E5A0u); // g_min active green fill
            assert(r.pixels()[358 * 1024 + 185] == 0xFF1B2830u); // g_min unfilled right track
            assert(r.pixels()[358 * 1024 + 200] == 0xFFFFFFFFu); // g_min peak tick at 0.65G
            assert(countDiffInRect(offlineSnap, r.pixels(), 100, 300, 220, 28) > 100);
            assert(countDiffInRect(offlineSnap, r.pixels(), 100, 344, 220, 28) > 100);

            // Regen check (-3,000 W): fillX = 140 - round(40 * 3000/4000) = 110
            sn.power_w = -3000.0f;
            for (int i = 0; i < 30; ++i, ts += 50) r.stepFrame(sn, ts, false, dr, d);
            assert(r.pixels()[110 * 1024 + 125] == 0xFF00E5A0u); // emerald green regen
            assert(r.pixels()[110 * 1024 + 104] == bgPx);        // unfilled left untouched
            assert(r.pixels()[110 * 1024 + 200] == bgPx);        // unfilled positive untouched
        }

        ::unlink((tDir + "/home/digit.ttf").c_str());
        ::unlink((tDir + "/home/ribbon_mask.png").c_str());
        ::unlink((tDir + "/home/layout.json").c_str());
        ::unlink((tDir + "/theme.json").c_str());
        ::rmdir((tDir + "/home").c_str());
        ::rmdir(tDir.c_str());
    }

    // 5. v0.11.5 Enhancements: WT_TabRail custom icons (tint + icons_active + show_labels=false + traversal guard),
    //    WT_Image tint flag, and signed peak_hold (no positive stray mark during regen)
    {
        const std::string tDir = "/tmp/hk-v0115-test";
        ::mkdir(tDir.c_str(), 0755);
        ::mkdir((tDir + "/home").c_str(), 0755);
        writeFile(tDir + "/theme.json",
                  "{\"schema\":2,\"id\":\"test.v0115\",\"name\":\"经典CF Moto\",\"version\":\"1.0.0\",\"home_mode\":\"declarative\"}");
        writeSolidWhiteRgbaPng(tDir + "/home/ic_mono.png", 32, 32);
        writeSolidWhiteRgbaPng(tDir + "/home/ic_act.png", 32, 32);

        writeFile(tDir + "/home/layout.json",
                  "{\"schema\":2,\"canvas_h\":600,\"background\":\"#000000\",\"top_fade_px\":0,\"bottom_fade_px\":0,"
                  "\"keep_on_tabs\":true,\"widgets\":["
                  "{\"id\":\"rail\",\"type\":\"tab_rail\",\"orientation\":\"v\",\"show_labels\":false,"
                  "\"x\":4,\"y\":120,\"w\":64,\"h\":360,\"icon_size\":24,"
                  "\"color\":\"#00D4FF\",\"color_neg\":\"#667788\",\"bg_color\":\"#88112233\",\"border_color\":\"#FF00D4FF\","
                  "\"rail_bg\":\"#00000000\","
                  "\"icons\":{\"home\":\"home/ic_mono.png\",\"music\":\"home/ic_mono.png\",\"settings\":\"../escape.png\"},"
                  "\"icons_active\":{\"home\":\"home/ic_act.png\"}},"
                  "{\"id\":\"tint_ic\",\"type\":\"image\",\"src\":\"home/ic_mono.png\",\"tint\":true,"
                  "\"x\":120,\"y\":120,\"w\":24,\"h\":24,\"color\":\"#FF00E5A0\"},"
                  "{\"id\":\"ribbon\",\"type\":\"bar\",\"bind\":\"battery.power_w\",\"src\":\"home/ic_mono.png\","
                  "\"bidirectional\":true,\"peak_hold\":true,\"x\":200,\"y\":100,\"w\":200,\"h\":20,"
                  "\"min\":-4000,\"zero\":0,\"max\":15000,\"zero_frac\":0.2,\"crit_val\":12000,"
                  "\"color\":\"#029BB4\",\"color_neg\":\"#00E5A0\",\"color_crit\":\"#FF2438\",\"bg_color\":\"#00000000\"},"
                  "{\"id\":\"speed\",\"type\":\"text\",\"bind\":\"speed.kmh\",\"fmt\":\"%.0f\","
                  "\"x\":400,\"y\":160,\"w\":220,\"h\":100,\"font_size\":84,\"align\":\"right\",\"color\":\"#FFFFFF\"},"
                  "{\"id\":\"gear\",\"type\":\"gear_rail\",\"orientation\":\"v\","
                  "\"x\":860,\"y\":160,\"w\":72,\"h\":180,\"font_size\":48,\"color\":\"#00E5A0\"}"
                  "]}");
        {
            hk_theme::ThemeRenderer r;
            std::string rerr;
            assert(r.loadThemeDir(tDir, rerr));
            assert(r.wantsCustomTabBar());
            assert(r.wantsKeepOnTabs());

            hk_telem::Snapshot sn{};
            sn.vehicle_online = true;
            sn.home_toolbar_state = 12; // home (idx 3) -> icons_active (pure white)
            sn.power_w = -3000.0f;      // regen straight from 0 -> MUST NOT draw white positive peak!
            sn.speed_kmh = 0.0f;
            sn.gear = 0;

            bool dr = false;
            std::vector<hk_theme::DirtyBox> d;
            r.stepFrame(sn, 1000, true, dr, d);
            assert(dr);

            // Active home icon center (idx 3, step=60, ry=120+180+2=302, rh=56, icx=36, icy=330) -> solid white from ic_act.png
            assert(r.pixels()[330 * 1024 + 36] == 0xFFFFFFFFu);
            // Inactive music icon center (idx 2, ry=120+120+2=242, rh=56, icx=36, icy=270) -> tinted #667788 from ic_mono.png
            assert(r.pixels()[270 * 1024 + 36] == rgb565RoundTrip(0xFF667788u) || r.pixels()[270 * 1024 + 36] == 0xFF667788u);
            // WT_Image tint=true: solid white PNG tinted to #00E5A0
            assert(r.pixels()[132 * 1024 + 132] == rgb565RoundTrip(0xFF00E5A0u) || r.pixels()[132 * 1024 + 132] == 0xFF00E5A0u);

            // Signed peak_hold during pure regen: run 10 frames at -3000 W (zeroX=240, fillX=210)
            uint64_t ts = 1050;
            for (int i = 0; i < 10; ++i, ts += 50) r.stepFrame(sn, ts, false, dr, d);
            // Check positive side (x=245..399) has ZERO stray white peak pixels!
            for (int x = 245; x < 400; ++x) {
                assert(r.pixels()[110 * 1024 + x] == 0xFF000000u);
            }
            // Check negative side has emerald regen fill
            assert(r.pixels()[110 * 1024 + 225] == 0xFF00E5A0u);

            // Switch to music (idx 2): 60 Hz pill slide starts animating, settles cleanly within 400 ms
            sn.home_toolbar_state = 9;
            r.stepFrame(sn, ts + 50, false, dr, d);
            assert(dr);
            assert(r.isAnimating());
            uint64_t slideT = ts + 66;
            for (int k = 0; k < 25; ++k, slideT += 16) {
                r.stepFrame(sn, slideT, false, dr, d);
            }
            assert(!r.isAnimating());
            assert(r.pixels()[270 * 1024 + 36] == 0xFF00D4FFu);
            assert(r.pixels()[330 * 1024 + 36] == 0xFF667788u);
            // Check transparent rail_bg keeps #000000 pure black outside icons & active pill (e.g., x=4,y=120)
            assert(r.pixels()[120 * 1024 + 4] == 0xFF000000u);
        }
        ::unlink((tDir + "/home/ic_act.png").c_str());
        ::unlink((tDir + "/home/ic_mono.png").c_str());
        ::unlink((tDir + "/home/layout.json").c_str());
        ::unlink((tDir + "/theme.json").c_str());
        ::rmdir((tDir + "/home").c_str());
        ::rmdir(tDir.c_str());
    }

    // 6. Real-hardware PART container 48-byte header exact parity (AE5i & AE7 factory hex)
    {
        uint8_t hdr48[48];
        assert(hk_anim_build_part_header(55900u, hdr48) == 0);
        char hex[97];
        static const char *kHex = "0123456789abcdef";
        for (int i = 0; i < 48; ++i) {
            hex[i * 2]     = kHex[hdr48[i] >> 4];
            hex[i * 2 + 1] = kHex[hdr48[i] & 0x0Fu];
        }
        hex[96] = '\0';
        const char *kExpected =
            "5041525490da000010000000200000006c6f676f2e6d6b76000000000000000000000000000000005cda000030000000";
        if (std::strcmp(hex, kExpected) != 0) {
            std::fprintf(stderr, "PART header mismatch:\n  got:  %s\n  want: %s\n", hex, kExpected);
        }
        assert(std::strcmp(hex, kExpected) == 0);
        assert(hk_anim_build_part_header(0u, hdr48) != 0);
        assert(hk_anim_build_part_header(56272u, hdr48) == 0);
        assert(hk_anim_build_part_header(56273u, hdr48) != 0);
    }

    // 7. Validate generated seamless one-take boot.mkv & IPPP shutdown.h264 against exact C++ MTD gates
    {
        const char *themes[2] = { "HaruKaze/themes/cf6hva", "HaruKaze/themes/vbox" };
        for (int i = 0; i < 2; ++i) {
            char err[256] = {};
            const std::string boot = std::string(themes[i]) + "/anim/boot.mkv";
            const std::string shut = std::string(themes[i]) + "/anim/shutdown.h264";
            if (hk_anim_validate_boot_mkv(boot.c_str(), err, sizeof(err)) != 0) {
                std::fprintf(stderr, "boot.mkv validation failed (%s): %s\n", boot.c_str(), err);
                assert(false);
            }
            if (hk_anim_validate_shutdown_h264(shut.c_str(), err, sizeof(err)) != 0) {
                std::fprintf(stderr, "shutdown.h264 validation failed (%s): %s\n", shut.c_str(), err);
                assert(false);
            }
            // Riding guard aborts intro_anim immediately on gear != 0
            hk_theme::ThemeRenderer rg;
            std::string lerr;
            assert(rg.loadThemeDir(themes[i], lerr));
            assert(rg.wantsFps60());
            hk_telem::Snapshot moving{};
            moving.vehicle_online = true;
            moving.gear = 2;
            moving.speed_kmh = 18.0f;
            bool dr = false;
            std::vector<hk_theme::DirtyBox> d;
            rg.stepFrame(moving, 1000, true, dr, d);
            assert(!rg.isAnimating());
        }
    }

    // 8. v0.11.8: partial-dirty tab/FN7 switching, call_log stays themed, charging views,
    //    and declarative home/settings.json customization overrides
    {
        const char *fullThemes[2] = { "HaruKaze/themes/cf6hva", "HaruKaze/themes/vbox" };
        const size_t fullArea = 1024u * 600u;
        for (int ti = 0; ti < 2; ++ti) {
            hk_theme::ThemeRenderer r;
            std::string lerr;
            assert(r.loadThemeDir(fullThemes[ti], lerr));
            assert(r.wantsChargingView());
            assert(r.wantsKeepOnTabs());

            hk_telem::Snapshot sn{};
            sn.vehicle_online = true;
            sn.gear = 2;
            sn.speed_kmh = 46.0f;
            sn.power_w = 2400.0f;
            sn.power_kw = 2.4f;
            sn.soc_pct = 78.0f;
            sn.pack_voltage_v = 74.2f;
            sn.pack_current_a = 18.5f;
            sn.est_range_km = 68.0f;
            sn.home_toolbar_state = 12u; // home
            sn.home_info_group = 0u;
            bool dr = false;
            std::vector<hk_theme::DirtyBox> dirty;
            r.stepFrame(sn, 1000, true, dr, dirty);
            assert(dr);

            // Switch home -> music: MUST be partial (strictly < 60% of 1024x600!)
            sn.home_toolbar_state = 9u;
            r.stepFrame(sn, 1033, false, dr, dirty);
            assert(dr);
            size_t dArea = 0;
            for (size_t k = 0; k < dirty.size(); ++k) {
                std::fprintf(stderr, "[DIRTY ti=%d h->m] %d,%d %dx%d\n", ti, dirty[k].x, dirty[k].y, dirty[k].w, dirty[k].h);
                dArea += static_cast<size_t>(dirty[k].w) * static_cast<size_t>(dirty[k].h);
            }
            std::fprintf(stderr, "[DIRTY ti=%d h->m] total=%zu / %zu (%.1f%%)\n", ti, dArea, fullArea, 100.0 * dArea / fullArea);
            assert(dArea > 0 && dArea < (fullArea * 6u) / 10u);

            // Switch music -> call_log (tb==4): MUST remain themed & partial!
            sn.home_toolbar_state = 4u;
            r.stepFrame(sn, 1066, false, dr, dirty);
            assert(dr);
            dArea = 0;
            for (size_t k = 0; k < dirty.size(); ++k) dArea += static_cast<size_t>(dirty[k].w) * static_cast<size_t>(dirty[k].h);
            assert(dArea > 0 && dArea < (fullArea * 6u) / 10u);
            if (ti == 0) {
                writePpm("/tmp/hk-v0118-cf6hva-calllog.ppm", r.pixels(), 1024, 600);
            }

            // Return to home & test FN7 group switch 0 -> 1 -> 2 (MUST be partial!)
            sn.home_toolbar_state = 12u;
            r.stepFrame(sn, 1100, false, dr, dirty);
            assert(dr);
            std::vector<uint32_t> g0Fb(r.pixels(), r.pixels() + fullArea);
            if (ti == 0) writePpm("/tmp/hk-v0118-cf6hva-home.ppm", r.pixels(), 1024, 600);

            sn.home_info_group = 1u;
            r.stepFrame(sn, 1133, false, dr, dirty);
            assert(dr);
            dArea = 0;
            for (size_t k = 0; k < dirty.size(); ++k) dArea += static_cast<size_t>(dirty[k].w) * static_cast<size_t>(dirty[k].h);
            assert(dArea > 0 && dArea < (fullArea * 5u) / 10u);
            assert(countDiffInRect(g0Fb, r.pixels(), 0, 0, 1024, 600) > 100);

            sn.home_info_group = 2u;
            r.stepFrame(sn, 1166, false, dr, dirty);
            assert(dr);

            // Dedicated charging view via home_charge_widget=1 (no BLE/Purser dependency!)
            sn.gear = 0;
            sn.speed_kmh = 0.0f;
            sn.power_w = -1240.0f;
            sn.power_kw = -1.24f;
            sn.charge_power_w = 1240.0f;
            sn.pack_current_a = -16.7f;
            sn.has_charge_remain = 1u;
            sn.charge_remain_min = 85u; // 1h 25m
            sn.home_charge_widget = 1u;
            sn.home_lang_en = 0u;
            r.stepFrame(sn, 1500, false, dr, dirty);
            assert(dr);
            assert(r.isChargingActive());
            assert(r.isAnimating());
            assert(countNonBlackPixels(r.pixels(), 100, 100, 824, 420) > 2000);
            if (ti == 0) writePpm("/tmp/hk-v0119-cf6hva-charge-zh.ppm", r.pixels(), 1024, 600);
            else writePpm("/tmp/hk-v0119-vbox-charge-zh.ppm", r.pixels(), 1024, 600);

            // English charging view + live lang switch pixel delta
            std::vector<uint32_t> chgZh(r.pixels(), r.pixels() + fullArea);
            sn.home_lang_en = 1u;
            r.stepFrame(sn, 1650, false, dr, dirty);
            assert(dr);
            assert(countDiffInRect(chgZh, r.pixels(), 0, 0, 1024, 600) > 200);
            if (ti == 0) writePpm("/tmp/hk-v0119-cf6hva-charge-en.ppm", r.pixels(), 1024, 600);
            else writePpm("/tmp/hk-v0119-vbox-charge-en.ppm", r.pixels(), 1024, 600);

            // Leaving charging restores Home immediately (still English -> verify live zh->en switch!)
            sn.home_charge_widget = 0u;
            sn.power_w = 0.0f;
            sn.power_kw = 0.0f;
            sn.home_info_group = 1u;
            r.stepFrame(sn, 1800, false, dr, dirty);
            assert(dr);
            assert(!r.isChargingActive());
            std::vector<uint32_t> enG1(r.pixels(), r.pixels() + fullArea);
            sn.home_lang_en = 0u;
            r.stepFrame(sn, 1850, false, dr, dirty);
            assert(dr);
            assert(countDiffInRect(enG1, r.pixels(), 0, 0, 1024, 600) > 50);

            if (ti == 0) {
                sn.home_lang_en = 1u;
                sn.home_toolbar_state = 8u; // call_log branch 2 (tb==8) in English
                sn.phone_connected = 1u;
                r.stepFrame(sn, 1900, false, dr, dirty);
                assert(dr);
                writePpm("/tmp/hk-v01111-cf6hva-calllog-tb8.ppm", r.pixels(), 1024, 600);
                sn.home_lang_en = 0u;
                sn.home_toolbar_state = 12u;
                sn.home_info_group = 0u;
                sn.gear = 2;
                sn.speed_kmh = 68.0f;
                sn.power_w = 4800.0f;
                sn.power_kw = 4.8f;
                sn.imu_online = true;
                sn.imu_calibrated = true;
                sn.imu_roll_deg = 24.0f;
                sn.imu_lon_g = 0.25f;
                sn.imu_lat_g = 0.35f;
                sn.combined_g = 0.43f;
                sn.tire_unit = 2u; // kPa
                sn.front_tire_kpa = 220; sn.front_tire_c = 28;
                sn.rear_tire_kpa = 245; sn.rear_tire_c = 31;
                sn.valid_mask |= hk_telem::HAS_FRONT_TIRE | hk_telem::HAS_REAR_TIRE |
                                 hk_telem::HAS_IMU_ONLINE | hk_telem::HAS_IMU_CAL;
                r.stepFrame(sn, 1950, false, dr, dirty);
                assert(dr);
                for (int k = 0; k < 20; ++k) r.stepFrame(sn, 1970 + k * 33, false, dr, dirty);
                // Verify TPMS strip under IMU/G bars actually drew non-black pixels on group 0!
                assert(countNonBlackPixels(r.pixels(), 86, 374, 404, 38) > 1000);
                writePpm("/tmp/hk-v01111-cf6hva-home-tpms-kpa.ppm", r.pixels(), 1024, 600);

                // Bar + F + English preview check
                sn.home_lang_en = 1u;
                sn.tire_unit = 1u; // bar
                sn.temp_f = 1u;    // F
                r.stepFrame(sn, 2700, false, dr, dirty);
                assert(dr);
                writePpm("/tmp/hk-v01111-cf6hva-home-tpms-bar-en.ppm", r.pixels(), 1024, 600);

                // Cast tab QR slot spacing
                sn.home_lang_en = 0u;
                sn.home_toolbar_state = 1u;
                r.stepFrame(sn, 2750, false, dr, dirty);
                assert(dr);
                writePpm("/tmp/hk-v01111-cf6hva-cast.ppm", r.pixels(), 1024, 600);

                // Music tab title + artist + progress bar + timestamps (NO note icon!)
                sn.home_lang_en = 1u;
                sn.home_toolbar_state = 10u;
                sn.music_playing = 1u;
                sn.music_has_time = 1u;
                sn.music_cur_s = 84u;
                sn.music_tot_s = 228u;
                sn.phone_connected = 1u;
                std::snprintf(sn.music_title, sizeof(sn.music_title), "Night Cruise");
                std::snprintf(sn.music_artist, sizeof(sn.music_artist), "ZEEHO Sound");
                r.stepFrame(sn, 2800, false, dr, dirty);
                assert(dr);
                // v0.11.13 / cf6hva 1.9.0: instant zero-lag tab switch (no card fade, no rail slide!)
                assert(!r.isCardAnimActive());
                assert(!r.isAnimating());
                assert(countNonBlackPixels(r.pixels(), 130, 342, 298, 34) > 150);
                assert(countNonBlackPixels(r.pixels(), 130, 378, 298, 24) > 80);
                assert(countNonBlackPixels(r.pixels(), 130, 418, 120, 6) > 300); // progress bar filled
                assert(countNonBlackPixels(r.pixels(), 130, 430, 84, 22) > 40);   // 01:24
                assert(countNonBlackPixels(r.pixels(), 344, 430, 84, 22) > 40);   // 03:48
                writePpm("/tmp/hk-v01112-cf6hva-music.ppm", r.pixels(), 1024, 600);

                // Phone, Settings, HaruKaze redesigned card previews (zh)
                sn.home_lang_en = 0u;
                sn.home_toolbar_state = 3u; // phone
                r.stepFrame(sn, 3000, false, dr, dirty);
                r.stepFrame(sn, 3160, false, dr, dirty);
                writePpm("/tmp/hk-v01112-cf6hva-phone.ppm", r.pixels(), 1024, 600);

                sn.home_toolbar_state = 13u; // settings
                r.stepFrame(sn, 3200, false, dr, dirty);
                r.stepFrame(sn, 3360, false, dr, dirty);
                writePpm("/tmp/hk-v01112-cf6hva-settings.ppm", r.pixels(), 1024, 600);

                sn.home_toolbar_state = 14u; // harukaze
                r.stepFrame(sn, 3400, false, dr, dirty);
                r.stepFrame(sn, 3560, false, dr, dirty);
                writePpm("/tmp/hk-v01112-cf6hva-harukaze.ppm", r.pixels(), 1024, 600);

                // Home with Cruise ON (check badge & cruise speed rendered) + left tab rail check during charging
                sn.home_toolbar_state = 12u;
                sn.home_info_group = 0u;
                sn.cruise = false;
                r.stepFrame(sn, 3600, true, dr, dirty);
                const std::vector<uint32_t> noCruiseFb(r.pixels(), r.pixels() + fullArea);
                sn.cruise = true;
                std::snprintf(sn.cruise_str, sizeof(sn.cruise_str), "45 km/h");
                r.stepFrame(sn, 3650, false, dr, dirty);
                assert(dr);
                assert(countDiffInRect(noCruiseFb, r.pixels(), 526, 352, 216, 28) > 300);
                writePpm("/tmp/hk-v01112-cf6hva-home-cruise.ppm", r.pixels(), 1024, 600);
                // Switching Cruise OFF must cleanly erase badge & speed back to wallpaper
                sn.cruise = false;
                r.stepFrame(sn, 3680, false, dr, dirty);
                assert(dr);
                assert(countDiffInRect(noCruiseFb, r.pixels(), 526, 352, 216, 28) == 0);
                sn.cruise = true;

                // Charging view retains left WT_TabRail icons, throttles to 10 FPS, AND supports switching tabs!
                sn.home_charge_widget = 1u;
                sn.charge_power_w = 1240.0f;
                sn.pack_current_a = -16.7f;
                sn.has_charge_remain = 1u;
                sn.charge_remain_min = 85u;
                r.stepFrame(sn, 3700, false, dr, dirty);
                assert(dr);
                assert(countNonBlackPixels(r.pixels(), 8, 176, 56, 276) > 400);
                writePpm("/tmp/hk-v01113-cf6hva-charge-home.ppm", r.pixels(), 1024, 600);
                // Inside 100 ms throttle window with unchanged state -> zero rasterization!
                r.stepFrame(sn, 3733, false, dr, dirty);
                assert(!dr);
                // After 100 ms -> redraws comet animation cleanly
                r.stepFrame(sn, 3810, false, dr, dirty);
                assert(dr);
                // Switching tab to Music while charging MUST redraw immediately & render Music card!
                sn.home_toolbar_state = 10u;
                sn.home_lang_en = 1u;
                r.stepFrame(sn, 3825, false, dr, dirty);
                assert(dr);
                assert(countNonBlackPixels(r.pixels(), 130, 342, 298, 34) > 150); // music title
                assert(countNonBlackPixels(r.pixels(), 130, 418, 120, 6) > 300);  // music progress
                writePpm("/tmp/hk-v01113-cf6hva-charge-music.ppm", r.pixels(), 1024, 600);
                sn.home_charge_widget = 0u;
                sn.home_toolbar_state = 12u;
                sn.cruise = false;
            }
        }

        // Power redline customization test (8 kW vs 15 kW off)
        {
            const std::string rl8Cfg = "/tmp/hk-v01112-rl8.json";
            writeFile(rl8Cfg, "{\"power_redline_kw\":\"8\",\"intro_anim\":false}");
            hk_theme::ThemeRenderer r8;
            std::string e8;
            assert(r8.loadThemeDirWithConfig("HaruKaze/themes/cf6hva", rl8Cfg, e8));
            hk_telem::Snapshot sn{};
            sn.vehicle_online = true;
            sn.gear = 2;
            sn.speed_kmh = 52.0f;
            sn.power_w = 9500.0f;
            sn.power_kw = 9.5f;
            sn.home_toolbar_state = 12u;
            bool dr = false;
            std::vector<hk_theme::DirtyBox> dirty;
            r8.stepFrame(sn, 1000, true, dr, dirty);
            assert(dr);
            // At 8 kW redline: critX = round(954*(0.1971 + 0.8029*8/15)) = 597 -> screenX = 667
            // Vertical drop tick at screenX=667, y=68+35=103 MUST be red!
            const uint32_t tickPx = r8.pixels()[(68 + 35) * 1024 + (70 + 597)];
            assert(((tickPx >> 16) & 0xFFu) > 200u && ((tickPx >> 8) & 0xFFu) < 80u);
            writePpm("/tmp/hk-v01112-cf6hva-redline8.ppm", r8.pixels(), 1024, 600);
            ::unlink(rl8Cfg.c_str());

            const std::string rl15Cfg = "/tmp/hk-v01112-rl15.json";
            writeFile(rl15Cfg, "{\"power_redline_kw\":\"15\",\"intro_anim\":false}");
            hk_theme::ThemeRenderer r15;
            std::string e15;
            assert(r15.loadThemeDirWithConfig("HaruKaze/themes/cf6hva", rl15Cfg, e15));
            r15.stepFrame(sn, 1000, true, dr, dirty);
            // At 15 kW (redline off): former 12 kW top rail at screenX=70+860=930, y=68+25=93 is NOT red!
            const uint32_t railPx = r15.pixels()[(68 + 25) * 1024 + (70 + 860)];
            assert(((railPx >> 8) & 0xFFu) > 180u);
            ::unlink(rl15Cfg.c_str());
        }

        // Declarative customization override test (theme_cfg JSON)
        const std::string cfgPath = "/tmp/hk-v0118-cfg.json";
        writeFile(cfgPath, "{\"slot_c4\":\"wh_per_km\",\"show_imu_bars\":false,\"charging_anim\":false,\"intro_anim\":false,\"accent_color\":\"#FF3366\"}");
        hk_theme::ThemeRenderer rc;
        std::string cerr;
        assert(rc.loadThemeDirWithConfig("HaruKaze/themes/cf6hva", cfgPath, cerr));
        assert(!rc.wantsChargingView());
        hk_telem::Snapshot sn{};
        sn.vehicle_online = true;
        sn.gear = 0;
        sn.speed_kmh = 0.0f;
        sn.charging = true;
        bool dr = false;
        std::vector<hk_theme::DirtyBox> dirty;
        rc.stepFrame(sn, 1000, true, dr, dirty);
        assert(dr);
        assert(!rc.isChargingActive()); // charging_anim=false disables theme charging screen
        assert(!rc.isAnimating());      // intro_anim=false skips intro
        ::unlink(cfgPath.c_str());

        // Fast boot load + deferred charging prewarm check (v0.11.11)
        hk_theme::ThemeRenderer rf;
        std::string ferr;
        assert(rf.loadThemeDirFast("HaruKaze/themes/cf6hva", ferr));
        hk_telem::Snapshot fsn{};
        fsn.vehicle_online = true;
        fsn.gear = 0;
        fsn.home_toolbar_state = 12u;
        bool fdr = false;
        std::vector<hk_theme::DirtyBox> fdirty;
        rf.stepFrame(fsn, 1000, true, fdr, fdirty);
        assert(fdr);
        assert(rf.isIntroActive());
        rf.finishDeferredPrewarm();
        assert(rf.hasCachedGlyph(0x5145u, 20)); // '充' from deferred charging prewarm
        // Verify deferred non-Home tab PNGs (e.g. tab_settings.png) loaded after prewarm
        fsn.home_toolbar_state = 13u; // settings
        rf.stepFrame(fsn, 2500, false, fdr, fdirty);
        assert(fdr);
        assert(countNonBlackPixels(rf.pixels(), 134, 340, 64, 64) > 400);
    }

    std::printf("PASS test_theme_engine (v0.11.13: instant tabs + chg tab switch/10fps + deferred PNG/CJK + sparsePx + redline)\n");
    return 0;
}
