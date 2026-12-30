#!/usr/bin/env python3
"""Generate assets for HaruKaze built-in schema-2 themes.

Outputs:
  CF6HVA 1.3.0 ("经典CF Moto" — original 8AJ1/6HVA pure black background extended under tab rail):
    - HaruKaze/themes/cf6hva/home/speed_digits.ttf        (wide geometric italicized automotive TTF)
    - HaruKaze/themes/cf6hva/wallpaper/home_bg.png        (1024x600 pure black + subtle 45-deg hatch full-width x=0..1024 + empty tach)
    - HaruKaze/themes/cf6hva/home/power_ribbon.png        (954x236 2x SS curved sweeping band mask)
    - HaruKaze/themes/cf6hva/home/power_scale.png         (954x236 2x SS crisp white/red rails + ticks)
    - HaruKaze/themes/cf6hva/home/bottom_shelf.png        (946x100 2x SS chamfered dark teal-glass shelf on black)
    - HaruKaze/themes/cf6hva/home/icons/ic_lean.png       (32x32 Material Design Icon: two_wheeler_outlined)
    - HaruKaze/themes/cf6hva/home/icons/ic_gforce.png     (32x32 Material Design Icon: gps_fixed_outlined)
    - HaruKaze/themes/cf6hva/home/icons/rail_*.png        (48x48 Material Design Icons outlined/active for WT_TabRail)
    - HaruKaze/themes/cf6hva/home/icons/tab_*.png         (88x88 Material Design Icons outlined + soft cyan aura)

  VBOX 2.3.0:
    - HaruKaze/themes/vbox/wallpaper/home_bg.png          (1024x600 pure-black-edge subtle dark carbon gradient)
    - HaruKaze/themes/vbox/home/icons/rail_*.png          (48x48 Material Design Icons outlined/active for WT_TabRail)
    - HaruKaze/themes/vbox/home/icons/tab_*.png           (88x88 Material Design Icons outlined + soft cyan aura)

Icon provenance:
  Tab rail, tab preview, and IMU icons are rendered directly from the local official
  MaterialIcons-Regular.otf (Apache License 2.0, MaterialIcons_LICENSE.txt).
"""
from __future__ import annotations

import math
import struct
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parents[3]
VBOX_DIR = ROOT / "themes" / "vbox"
CF6_DIR = ROOT / "themes" / "cf6hva"
MDI_FONT_PATH = Path("/opt/homebrew/share/flutter/bin/cache/artifacts/material_fonts/MaterialIcons-Regular.otf")

# Official Material Design Icons codepoints (verified against Flutter codepoints & icons.dart)
MDI_RAIL_OUTLINED = {
    "cast":     0xEF35,  # cast_outlined
    "phone":    0xEF1A,  # call_outlined
    "music":    0xF1FB,  # music_note_outlined
    "home":     0xF3C3,  # speed_outlined
    "settings": 0xF36E,  # settings_outlined
    "harukaze": 0xEEC8,  # bedroom_baby_outlined (HaruKaze canonical icon)
}
MDI_RAIL_FILLED = {
    "cast":     0xE144,  # cast
    "phone":    0xE126,  # call
    "music":    0xE415,  # music_note
    "home":     0xE5E0,  # speed
    "settings": 0xE57F,  # settings
    "harukaze": 0xE0D8,  # bedroom_baby_baseline (HaruKaze canonical icon)
}
MDI_IMU = {
    "ic_lean":   0xF46C,  # two_wheeler_outlined
    "ic_gforce": 0xF0C9,  # gps_fixed_outlined
}


# ============================================================================
# Part 1: Pure-Python Wide Geometric Italic Automotive TrueType Font Builder
# ============================================================================
# Generates a compact (~10 KB), 100% original Korataki/Eurostile-inspired wide
# squircle italicized digit & unit TTF with smooth quadratic Bezier corners.

UPEM = 1000
ASCENDER = 820
DESCENDER = -180
CAP_H = 740
X_H = 520
SHEAR = 0.142  # ~8.1 deg forward italic slant


def _signed_area(pts: list[tuple[float, float]]) -> float:
    a = 0.0
    n = len(pts)
    for i in range(n):
        x1, y1 = pts[i]
        x2, y2 = pts[(i + 1) % n]
        a += x1 * y2 - x2 * y1
    return 0.5 * a


def _rounded_poly(
    verts: list[tuple[float, float]],
    radii: float | list[float],
    cw: bool = True,
) -> list[tuple[float, float, int]]:
    """Build a TrueType contour [(x, y, on_curve), ...] from polygon vertices + corner radii.

    Enforces exact TrueType winding: cw=True (negative signed area in y-up) for outer contours,
    cw=False (positive signed area) for inner holes.
    """
    n = len(verts)
    rlist = [float(radii)] * n if isinstance(radii, (int, float)) else [float(r) for r in radii]
    area = _signed_area(verts)
    # In y-up coordinates: area < 0 is clockwise, area > 0 is counter-clockwise.
    if (cw and area > 0.0) or ((not cw) and area < 0.0):
        verts = list(reversed(verts))
        rlist = list(reversed(rlist))

    out: list[tuple[float, float, int]] = []
    for i in range(n):
        p_prev = verts[(i - 1) % n]
        p_cur = verts[i]
        p_next = verts[(i + 1) % n]
        r = rlist[i]
        v1x, v1y = p_prev[0] - p_cur[0], p_prev[1] - p_cur[1]
        v2x, v2y = p_next[0] - p_cur[0], p_next[1] - p_cur[1]
        l1 = math.hypot(v1x, v1y)
        l2 = math.hypot(v2x, v2y)
        if r <= 1.0 or l1 < 2.0 or l2 < 2.0:
            out.append((p_cur[0], p_cur[1], 1))
        else:
            rc = min(r, 0.44 * l1, 0.44 * l2)
            p_in = (p_cur[0] + v1x * (rc / l1), p_cur[1] + v1y * (rc / l1))
            p_out = (p_cur[0] + v2x * (rc / l2), p_cur[1] + v2y * (rc / l2))
            out.append((p_in[0], p_in[1], 1))
            out.append((p_cur[0], p_cur[1], 0))
            out.append((p_out[0], p_out[1], 1))
    return out


def _rrect(x0: float, y0: float, x1: float, y1: float, r: float | list[float], cw: bool = True) -> list[tuple[float, float, int]]:
    verts = [(x0, y1), (x1, y1), (x1, y0), (x0, y0)]
    return _rounded_poly(verts, r, cw=cw)


def _circle_contour(cx: float, cy: float, rx: float, ry: float, cw: bool = True) -> list[tuple[float, float, int]]:
    """8-segment quadratic Bezier ellipse/circle (TrueType native representation)."""
    k = math.tan(math.pi / 8.0)  # 0.41421356
    # Clockwise starting from top (0, +ry)
    pts_cw = [
        (cx, cy + ry, 1),
        (cx + rx * k, cy + ry, 0),
        (cx + rx * 0.7071, cy + ry * 0.7071, 1),
        (cx + rx, cy + ry * k, 0),
        (cx + rx, cy, 1),
        (cx + rx, cy - ry * k, 0),
        (cx + rx * 0.7071, cy - ry * 0.7071, 1),
        (cx + rx * k, cy - ry, 0),
        (cx, cy - ry, 1),
        (cx - rx * k, cy - ry, 0),
        (cx - rx * 0.7071, cy - ry * 0.7071, 1),
        (cx - rx, cy - ry * k, 0),
        (cx - rx, cy, 1),
        (cx - rx, cy + ry * k, 0),
        (cx - rx * 0.7071, cy + ry * 0.7071, 1),
        (cx - rx * k, cy + ry, 0),
    ]
    return pts_cw if cw else list(reversed(pts_cw))


def _shear_contours(
    contours: list[list[tuple[float, float, int]]],
    x_offset: float,
    shear: float = SHEAR,
) -> list[list[tuple[int, int, int]]]:
    res: list[list[tuple[int, int, int]]] = []
    for c in contours:
        sc = []
        for x, y, on in c:
            sx = int(round(x + x_offset + y * shear))
            sy = int(round(y))
            # Skip zero-length duplicate consecutive on-curve points
            if sc and sc[-1][0] == sx and sc[-1][1] == sy and sc[-1][2] == on:
                continue
            sc.append((sx, sy, on))
        if len(sc) >= 2 and sc[0][0] == sc[-1][0] and sc[0][1] == sc[-1][1] and sc[0][2] == sc[-1][2]:
            sc.pop()
        if len(sc) >= 3:
            res.append(sc)
    return res


def _build_glyph_table() -> dict[int, tuple[int, list[list[tuple[int, int, int]]]]]:
    """Return {codepoint: (advance_width, contours)} for all automotive glyphs."""
    H = CAP_H      # 740
    W = 736        # wide squircle width
    T = 122        # thick uniform automotive stroke (~16.5% of cap height)
    R_OUT = 148    # generous outer squircle radius
    R_IN = 58      # smooth inner counter radius
    ADV = 890      # uniform tabular advance for digits 0,2-9 (zero shear overhang!)
    X0 = 40

    M_LO = (H - T) // 2       # 309
    M_HI = M_LO + T           # 431

    glyphs: dict[int, tuple[int, list[list[tuple[int, int, int]]]]] = {}

    def put(ch: str | int, adv: int, contours: list[list[tuple[float, float, int]]], x_off: float = X0, shear: float = SHEAR) -> None:
        cp = ord(ch) if isinstance(ch, str) else ch
        glyphs[cp] = (adv, _shear_contours(contours, x_off, shear))

    # Space
    glyphs[ord(" ")] = (310, [])

    # 0 — Iconic 8AJ1 wide rounded-rectangular hollow squircle
    put("0", ADV, [
        _rrect(0, 0, W, H, R_OUT, cw=True),
        _rrect(T, T, W - T, H - T, R_IN, cw=False),
    ])

    # 1 — Crisp narrow automotive 1 with short angled automotive flag
    w1 = 420
    put("1", 575, [
        _rounded_poly([
            (150, H), (w1, H), (w1, 0), (w1 - T, 0),
            (w1 - T, H - T), (105, H - T), (105, H - T + 24),
        ], [14, 18, 12, 12, 10, 10, 10], cw=True),
    ], x_off=35)

    # 2 — Wide squircle S-bend
    put("2", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, M_LO), (T, M_LO), (T, T), (W, T),
            (W, 0), (0, 0), (0, M_HI), (W - T, M_HI), (W - T, H - T), (0, H - T),
        ], [14, R_OUT, R_OUT, R_IN, 22, 12, 12, 26, R_OUT, R_IN, R_IN, 14], cw=True),
    ])

    # 3 — Wide squircle with subtle waist pinch
    put("3", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, M_HI - 20), (W - 44, H / 2), (W, M_LO + 20),
            (W, 0), (0, 0), (0, T), (W - T, T), (W - T, M_lo := M_LO),
            (150, M_lo), (150, M_HI), (W - T, M_HI), (W - T, H - T), (0, H - T),
        ], [14, R_OUT, 88, 18, 88, R_OUT, 14, 14, R_IN, R_IN, 12, 12, R_IN, R_IN, 14], cw=True),
    ])

    # 4 — Open-top wide squircle 4
    b4_lo = 200
    b4_hi = b4_lo + T
    rx0 = W - T - 76
    rx1 = W - 76
    put("4", ADV, [
        _rounded_poly([
            (0, H), (T, H), (T, b4_hi), (rx0, b4_hi), (rx0, H), (rx1, H),
            (rx1, b4_hi), (W, b4_hi), (W, b4_lo), (rx1, b4_lo), (rx1, 0),
            (rx0, 0), (rx0, b4_lo), (0, b4_lo),
        ], [12, 12, 24, 10, 12, 12, 10, 12, 12, 10, 12, 12, 10, R_OUT * 0.75], cw=True),
    ])

    # 5 — Flat top bar + vertical upper-left stem + bold rounded lower bowl
    m5_lo = 344
    m5_hi = m5_lo + T
    put("5", ADV, [
        _rounded_poly([
            (W, H), (W, H - T), (T, H - T), (T, m5_hi), (W, m5_hi),
            (W, 0), (0, 0), (0, T), (W - T, T), (W - T, m5_lo),
            (0, m5_lo), (0, H),
        ], [14, 14, 14, 14, R_OUT, R_OUT, 14, 14, R_IN, R_IN, 40, 18], cw=True),
    ])

    # 6 — Wide squircle with open upper-right and full rounded lower bowl
    m6_hi = 456
    m6_lo = m6_hi - T
    put("6", ADV, [
        _rounded_poly([
            (W, H), (W, H - T), (T, H - T), (T, m6_hi),
            (W, m6_hi), (W, 0), (0, 0), (0, H),
        ], [14, 14, R_IN, 14, R_OUT, R_OUT, R_OUT, R_OUT], cw=True),
        _rrect(T, T, W - T, m6_lo, R_in := R_IN, cw=False),
    ])

    # 7 — Wide flat top bar + strong angled leg (exact match to Image #1)
    dx7 = 195
    tw7 = int(round(T * 1.16))
    put("7", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, H - T - 14), (dx7 + tw7, 0),
            (dx7, 0), (W - tw7 - 10, H - T), (0, H - T),
        ], [14, 72, 24, 14, 14, 18, 14], cw=True),
    ])

    # 8 — Wide squircle with subtle waist + twin rounded counters
    put("8", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, M_HI - 14), (W - 26, H / 2), (W, M_LO + 14),
            (W, 0), (0, 0), (0, M_LO + 14), (26, H / 2), (0, M_HI - 14),
        ], [R_OUT, R_OUT, 80, 16, 80, R_OUT, R_OUT, 80, 16, 80], cw=True),
        _rrect(T, M_HI, W - T, H - T, R_in, cw=False),
        _rrect(T, T, W - T, M_LO, R_in, cw=False),
    ])

    # 9 — Exact 180-deg dual of 6 (matches red '9' in Image #1)
    v6 = [(W, H), (W, H - T), (T, H - T), (T, m6_hi), (W, m6_hi), (W, 0), (0, 0), (0, H)]
    r6 = [14, 14, R_IN, 14, R_OUT, R_OUT, R_OUT, R_OUT]
    v9 = [(W - x, H - y) for (x, y) in v6]
    put("9", ADV, [
        _rounded_poly(v9, r6, cw=True),
        _rrect(T, H - m6_lo, W - T, H - T, R_in, cw=False),
    ])

    # Punctuation & math symbols
    put(".", 250, [_rrect(0, 0, 128, 128, 28, cw=True)], x_off=52)
    put(":", 310, [
        _rrect(0, 440, 130, 570, 28, cw=True),
        _rrect(0, 110, 130, 240, 28, cw=True),
    ], x_off=70)
    put("-", 490, [_rrect(0, M_LO + 10, 360, M_HI - 10, 22, cw=True)], x_off=50)
    put("—", 680, [_rrect(0, M_LO + 14, 560, M_HI - 14, 18, cw=True)], x_off=40)
    put("·", 320, [_circle_contour(95, H / 2, 70, 70, cw=True)], x_off=50)
    # Plus
    pw = 460
    pcx, pcy = pw / 2, H / 2
    pt = 104
    put("+", 600, [
        _rounded_poly([
            (pcx - pt / 2, pcy + 210), (pcx + pt / 2, pcy + 210),
            (pcx + pt / 2, pcy + pt / 2), (pw, pcy + pt / 2),
            (pw, pcy - pt / 2), (pcx + pt / 2, pcy - pt / 2),
            (pcx + pt / 2, pcy - 210), (pcx - pt / 2, pcy - 210),
            (pcx - pt / 2, pcy - pt / 2), (0, pcy - pt / 2),
            (0, pcy + pt / 2), (pcx - pt / 2, pcy + pt / 2),
        ], 12, cw=True),
    ], x_off=50)
    # Slash /
    put("/", 480, [
        _rounded_poly([(0, -30), (112, -30), (350, H + 10), (238, H + 10)], 12, cw=True),
    ], x_off=45, shear=0.06)
    # Multiply × (U+00D7)
    xc, yc = 230.0, 350.0
    xs = 195.0
    xt = 58.0
    put("\u00d7", 580, [
        _rounded_poly([
            (xc - xs, yc + xs - xt), (xc - xs + xt, yc + xs),
            (xc, yc + xt), (xc + xs - xt, yc + xs),
            (xc + xs, yc + xs - xt), (xc + xt, yc),
            (xc + xs, yc - xs + xt), (xc + xs - xt, yc - xs),
            (xc, yc - xt), (xc - xs + xt, yc - xs),
            (xc - xs, yc - xs + xt), (xc - xt, yc),
        ], 10, cw=True),
    ], x_off=45)
    # Degree ° (U+00B0)
    put("\u00b0", 410, [
        _circle_contour(150, H - 145, 138, 138, cw=True),
        _circle_contour(150, H - 145, 64, 64, cw=False),
    ], x_off=25)
    # Percent %
    put("%", 860, [
        _rounded_poly([(120, 0), (220, 0), (620, H), (520, H)], 10, cw=True),
        _circle_contour(180, H - 150, 142, 142, cw=True),
        _circle_contour(180, H - 150, 62, 62, cw=False),
        _circle_contour(560, 150, 142, 142, cw=True),
        _circle_contour(560, 150, 62, 62, cw=False),
    ], x_off=35, shear=0.08)

    # Gear & Telemetry Uppercase Letters (wide geometric automotive)
    # D
    put("D", ADV, [
        _rrect(0, 0, W, H, [16, 220, 220, 16], cw=True),
        _rrect(T, T, W - T, H - T, [12, 124, 124, 12], cw=False),
    ])
    # P
    p_mid = 290
    put("P", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, p_mid), (T, p_mid), (T, 0), (0, 0),
        ], [16, 150, 150, 12, 12, 12], cw=True),
        _rrect(T, p_mid + T, W - T, H - T, [12, 58, 58, 12], cw=False),
    ])
    # R
    put("R", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, p_mid), (W - 145, p_mid), (W, 0),
            (W - 150, 0), (W - 285, p_mid), (T, p_mid), (T, 0), (0, 0),
        ], [16, 150, 140, 12, 14, 14, 16, 12, 12, 12], cw=True),
        _rrect(T, p_mid + T, W - T, H - T, [12, 58, 58, 12], cw=False),
    ])
    # H
    put("H", ADV, [
        _rounded_poly([
            (0, H), (T, H), (T, M_HI), (W - T, M_HI), (W - T, H), (W, H),
            (W, 0), (W - T, 0), (W - T, M_LO), (T, M_LO), (T, 0), (0, 0),
        ], 12, cw=True),
    ])
    # N
    put("N", ADV, [
        _rounded_poly([
            (0, H), (T + 35, H), (W - T, T + 70), (W - T, H), (W, H),
            (W, 0), (W - T - 35, 0), (T, H - T - 70), (T, 0), (0, 0),
        ], 10, cw=True),
    ])
    # G (wide squircle C + crisp inward spur)
    g_mid = 340
    put("G", ADV, [
        _rounded_poly([
            (W, H), (W, H - T), (T, H - T), (T, T), (W - T, T),
            (W - T, g_mid), (W * 0.46, g_mid), (W * 0.46, g_mid + T),
            (W, g_mid + T), (W, 0), (0, 0), (0, H),
        ], [14, 14, R_IN, R_IN, R_IN, 12, 12, 12, 24, R_OUT, R_OUT, R_OUT], cw=True),
    ])
    # W (wide bold motorsport W)
    ww = 960
    wt = 114
    put("W", 1110, [
        _rounded_poly([
            (0, H), (wt + 12, H), (225, T + 50), (ww / 2 - wt / 2, H), (ww / 2 + wt / 2, H),
            (ww - 225, T + 50), (ww - wt - 12, H), (ww, H),
            (ww - 155, 0), (ww - 285, 0), (ww / 2, H - T - 80),
            (285, 0), (155, 0),
        ], 12, cw=True),
    ], x_off=35)
    # A, V, E, C, O, S, T, I, L, M, K, B, F, U (clean secondary uppercase for completeness)
    put("A", ADV, [
        _rounded_poly([
            (0, 0), (135, 0), (185, 190), (W - 185, 190), (W - 135, 0), (W, 0),
            (W / 2 + 80, H), (W / 2 - 80, H),
        ], 14, cw=True),
        _rounded_poly([(W / 2, H - 155), (W - 220, 190 + T), (220, 190 + T)], 10, cw=False),
    ])
    put("V", ADV, [
        _rounded_poly([
            (0, H), (140, H), (W / 2, 155), (W - 140, H), (W, H),
            (W / 2 + 75, 0), (W / 2 - 75, 0),
        ], 14, cw=True),
    ])
    put("O", ADV, [
        _rrect(0, 0, W, H, R_OUT, cw=True),
        _rrect(T, T, W - T, H - T, R_IN, cw=False),
    ])
    put("C", ADV, [
        _rounded_poly([
            (W, H), (W, H - T), (T, H - T), (T, T), (W, T), (W, 0), (0, 0), (0, H),
        ], [14, 14, R_IN, R_IN, 14, 14, R_OUT, R_OUT], cw=True),
    ])
    put("E", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, H - T), (T, H - T), (T, M_HI), (W - 110, M_HI),
            (W - 110, M_LO), (T, M_LO), (T, T), (W, T), (W, 0), (0, 0),
        ], 12, cw=True),
    ])
    put("F", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, H - T), (T, H - T), (T, M_HI), (W - 120, M_HI),
            (W - 120, M_LO), (T, M_LO), (T, 0), (0, 0),
        ], 12, cw=True),
    ])
    put("L", 780, [
        _rounded_poly([(0, H), (T, H), (T, T), (W - 90, T), (W - 90, 0), (0, 0)], [12, 12, 18, 12, 12, 30], cw=True),
    ])
    put("I", 360, [_rrect(0, 0, T + 12, H, 12, cw=True)], x_off=70)
    put("T", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, H - T), (W / 2 + T / 2, H - T),
            (W / 2 + T / 2, 0), (W / 2 - T / 2, 0), (W / 2 - T / 2, H - T), (0, H - T),
        ], 12, cw=True),
    ])
    put("S", ADV, [
        _rounded_poly([
            (W, H), (W, H - T), (T, H - T), (T, M_HI), (W, M_HI),
            (W, 0), (0, 0), (0, T), (W - T, T), (W - T, M_LO),
            (0, M_LO), (0, H),
        ], [14, 14, R_IN, R_IN, R_OUT, R_OUT, 14, 14, R_IN, R_IN, R_OUT, R_OUT], cw=True),
    ])
    put("U", ADV, [
        _rounded_poly([
            (0, H), (T, H), (T, T), (W - T, T), (W - T, H), (W, H), (W, 0), (0, 0),
        ], [12, 12, R_IN, R_IN, 12, 12, R_OUT, R_OUT], cw=True),
    ])
    put("B", ADV, [
        _rounded_poly([
            (0, H), (W, H), (W, M_HI - 14), (W - 36, H / 2), (W, M_LO + 14), (W, 0), (0, 0),
        ], [14, 140, 80, 16, 80, 140, 14], cw=True),
        _rrect(T, M_HI, W - T, H - T, [10, 52, 52, 10], cw=False),
        _rrect(T, T, W - T, M_LO, [10, 52, 52, 10], cw=False),
    ])
    put("M", 1040, [
        _rounded_poly([
            (0, H), (T + 45, H), (445, 220), (890 - T - 45, H), (890, H),
            (890, 0), (890 - T, 0), (890 - T, H - 200), (505, 90), (385, 90),
            (T, H - 200), (T, 0), (0, 0),
        ], 10, cw=True),
    ], x_off=35)
    put("K", ADV, [
        _rounded_poly([
            (0, H), (T, H), (T, 420), (W - 140, H), (W, H), (T + 150, 390),
            (W, 0), (W - 155, 0), (T + 25, 310), (T, 275), (T, 0), (0, 0),
        ], 10, cw=True),
    ])

    # Clean geometric automotive lowercase for `km/h`, `kW`, `bar`, `mV`, etc.
    t_lc = 104
    # k
    wk = 610
    put("k", 750, [
        _rounded_poly([
            (0, H), (t_lc, H), (t_lc, 310), (wk - 135, X_H), (wk, X_H),
            (t_lc + 150, 290), (wk, 0), (wk - 145, 0), (t_lc + 30, 225),
            (t_lc, 195), (t_lc, 0), (0, 0),
        ], 10, cw=True),
    ], x_off=38)
    # m (wide twin-arch geometric motorsport `m` — matches Image #1 `km/h`!)
    wm = 860
    mid_m = wm / 2
    put("m", 990, [
        _rounded_poly([
            (0, X_H), (wm, X_H), (wm, 0), (wm - t_lc, 0), (wm - t_lc, X_H - t_lc),
            (mid_m + t_lc / 2, X_H - t_lc), (mid_m + t_lc / 2, 0),
            (mid_m - t_lc / 2, 0), (mid_m - t_lc / 2, X_H - t_lc),
            (t_lc, X_H - t_lc), (t_lc, 0), (0, 0),
        ], [14, 110, 12, 12, 34, 12, 12, 12, 12, 12, 12, 12], cw=True),
    ], x_off=35)
    # h (matches Image #1 `km/h`!)
    wh = 600
    put("h", 740, [
        _rounded_poly([
            (0, H), (t_lc, H), (t_lc, X_H), (wh, X_H), (wh, 0),
            (wh - t_lc, 0), (wh - t_lc, X_H - t_lc), (t_lc, X_H - t_lc),
            (t_lc, 0), (0, 0),
        ], [12, 12, 10, 118, 12, 12, 36, 12, 12, 12], cw=True),
    ], x_off=38)
    # g (map to uppercase G style scaled cleanly, or lowercase g)
    glyphs[ord("g")] = glyphs[ord("G")]
    # Map remaining lowercase a-z to uppercase counterparts so any ASCII text renders cleanly
    for uc in "ABCDEFHIJLNOPQRSTUVWXYZ":
        if ord(uc) in glyphs and ord(uc.lower()) not in glyphs:
            glyphs[ord(uc.lower())] = glyphs[ord(uc)]

    return glyphs


def _encode_glyf_entry(contours: list[list[tuple[int, int, int]]]) -> tuple[bytes, int, int, int, int, int, int]:
    """Encode a TrueType simple glyph. Returns (raw_bytes, xMin, yMin, xMax, yMax, nPts, nContours)."""
    if not contours:
        return b"", 0, 0, 0, 0, 0, 0
    all_pts = [p for c in contours for p in c]
    xs = [p[0] for p in all_pts]
    ys = [p[1] for p in all_pts]
    xmin, xmax = min(xs), max(xs)
    ymin, ymax = min(ys), max(ys)

    end_pts: list[int] = []
    idx = -1
    for c in contours:
        idx += len(c)
        end_pts.append(idx)

    flags = bytearray()
    x_bytes = bytearray()
    y_bytes = bytearray()
    px, py = 0, 0
    for x, y, on in all_pts:
        dx = x - px
        dy = y - py
        px, py = x, y
        f = 0x01 if on else 0x00
        if dx == 0:
            f |= 0x10
        elif -255 <= dx <= 255:
            f |= 0x02
            if dx > 0:
                f |= 0x10
            x_bytes.append(abs(dx))
        else:
            x_bytes.extend(struct.pack(">h", dx))
        if dy == 0:
            f |= 0x20
        elif -255 <= dy <= 255:
            f |= 0x04
            if dy > 0:
                f |= 0x20
            y_bytes.append(abs(dy))
        else:
            y_bytes.extend(struct.pack(">h", dy))
        flags.append(f)

    header = struct.pack(">hhhhh", len(contours), xmin, ymin, xmax, ymax)
    end_pts_raw = struct.pack(f">{len(end_pts)}H", *end_pts)
    instr_len = struct.pack(">H", 0)
    raw = header + end_pts_raw + instr_len + bytes(flags) + bytes(x_bytes) + bytes(y_bytes)
    pad = (-len(raw)) & 3
    raw += b"\x00" * pad
    return raw, xmin, ymin, xmax, ymax, len(all_pts), len(contours)


def _sfnt_checksum(data: bytes) -> int:
    pad = (-len(data)) & 3
    padded = data + b"\x00" * pad
    total = 0
    for i in range(0, len(padded), 4):
        total = (total + struct.unpack(">I", padded[i:i + 4])[0]) & 0xFFFFFFFF
    return total


def _build_cmap_format4(cp_to_gid: dict[int, int]) -> bytes:
    """Build Unicode BMP cmap table (Platform 0 Enc 3 + Platform 3 Enc 1 -> Format 4)."""
    cps = sorted(cp_to_gid.keys())
    # Group contiguous codepoints into segments
    segs: list[tuple[int, int, list[int]]] = []
    for cp in cps:
        gid = cp_to_gid[cp]
        if segs and cp == segs[-1][1] + 1 and gid == segs[-1][2][-1] + 1:
            segs[-1] = (segs[-1][0], cp, segs[-1][2] + [gid])
        else:
            segs.append((cp, cp, [gid]))
    segs.append((0xFFFF, 0xFFFF, [0]))

    seg_count = len(segs)
    seg_count_x2 = seg_count * 2
    search_range = 2 * (1 << (seg_count.bit_length() - 1))
    entry_selector = seg_count.bit_length() - 1
    range_shift = seg_count_x2 - search_range

    end_codes = struct.pack(f">{seg_count}H", *[s[1] for s in segs])
    start_codes = struct.pack(f">{seg_count}H", *[s[0] for s in segs])
    deltas = []
    for start, end, gids in segs:
        if start == 0xFFFF:
            deltas.append(1)
        else:
            deltas.append((gids[0] - start) & 0xFFFF)
    id_deltas = struct.pack(f">{seg_count}H", *deltas)
    id_range_offsets = struct.pack(f">{seg_count}H", *([0] * seg_count))

    sub_body = (
        struct.pack(">HHHH", seg_count_x2, search_range, entry_selector, range_shift)
        + end_codes
        + struct.pack(">H", 0)
        + start_codes
        + id_deltas
        + id_range_offsets
    )
    subtable = struct.pack(">HHH", 4, 6 + len(sub_body), 0) + sub_body

    # Header: version=0, numTables=2 (Platform 0/3 & Platform 3/1)
    hdr_len = 4 + 2 * 8
    header = struct.pack(">HH", 0, 2)
    rec0 = struct.pack(">HHI", 0, 3, hdr_len)
    rec1 = struct.pack(">HHI", 3, 1, hdr_len)
    return header + rec0 + rec1 + subtable


def _build_name_table() -> bytes:
    records_spec = [
        (1, "HaruKaze 6HVA Digits"),
        (2, "Italic"),
        (3, "HaruKaze-6HVA-Digits-1.2.0"),
        (4, "HaruKaze 6HVA Digits Italic"),
        (5, "Version 1.2.0"),
        (6, "HaruKaze6HVADigits-Italic"),
    ]
    recs = []
    str_blob = bytearray()
    for nid, text in records_spec:
        enc = text.encode("utf-16-be")
        off = len(str_blob)
        str_blob.extend(enc)
        # Platform 3 (Windows), Encoding 1 (Unicode BMP), Language 0x0409 (en-US)
        recs.append(struct.pack(">HHHHHH", 3, 1, 0x0409, nid, len(enc), off))
    string_offset = 6 + len(recs) * 12
    return struct.pack(">HHH", 0, len(recs), string_offset) + b"".join(recs) + bytes(str_blob)


def gen_cf6hva_digit_ttf() -> None:
    out = CF6_DIR / "home" / "speed_digits.ttf"
    out.parent.mkdir(parents=True, exist_ok=True)

    glyph_map = _build_glyph_table()
    # GID 0 = .notdef (clean thin hollow box)
    notdef_contours = _shear_contours([
        _rrect(60, 0, 560, CAP_H, 24, cw=True),
        _rrect(130, 70, 490, CAP_H - 70, 12, cw=False),
    ], 0.0, 0.0)
    ordered_cps = sorted(glyph_map.keys())
    cp_to_gid = {cp: idx + 1 for idx, cp in enumerate(ordered_cps)}

    glyph_entries: list[tuple[int, list[list[tuple[int, int, int]]]]] = [(620, notdef_contours)]
    for cp in ordered_cps:
        glyph_entries.append(glyph_map[cp])

    glyf_blob = bytearray()
    loca_offs: list[int] = []
    hmtx_blob = bytearray()
    g_xmin, g_ymin, g_xmax, g_ymax = 0, 0, 0, 0
    max_pts = 0
    max_contours = 0
    max_adv = 0
    min_lsb = 0
    min_rsb = 0
    max_x_ext = 0

    for adv, contours in glyph_entries:
        loca_offs.append(len(glyf_blob))
        raw, xmin, ymin, xmax, ymax, npts, ncnt = _encode_glyf_entry(contours)
        glyf_blob.extend(raw)
        lsb = xmin if npts > 0 else 0
        hmtx_blob.extend(struct.pack(">Hh", adv, lsb))
        max_adv = max(max_adv, adv)
        if npts > 0:
            g_xmin = min(g_xmin, xmin)
            g_ymin = min(g_ymin, ymin)
            g_xmax = max(g_xmax, xmax)
            g_ymax = max(g_ymax, ymax)
            min_lsb = min(min_lsb, lsb)
            min_rsb = min(min_rsb, adv - xmax)
            max_x_ext = max(max_x_ext, xmax)
            max_pts = max(max_pts, npts)
            max_contours = max(max_contours, ncnt)
    loca_offs.append(len(glyf_blob))

    num_glyphs = len(glyph_entries)
    loca_table = struct.pack(f">{len(loca_offs)}I", *loca_offs)
    cmap_table = _build_cmap_format4(cp_to_gid)
    name_table = _build_name_table()

    # head (54 B; checkSumAdjustment filled after assembling whole SFNT)
    head_prefix = struct.pack(
        ">IIIIHHQQhhhhHHhhh",
        0x00010000,   # major/minor version
        0x00010000,   # fontRevision
        0,            # checkSumAdjustment placeholder
        0x5F0F3CF5,   # magicNumber
        0x000B,       # flags
        UPEM,         # unitsPerEm
        0, 0,         # created / modified
        g_xmin, g_ymin, g_xmax, g_ymax,
        0x0002,       # macStyle: italic
        8,            # lowestRecPPEM
        2,            # fontDirectionHint
        1,            # indexToLocFormat = 1 (long 32-bit offsets)
        0,            # glyphDataFormat
    )
    assert len(head_prefix) == 54

    # hhea (36 B)
    hhea_table = struct.pack(
        ">IhhhHhhhhhhhhhhhH",
        0x00010000,
        ASCENDER, DESCENDER, 0,
        max_adv, min_lsb, min_rsb, max_x_ext,
        100, 14, 0,  # caretSlopeRise/Run/Offset (~8 deg)
        0, 0, 0, 0,
        0,           # metricDataFormat
        num_glyphs,
    )
    assert len(hhea_table) == 36

    # maxp v1.0 (32 B)
    maxp_table = struct.pack(
        ">IHHHHHHHHHHHHHH",
        0x00010000, num_glyphs, max_pts, max_contours,
        0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0,
    )
    assert len(maxp_table) == 32

    # OS/2 v4 (96 B)
    os2_table = struct.pack(
        ">HhHHh" "hhhhhhhhhhh" "10s" "IIII" "4s" "HHH" "hhhHH" "II" "hhHHH",
        4, 760, 700, 5, 0,  # ver=4, xAvgCharWidth, usWeightClass=Bold(700), usWidthClass=Medium, fsType=0
        650, 600, 0, 75, 650, 600, 0, 350, 50, 280, 0,
        bytes([2, 11, 8, 3, 2, 2, 2, 2, 2, 4]),  # PANOSE
        0x00000003, 0, 0, 0,  # ulUnicodeRange1..4 (Basic Latin + Latin-1)
        b"HKZE",
        0x0001,       # fsSelection: ITALIC
        min(ordered_cps), min(0xFFFF, max(ordered_cps)),
        ASCENDER, DESCENDER, 0,
        ASCENDER, abs(DESCENDER),
        0x00000001, 0,
        X_H, CAP_H, 0, 0x20, 1,
    )
    assert len(os2_table) == 96

    # post v3.0 (32 B)
    italic_fixed = int(round(-8.1 * 65536))
    post_table = struct.pack(">IihhIIIII", 0x00030000, italic_fixed, -90, 50, 0, 0, 0, 0, 0)
    assert len(post_table) == 32

    tables: dict[bytes, bytes] = {
        b"OS/2": os2_table,
        b"cmap": cmap_table,
        b"glyf": bytes(glyf_blob),
        b"head": head_prefix,
        b"hhea": hhea_table,
        b"hmtx": bytes(hmtx_blob),
        b"loca": loca_table,
        b"maxp": maxp_table,
        b"name": name_table,
        b"post": post_table,
    }
    tags = sorted(tables.keys())
    nt = len(tags)
    sr = 16 * (1 << (nt.bit_length() - 1))
    es = nt.bit_length() - 1
    rs = nt * 16 - sr

    offset_table = struct.pack(">IHHHH", 0x00010000, nt, sr, es, rs)
    cur_off = 12 + nt * 16
    records = bytearray()
    body = bytearray()
    head_off = 0
    for tag in tags:
        data = tables[tag]
        if tag == b"head":
            head_off = cur_off
        csum = _sfnt_checksum(data)
        records.extend(struct.pack(">4sIII", tag, csum, cur_off, len(data)))
        body.extend(data)
        pad = (-len(data)) & 3
        body.extend(b"\x00" * pad)
        cur_off += len(data) + pad

    sfnt = bytearray(offset_table + records + body)
    adj = (0xB1B0AFBA - _sfnt_checksum(bytes(sfnt))) & 0xFFFFFFFF
    sfnt[head_off + 8:head_off + 12] = struct.pack(">I", adj)

    out.write_bytes(bytes(sfnt))
    print(f"wrote {out} ({out.stat().st_size} B, {num_glyphs} glyphs)")


# ============================================================================
# Part 2: 1:1 Real-Vehicle 8AJ1 Ribbon Geometry (Single Source of Truth)
# ============================================================================
RIBBON_X = 70
RIBBON_Y = 68
RIBBON_W = 954
RIBBON_H = 236
KNEE_X = 188.0          # zero_frac = 188 / 954 = 0.197065 (0 kW)
CRIT_X = 801.0          # 12 kW = 188 + (954 - 188) * 12 / 15 = 800.8 (exact drawMaskedRibbon critX!)
STEP_END_X = 821.0      # 20 px 45-deg step-down into redline zone
RAMP_SLOPE = 1.10       # ~47.7 deg ramp matching Image #1


def _quad_bez_y_at_x(p0: tuple[float, float], p1: tuple[float, float], p2: tuple[float, float], x: float) -> float:
    """Solve quadratic Bezier x(t)=x for t in [0,1] and return y(t)."""
    ax = p0[0] - 2.0 * p1[0] + p2[0]
    bx = 2.0 * (p1[0] - p0[0])
    cx = p0[0] - x
    if abs(ax) < 1e-6:
        t = -cx / bx if abs(bx) > 1e-6 else 0.0
    else:
        disc = max(0.0, bx * bx - 4.0 * ax * cx)
        s = math.sqrt(disc)
        t1 = (-bx + s) / (2.0 * ax)
        t2 = (-bx - s) / (2.0 * ax)
        t = t1 if 0.0 <= t1 <= 1.0 else t2
    t = max(0.0, min(1.0, t))
    mt = 1.0 - t
    return mt * mt * p0[1] + 2.0 * mt * t * p1[1] + t * t * p2[1]


def ribbon_profile(x_local: float) -> tuple[float, float]:
    """Exact 1:1 8AJ1 sweeping tachometer profile in local 954x236 coords.

    - Ramp (x=0..knee): rises smoothly at ~47.7 deg from y=200..234 into rounded knee.
    - Horizontal 0..12 kW (x=188..801): y=26..62 (36 px thick).
    - Redline step-down 12..15 kW (x=801..953): expands downward to y=26..80 (54 px thick).
    """
    # Top edge: straight line y = 200 - 1.10*x meets y = 26 at x_c = 158.18.
    # Smooth quadratic knee fillet from x=122..192.
    if x_local <= 122.0:
        top_y = 200.0 - RAMP_SLOPE * x_local
    elif x_local < 192.0:
        top_y = _quad_bez_y_at_x((122.0, 200.0 - RAMP_SLOPE * 122.0), (158.18, 26.0), (192.0, 26.0), x_local)
    else:
        top_y = 26.0

    # Bottom edge: straight line y = 234 - 1.10*x meets y = 62 at x_cb = 156.36.
    # Smooth inner knee fillet from x=132..196.
    if x_local <= 132.0:
        bot_y = 234.0 - RAMP_SLOPE * x_local
    elif x_local < 196.0:
        bot_y = _quad_bez_y_at_x((132.0, 234.0 - RAMP_SLOPE * 132.0), (156.36, 62.0), (196.0, 62.0), x_local)
    elif x_local <= CRIT_X:
        bot_y = 62.0
    elif x_local < STEP_END_X:
        u = (x_local - CRIT_X) / (STEP_END_X - CRIT_X)
        bot_y = 62.0 + 18.0 * u
    else:
        bot_y = 80.0

    return (top_y, bot_y)


def accent_line_y_screen(x_screen: float) -> float:
    """Secondary parallel step-down silver-teal contour running 42 px below the tach bar."""
    xl = x_screen - RIBBON_X
    _, bot_y = ribbon_profile(xl)
    return RIBBON_Y + bot_y + 42.0


def _lerp_rgb(c0: tuple[float, float, float], c1: tuple[float, float, float], t: float) -> tuple[float, float, float]:
    t = max(0.0, min(1.0, t))
    return (
        c0[0] + (c1[0] - c0[0]) * t,
        c0[1] + (c1[1] - c0[1]) * t,
        c0[2] + (c1[2] - c0[2]) * t,
    )


# 4x4 Bayer ordered dithering matrix in [-0.5, +0.5) to completely eliminate
# RGB565 quantization banding inside ThemeRenderer's 16-bit background buffer.
_BAYER4 = (
    (0, 8, 2, 10),
    (12, 4, 14, 6),
    (3, 11, 1, 9),
    (15, 7, 13, 5),
)


def _dither_rgb565(r: float, g: float, b: float, x: int, y: int) -> tuple[int, int, int]:
    d = (_BAYER4[y & 3][x & 3] + 0.5) / 16.0 - 0.5
    # RGB565 step sizes are 8.0 for R/B (5-bit) and 4.0 for G (6-bit)
    ro = max(0, min(255, int(round(r + d * 7.5))))
    go = max(0, min(255, int(round(g + d * 3.8))))
    bo = max(0, min(255, int(round(b + d * 7.5))))
    return (ro, go, bo)


def gen_cf6hva_bg() -> None:
    out = CF6_DIR / "wallpaper" / "home_bg.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    w, h = 1024, 600
    img = Image.new("RGB", (w, h), (0, 0, 0))
    px = img.load()

    # Precompute ribbon & accent curves per screen column for fast clean rendering
    top_s = [0.0] * w
    bot_s = [0.0] * w
    acc_s = [0.0] * w
    for x in range(w):
        xl = x - RIBBON_X
        ty, by = ribbon_profile(xl)
        top_s[x] = RIBBON_Y + ty
        bot_s[x] = RIBBON_Y + by
        acc_s[x] = RIBBON_Y + by + 42.0

    # Pure 8AJ1 black background extended seamlessly across x=0..1023 (right under left tab rail!).
    # Real 6HVA measured blackground.png=(0,0,0) + 斜纹背景.png over black=(0,2..11,2..13).
    for y in range(h):
        # Strictly pure #000000 inside Layer-2 native status bands (y=0..59 and y=532..599)
        if y < 60 or y >= 532:
            continue

        # Smooth vertical envelope into top (y=60..84) and bottom (y=508..532) black edges
        if y < 84:
            vy = (y - 60) / 24.0
        elif y >= 508:
            vy = (532 - y) / 24.0
        else:
            vy = 1.0
        vy = vy * vy * (3.0 - 2.0 * vy)

        # Diagonal hatch intensity fades smoothly downward across the cockpit
        hatch_v = 1.0 if y < 340 else max(0.0, 1.0 - (y - 340) / 180.0)
        hatch_v = hatch_v * hatch_v * (3.0 - 2.0 * hatch_v)

        for x in range(w):
            ty = top_s[x]
            by = bot_s[x]
            ay = acc_s[x]

            if x >= RIBBON_X and ty <= y <= by:
                # Pre-baked empty tachometer track on pure 8AJ1 black (revealed via transparent WT_Bar bg)
                xl = x - RIBBON_X
                vfrac = max(0.0, min(1.0, (y - ty) / max(1.0, by - ty)))
                ramp_fade = 1.0 if xl >= 22.0 else max(0.0, xl / 22.0)
                ramp_fade = ramp_fade * ramp_fade * (3.0 - 2.0 * ramp_fade)
                if xl < KNEE_X:
                    # Subtle smoked silver-teal ramp emerging from pure black into dark oceanic knee
                    t = xl / KNEE_X
                    t_ease = t ** 0.85
                    r, g, b = _lerp_rgb((58.0, 72.0, 78.0), (5.0, 26.0, 32.0), t_ease)
                elif xl < CRIT_X:
                    # Deep obsidian teal (#03181E -> #07262E) across 0..12 kW
                    t = (xl - KNEE_X) / (CRIT_X - KNEE_X)
                    r, g, b = _lerp_rgb((3.0, 24.0, 30.0), (7.0, 38.0, 46.0), t)
                else:
                    # Deep dark crimson-obsidian (#1E0D12 -> #2B1016) across 12..15 kW redline
                    t = (xl - CRIT_X) / max(1.0, RIBBON_W - CRIT_X)
                    r, g, b = _lerp_rgb((30.0, 13.0, 18.0), (43.0, 16.0, 22.0), t)
                shade = (0.82 + 0.24 * vfrac) * vy * ramp_fade
                px[x, y] = _dither_rgb565(r * shade, g * shade, b * shade, x, y)
                continue

            # Base: pure 8AJ1 black (#000000) across ALL x=0..1023 (including behind left tab_rail!)
            r, g, b = 0.0, 0.0, 0.0

            if x >= RIBBON_X and y < ty:
                # Above horizontal tach (numerals 0..15): stay pure black with faintest dark teal lip right along top rail
                dist = ty - y
                glow = max(0.0, 1.0 - dist / 26.0) ** 2.2
                r += 1.5 * glow
                g += 10.0 * glow
                b += 12.0 * glow
            else:
                # Full-bleed dark 8AJ1 area (x=0..1023, including directly underneath left_tabs column!)
                # Ultra-subtle dark charcoal-teal atmospheric whisper matching measured 6HVA 斜纹背景.png over #000000
                nx = (x - 512.0) / 560.0
                ny = (y - 310.0) / 260.0
                ambient = max(0.0, 1.0 - (nx * nx * 0.45 + ny * ny * 0.70))
                r += 0.5 * ambient
                g += 5.5 * ambient
                b += 7.0 * ambient

                # Soft subtle dark teal pocket between tach bottom edge and parallel accent line (for x >= RIBBON_X)
                if x >= RIBBON_X and y > by and y < ay:
                    band_t = 1.0 - max(0.0, min(1.0, (y - by) / 42.0))
                    band_alpha = 0.14 + 0.18 * band_t
                    r += 1.0 * band_alpha
                    g += 46.0 * band_alpha
                    b += 54.0 * band_alpha

                # Extended 45-deg diagonal hatch (parallel to left ramp, spaced every 16 px) across FULL width x=0..1023!
                if hatch_v > 0.01:
                    phase = (x + y) % 16
                    if phase == 0:
                        hl = 1.00
                    elif phase == 1 or phase == 15:
                        hl = 0.40
                    else:
                        hl = 0.0
                    if hl > 0.0:
                        gain = hl * hatch_v
                        r += 2.5 * gain
                        g += 13.0 * gain
                        b += 16.0 * gain

            if r > 0.05 or g > 0.05 or b > 0.05:
                px[x, y] = _dither_rgb565(r * vy, g * vy, b * vy, x, y)

    # Draw 2x-supersampled crisp secondary parallel step-down accent line (#7DA5B3, alpha ~185)
    ss = 2
    overlay = Image.new("RGBA", (w * ss, h * ss), (0, 0, 0, 0))
    od = ImageDraw.Draw(overlay)
    acc_pts = []
    for xs in range(RIBBON_X * ss + 4, w * ss, 2):
        xf = xs / ss
        yf = accent_line_y_screen(xf)
        if yf <= 514.0:
            acc_pts.append((xs, yf * ss))
    if len(acc_pts) >= 2:
        od.line(acc_pts, fill=(40, 145, 165, 55), width=5 * ss)
        od.line(acc_pts, fill=(132, 174, 188, 195), width=2 * ss)

    ov_small = overlay.resize((w, h), Image.Resampling.LANCZOS)
    # Soft fade-in on left tail (x=70..96) of the secondary accent line so it emerges smoothly
    opx = ov_small.load()
    for y in range(h):
        for x in range(RIBBON_X, RIBBON_X + 26):
            r, g, b, a = opx[x, y]
            if a:
                t = (x - RIBBON_X) / 26.0
                opx[x, y] = (r, g, b, int(a * t * t))

    comp = Image.alpha_composite(img.convert("RGBA"), ov_small).convert("RGB")

    # Enforce strict #000000 in Layer-2 bands after compositing
    cpx = comp.load()
    for y in list(range(0, 60)) + list(range(544, 600)):
        for x in range(w):
            cpx[x, y] = (0, 0, 0)

    comp.save(out, optimize=True)
    print(f"wrote {out} ({out.stat().st_size} B)")


def gen_cf6hva_ribbon() -> None:
    w, h = RIBBON_W, RIBBON_H
    ss = 2
    mask_hi = Image.new("RGBA", (w * ss, h * ss), (0, 0, 0, 0))
    scale_hi = Image.new("RGBA", (w * ss, h * ss), (0, 0, 0, 0))

    # Mask polygon (inset slightly inside rails so active cyan/red fill sits cleanly within borders)
    mask_top = []
    mask_bot = []
    top_white = []
    top_red = []
    bot_all = []

    for xs in range(0, w * ss, 2):
        xl = xs / ss
        ty, by = ribbon_profile(xl)
        mask_top.append((xs, (ty + 1.8) * ss))
        mask_bot.append((xs, (by - 1.6) * ss))
        if xl <= CRIT_X:
            top_white.append((xs, ty * ss))
        if xl >= CRIT_X:
            top_red.append((xs, ty * ss))
        bot_all.append((xs, by * ss))

    # Solid white alpha mask
    md = ImageDraw.Draw(mask_hi)
    md.polygon(mask_top + list(reversed(mask_bot)), fill=(255, 255, 255, 255))

    # Scale overlay: crisp white top & bottom borders + bright red top-right cap + ticks
    sd = ImageDraw.Draw(scale_hi)
    # Bottom silver-white rail along entire contour (ramp + knee + horizontal + step-down)
    sd.line(bot_all, fill=(207, 230, 238, 225), width=int(2.2 * ss))
    # Top bright white rail from ramp start to redline start
    sd.line(top_white, fill=(238, 248, 252, 245), width=int(2.8 * ss))
    # Iconic bright red top-right redline cap (4.5 px thick)
    sd.line(top_red, fill=(255, 32, 52, 255), width=int(4.5 * ss))

    # Internal ticks: -2 kW (emerald), 0/2/4/6/8/10 kW (white), 12/15 kW (bright red)
    ticks_kw = [
        (-2.0, (0, 229, 160, 215), "minor"),
        (0.0,  (238, 248, 252, 240), "major"),
        (2.0,  (220, 238, 245, 200), "mid"),
        (4.0,  (220, 238, 245, 200), "mid"),
        (6.0,  (220, 238, 245, 200), "mid"),
        (8.0,  (220, 238, 245, 200), "mid"),
        (10.0, (220, 238, 245, 200), "mid"),
        (12.0, (255, 32, 52, 255),   "redline"),
        (15.0, (255, 32, 52, 225),   "redend"),
    ]
    for kw, col, kind in ticks_kw:
        if kw < 0:
            xl = KNEE_X * (1.0 + kw / 4.0)
        else:
            xl = KNEE_X + (w - KNEE_X) * (kw / 15.0)
        xl = min(w - 2.0, max(2.0, xl))
        ty, by = ribbon_profile(xl)
        if kind == "redline":
            # Crisp flush red vertical drop tick at 12 kW redline boundary (exact Image #1 style)
            sd.line([(xl * ss, (ty - 1.0) * ss), (xl * ss, (by + 1.0) * ss)], fill=col, width=int(3.2 * ss))
        elif kind == "redend":
            # Open right edge with subtle red end tick (no heavy vertical box wall)
            sd.line([(xl * ss, ty * ss), (xl * ss, (ty + 10.0) * ss)], fill=col, width=int(2.2 * ss))
        elif kind == "major":
            sd.line([(xl * ss, ty * ss), (xl * ss, by * ss)], fill=col, width=int(2.2 * ss))
        elif kind == "mid":
            # Crisp internal ticks rising from bottom rail + short top notch (like Image #1)
            sd.line([(xl * ss, (by - 12.0) * ss), (xl * ss, by * ss)], fill=col, width=int(1.8 * ss))
            sd.line([(xl * ss, ty * ss), (xl * ss, (ty + 6.0) * ss)], fill=col, width=int(1.6 * ss))
        else:
            sd.line([(xl * ss, (by - 12.0) * ss), (xl * ss, by * ss)], fill=col, width=int(2.0 * ss))

    mask = mask_hi.resize((w, h), Image.Resampling.LANCZOS)
    scale = scale_hi.resize((w, h), Image.Resampling.LANCZOS)
    # Smoothly taper bottom-left ramp tail (x_local = 0..22) so rails emerge cleanly from black margin
    spx = scale.load()
    mpx = mask.load()
    for y in range(h):
        for x in range(22):
            t = x / 22.0
            f = t * t * (3.0 - 2.0 * t)
            r, g, b, a = spx[x, y]
            if a:
                spx[x, y] = (r, g, b, int(a * f))
            mr, mg, mb, ma = mpx[x, y]
            if ma:
                mpx[x, y] = (mr, mg, mb, int(ma * f))

    out_dir = CF6_DIR / "home"
    out_dir.mkdir(parents=True, exist_ok=True)
    mask_path = out_dir / "power_ribbon.png"
    scale_path = out_dir / "power_scale.png"
    mask.save(mask_path, optimize=True)
    scale.save(scale_path, optimize=True)
    print(f"wrote {mask_path} ({mask_path.stat().st_size} B)")
    print(f"wrote {scale_path} ({scale_path.stat().st_size} B)")


def gen_cf6hva_bottom_shelf() -> None:
    """Generate 1:1 8AJ1 chamfered translucent cyan-glass bottom shelf (946x100)."""
    w, h = 946, 100
    ss = 2
    W, H = w * ss, h * ss
    bev = 12 * ss

    # Vertical cyan-glass gradient image
    grad = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gpx = grad.load()
    for y in range(H):
        t = y / float(H - 1)
        if t < 0.45:
            u = t / 0.45
            r = int(10 + (4 - 10) * u)
            g = int(50 + (21 - 50) * u)
            b = int(58 + (26 - 58) * u)
            a = int(224 + (232 - 224) * u)
        else:
            u = (t - 0.45) / 0.55
            r = int(4 + (1 - 4) * u)
            g = int(21 + (7 - 21) * u)
            b = int(26 + (9 - 26) * u)
            a = int(232 + (242 - 232) * u)
        for x in range(W):
            gpx[x, y] = (r, g, b, a)

    # Chamfered top-left / top-right silhouette mask
    poly = [(bev, 0), (W - 1 - bev, 0), (W - 1, bev), (W - 1, H - 1), (0, H - 1), (0, bev)]
    cmask = Image.new("L", (W, H), 0)
    ImageDraw.Draw(cmask).polygon(poly, fill=255)
    shelf_hi = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    shelf_hi.paste(grad, (0, 0), cmask)

    sd = ImageDraw.Draw(shelf_hi)
    # Crisp 1.5 px luminous teal top highlight edge (chamfered top-left -> top -> top-right)
    sd.line([(0, bev), (bev, 1), (W - 1 - bev, 1), (W - 1, bev)], fill=(78, 152, 164, 230), width=int(1.8 * ss))
    # Subtle side edges fading down
    sd.line([(1, bev), (1, H - 1)], fill=(46, 98, 108, 120), width=ss)
    sd.line([(W - 2, bev), (W - 2, H - 1)], fill=(46, 98, 108, 120), width=ss)
    # 3 crisp 1 px vertical hairline dividers separating 4 equal columns
    for dx in (236, 473, 710):
        sd.line([(dx * ss, 16 * ss), (dx * ss, 84 * ss)], fill=(185, 228, 235, 78), width=ss)

    shelf = shelf_hi.resize((w, h), Image.Resampling.LANCZOS)
    out = CF6_DIR / "home" / "bottom_shelf.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    shelf.save(out, optimize=True)
    print(f"wrote {out} ({out.stat().st_size} B)")


# ============================================================================
# Part 3: Authentic Material Design Icons (rendered from MaterialIcons-Regular.otf)
# ============================================================================
def _render_mdi_icon(
    codepoint: int,
    out_size: int,
    fill_rgba: tuple[int, int, int, int],
    fill_frac: float = 0.78,
    glow_rgb: tuple[int, int, int] | None = None,
    glow_strength: float = 1.0,
) -> Image.Image:
    """Render an official Material Design Icon glyph with 4x supersampling & optical centering."""
    if not MDI_FONT_PATH.is_file():
        raise SystemExit(f"missing Material Design Icons font: {MDI_FONT_PATH}")
    ss = 4
    S = out_size * ss
    glyph = chr(codepoint)

    # Probe exact glyph bounds at reference size, then scale to hit target fill_frac cleanly
    ref_px = S
    ref_font = ImageFont.truetype(str(MDI_FONT_PATH), ref_px)
    rbb = ref_font.getbbox(glyph)
    gw = max(1, rbb[2] - rbb[0])
    gh = max(1, rbb[3] - rbb[1])
    target = S * fill_frac
    draw_px = max(8, int(round(ref_px * min(target / gw, target / gh))))
    font = ImageFont.truetype(str(MDI_FONT_PATH), draw_px)
    bb = font.getbbox(glyph)
    tw, th = bb[2] - bb[0], bb[3] - bb[1]
    ox = (S - tw) / 2.0 - bb[0]
    oy = (S - th) / 2.0 - bb[1]

    if glow_rgb is not None:
        base = _make_glow_backdrop(S, glow_rgb)
        if glow_strength < 0.99:
            r, g, b, a = base.split()
            a = a.point(lambda v: int(v * glow_strength))
            base = Image.merge("RGBA", (r, g, b, a))
    else:
        base = Image.new("RGBA", (S, S), (0, 0, 0, 0))

    fg = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(fg).text((ox, oy), glyph, font=font, fill=fill_rgba)
    comp = Image.alpha_composite(base, fg)
    return comp.resize((out_size, out_size), Image.Resampling.LANCZOS)


def gen_cf6hva_imu_icons() -> None:
    out_dir = CF6_DIR / "home" / "icons"
    out_dir.mkdir(parents=True, exist_ok=True)
    for stem, cp in MDI_IMU.items():
        # Pure white-alpha PNGs so ThemeRenderer can tint or display cleanly
        im = _render_mdi_icon(cp, 32, (255, 255, 255, 255), fill_frac=0.84)
        p = out_dir / f"{stem}.png"
        im.save(p, optimize=True)
        print(f"wrote {p} ({p.stat().st_size} B, MDI U+{cp:04X})")


def _make_glow_backdrop(S: int, color: tuple[int, int, int] = (0, 212, 255)) -> Image.Image:
    """Soft luminous circular cyan aura behind Material Design tab icons."""
    bg = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(bg)
    cx, cy = S // 2, S // 2
    for frac, a in [(0.44, 16), (0.36, 24), (0.26, 30)]:
        r = int(S * frac)
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(color[0], color[1], color[2], a))
    return bg.filter(ImageFilter.GaussianBlur(radius=S * 0.06))


def _render_tab_icons() -> dict[str, Image.Image]:
    """Generate 88x88 non-Home tab preview icons + 48x48 WT_TabRail icons from Material Icons."""
    icons: dict[str, Image.Image] = {}

    # 1. Five 88x88 non-Home tab preview icons (outlined white + subtle cyan glow aura)
    for key in ("cast", "phone", "music", "settings", "harukaze"):
        cp = MDI_RAIL_OUTLINED[key]
        icons[f"tab_{key}.png"] = _render_mdi_icon(
            cp, 88, (238, 248, 252, 255), fill_frac=0.66, glow_rgb=(0, 212, 255), glow_strength=0.90
        )

    # 2. Six 48x48 monochrome white-alpha WT_TabRail icons (tinted dynamically by runtime color/color_neg)
    for key, cp in MDI_RAIL_OUTLINED.items():
        icons[f"rail_{key}.png"] = _render_mdi_icon(
            cp, 48, (255, 255, 255, 255), fill_frac=0.78
        )

    # 3. Six 48x48 active filled cyan WT_TabRail icons (rendered direct RGBA with subtle aura)
    for key, cp in MDI_RAIL_FILLED.items():
        icons[f"rail_{key}_active.png"] = _render_mdi_icon(
            cp, 48, (0, 224, 255, 255), fill_frac=0.80, glow_rgb=(0, 212, 255), glow_strength=0.45
        )

    return icons


def gen_all_tab_icons() -> None:
    icons = _render_tab_icons()
    for base in (CF6_DIR, VBOX_DIR):
        out_dir = base / "home" / "icons"
        out_dir.mkdir(parents=True, exist_ok=True)
        for name, im in icons.items():
            p = out_dir / name
            im.save(p, optimize=True)
            print(f"wrote {p} ({p.stat().st_size} B)")


def gen_vbox_bg() -> None:
    out = VBOX_DIR / "wallpaper" / "home_bg.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    w, h = 1024, 600
    img = Image.new("RGB", (w, h), (0, 0, 0))
    px = img.load()
    for y in range(h):
        # Strictly #000000 inside top 0..64 and bottom 540..600 (Layer-2 status fusion)
        if y < 64 or y >= 540:
            continue
        if y < 104:
            vy = (y - 64) / 40.0
        elif y >= 500:
            vy = (540 - y) / 40.0
        else:
            vy = 1.0
        vy = vy * vy * (3.0 - 2.0 * vy)
        for x in range(w):
            dx = (x - 512.0) / 512.0
            dy = (y - 290.0) / 240.0
            glow = max(0.0, 1.0 - (dx * dx * 0.8 + dy * dy * 1.1))
            base = (6.0 + 10.0 * glow) * vy
            px[x, y] = _dither_rgb565(base * 0.55, base * 0.90, base * 1.35, x, y)
    img.save(out, optimize=True)
    print(f"wrote {out} ({out.stat().st_size} B)")


def main() -> None:
    gen_vbox_bg()
    gen_cf6hva_digit_ttf()
    gen_cf6hva_bg()
    gen_cf6hva_ribbon()
    gen_cf6hva_bottom_shelf()
    gen_cf6hva_imu_icons()
    gen_all_tab_icons()


if __name__ == "__main__":
    main()
