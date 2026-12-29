#!/usr/bin/env python3
"""Generate pixel-matched pseudo one-take boot.mkv & shutdown.h264 for HaruKaze themes.

Ensures the final frame (frame 111) of boot.mkv matches wallpaper/home_bg.png so
hk-theme's 60 Hz intro_anim continues seamlessly with zero flash or black cut.

Constraints verified against hk_anim_apply.cpp & AE5i/AE7 hardware decoders:
  - boot.mkv:      1024x600, 60 fps, 112 frames (1.867 s), H.264 High@3.2,
                   yuv420p, SAR 1:1, bt709 tv, no audio/metadata, <= 56,272 B.
  - shutdown.h264: 1024x600, 25 fps, 37 frames, Annex-B raw H.264 High@3.1,
                   IPPP (0 B-frames), SAR 1:1, bt709 tv.
"""
import math
import subprocess
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

W, H = 1024, 600
BOOT_FRAMES = 112
SHUT_FRAMES = 37
MAX_BOOT_BYTES = 54000  # comfortable margin under hardware 56,272 B cap

ROOT = Path(__file__).resolve().parents[2]


def ease_out_cubic(u: float) -> float:
    u = max(0.0, min(1.0, u))
    return 1.0 - (1.0 - u) ** 3


def ease_in_out_cubic(u: float) -> float:
    u = max(0.0, min(1.0, u))
    return 4 * u * u * u if u < 0.5 else 1 - ((-2 * u + 2) ** 3) / 2


def encode_boot_mkv(frames_dir: Path, out_mkv: Path) -> None:
    for crf in (21, 24, 27, 30, 33):
        cmd = [
            "ffmpeg", "-v", "error", "-y",
            "-framerate", "60",
            "-i", str(frames_dir / "f_%03d.png"),
            "-an", "-sn", "-dn", "-map_metadata", "-1",
            "-fflags", "+bitexact",
            "-c:v", "libx264",
            "-profile:v", "high",
            "-level:v", "3.2",
            "-pix_fmt", "yuv420p",
            "-r", "60",
            "-frames:v", str(BOOT_FRAMES),
            "-g", "112",
            "-bf", "0",
            "-color_primaries", "bt709",
            "-color_trc", "bt709",
            "-colorspace", "bt709",
            "-color_range", "tv",
            "-x264-params", "sar=1/1:colormatrix=bt709:bframes=0:ref=2",
            "-crf", str(crf),
            "-f", "matroska",
            str(out_mkv),
        ]
        subprocess.run(cmd, check=True)
        sz = out_mkv.stat().st_size
        if sz <= MAX_BOOT_BYTES:
            print(f"wrote {out_mkv} ({sz} B, crf={crf})")
            return
    raise RuntimeError(f"boot.mkv still exceeds {MAX_BOOT_BYTES} B: {out_mkv.stat().st_size}")


def encode_shutdown_h264(frames_dir: Path, out_h264: Path) -> None:
    cmd = [
        "ffmpeg", "-v", "error", "-y",
        "-framerate", "25",
        "-i", str(frames_dir / "s_%03d.png"),
        "-an", "-sn", "-dn", "-map_metadata", "-1",
        "-c:v", "libx264",
        "-profile:v", "high",
        "-level:v", "3.1",
        "-pix_fmt", "yuv420p",
        "-r", "25",
        "-frames:v", str(SHUT_FRAMES),
        "-g", "37",
        "-bf", "0",
        "-color_primaries", "bt709",
        "-color_trc", "bt709",
        "-colorspace", "bt709",
        "-color_range", "tv",
        "-x264-params", "sar=1/1:colormatrix=bt709:bframes=0:annexb=1:ref=2",
        "-crf", "24",
        "-f", "h264",
        str(out_h264),
    ]
    subprocess.run(cmd, check=True)
    print(f"wrote {out_h264} ({out_h264.stat().st_size} B)")


def make_cf6hva_boot_frames(bg_img: Image.Image, out_dir: Path) -> None:
    bg_arr = np.asarray(bg_img.convert("RGB"), dtype=np.float32)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)

    # Precompute angled tach sweep axis matching cf6hva power_ribbon (y=118..156, x=70..1024)
    # Curve path points roughly along the empty tach baseline
    pts = [
        (78, 300), (145, 224), (206, 152), (262, 134),
        (460, 134), (680, 134), (848, 134), (1016, 134),
    ]

    def sample_curve(s: float):
        s = max(0.0, min(1.0, s)) * (len(pts) - 1)
        idx = min(len(pts) - 2, int(s))
        f = s - idx
        x0, y0 = pts[idx]
        x1, y1 = pts[idx + 1]
        return x0 + (x1 - x0) * f, y0 + (y1 - y0) * f

    for i in range(BOOT_FRAMES):
        t = i / float(BOOT_FRAMES - 1)

        if i == BOOT_FRAMES - 1:
            bg_img.convert("RGB").save(out_dir / f"f_{i:03d}.png")
            continue

        # Smooth hatch/bg reveal from horizontal center outward, synchronized to comet
        bg_alpha = ease_out_cubic(max(0.0, (t - 0.18) / 0.56))
        rad_x = 120.0 + ease_out_cubic(max(0.0, (t - 0.12) / 0.60)) * 960.0
        horiz_mask = np.clip(1.0 - (np.abs(xx - 512.0) - rad_x * 0.72) / (rad_x * 0.35 + 1.0), 0.0, 1.0)
        # Keep top tach region waking slightly earlier than bottom hatch
        vert_bias = np.clip(1.25 - (yy - 140.0) / 520.0, 0.35, 1.0)
        mask = np.clip(bg_alpha * (0.35 + 0.65 * horiz_mask) * np.where(t > 0.72, 1.0, vert_bias), 0.0, 1.0)
        if t >= 0.72:
            tail = ease_out_cubic((t - 0.72) / 0.28)
            mask = mask * (1.0 - tail) + tail

        canvas = (bg_arr * mask[..., None]).astype(np.uint8)
        im = Image.fromarray(canvas, mode="RGB")

        # Razor horizon spark (0..0.32)
        glow_layer = Image.new("RGB", (W, H), (0, 0, 0))
        gd = ImageDraw.Draw(glow_layer)

        if t < 0.38:
            p = ease_out_cubic(t / 0.24)
            fade = 1.0 - max(0.0, (t - 0.20) / 0.18)
            half_w = int(p * 470)
            y_line = 134
            col = (int(0 * fade), int(218 * fade), int(255 * fade))
            gd.line([(512 - half_w, y_line), (512 + half_w, y_line)], fill=col, width=4)
            wc = (int(240 * fade), int(255 * fade), int(255 * fade))
            gd.line([(512 - int(half_w * 0.45), y_line), (512 + int(half_w * 0.45), y_line)], fill=wc, width=2)

        # Glowing comet sweeping the exact tach rail (0.16..0.78)
        if 0.14 <= t <= 0.86:
            if t <= 0.56:
                u = ease_in_out_cubic((t - 0.14) / 0.42)
                s_head = u
                s_tail = max(0.0, u - 0.28)
                bright = 1.0
            else:
                u = ease_out_cubic((t - 0.56) / 0.30)
                s_head = 1.0
                s_tail = 0.72 + u * 0.28
                bright = 1.0 - u
            steps = 28
            for k in range(steps):
                sf = s_tail + (s_head - s_tail) * (k / float(steps))
                px, py = sample_curve(sf)
                frac = k / float(steps)
                # Shift smoothly cyan -> redline crimson at right end (x > 840)
                red_mix = max(0.0, min(1.0, (px - 800.0) / 90.0))
                r = int((0 * (1 - red_mix) + 255 * red_mix) * frac * bright)
                g = int((215 * (1 - red_mix) + 46 * red_mix) * frac * bright)
                b = int((255 * (1 - red_mix) + 64 * red_mix) * frac * bright)
                gd.ellipse([px - 5, py - 5, px + 5, py + 5], fill=(r, g, b))
            hx, hy = sample_curve(s_head)
            hr = int(8 * bright) + 2
            red_h = max(0.0, min(1.0, (hx - 820.0) / 70.0))
            hc = (int((220 * (1 - red_h) + 255 * red_h) * bright),
                  int((255 * (1 - red_h) + 120 * red_h) * bright),
                  int((255 * (1 - red_h) + 130 * red_h) * bright))
            gd.ellipse([hx - hr, hy - hr, hx + hr, hy + hr], fill=hc)

        glow_blur = glow_layer.filter(ImageFilter.GaussianBlur(radius=6))
        out_arr = np.clip(
            np.asarray(im, dtype=np.int16)
            + np.asarray(glow_layer, dtype=np.int16)
            + (np.asarray(glow_blur, dtype=np.int16) * 8) // 10,
            0, 255,
        ).astype(np.uint8)
        Image.fromarray(out_arr, mode="RGB").save(out_dir / f"f_{i:03d}.png")


def make_vbox_boot_frames(bg_img: Image.Image, out_dir: Path) -> None:
    bg_arr = np.asarray(bg_img.convert("RGB"), dtype=np.float32)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    cx, cy = 548.0, 208.0
    dist = np.hypot(xx - cx, yy - cy)

    for i in range(BOOT_FRAMES):
        t = i / float(BOOT_FRAMES - 1)
        if i == BOOT_FRAMES - 1:
            bg_img.convert("RGB").save(out_dir / f"f_{i:03d}.png")
            continue

        rad = ease_out_cubic(max(0.0, (t - 0.16) / 0.58)) * 780.0
        mask = np.clip((rad - dist) / 140.0, 0.0, 1.0) * ease_out_cubic(max(0.0, (t - 0.16) / 0.52))
        if t >= 0.72:
            tail = ease_out_cubic((t - 0.72) / 0.28)
            mask = mask * (1.0 - tail) + tail
        canvas = (bg_arr * mask[..., None]).astype(np.uint8)
        im = Image.fromarray(canvas, mode="RGB")

        glow = Image.new("RGB", (W, H), (0, 0, 0))
        gd = ImageDraw.Draw(glow)
        # Expanding cyan speed-arc sweep matching vbox speed_arc (cx=548, cy=208, r=110)
        if t <= 0.84:
            fade = 1.0 if t < 0.55 else 1.0 - ease_out_cubic((t - 0.55) / 0.29)
            sw = ease_in_out_cubic(min(1.0, t / 0.50))
            end_deg = 145.0 + sw * 250.0
            col = (0, int(212 * fade), int(255 * fade))
            gd.arc([cx - 110, cy - 110, cx + 110, cy + 110],
                   start=145, end=end_deg, fill=col, width=7)
            if t < 0.35:
                hw = int(ease_out_cubic(t / 0.25) * 420)
                lf = 1.0 - max(0.0, (t - 0.18) / 0.17)
                gd.line([(cx - hw, cy), (cx + hw, cy)],
                        fill=(0, int(190 * lf), int(240 * lf)), width=2)

        glow_blur = glow.filter(ImageFilter.GaussianBlur(radius=6))
        out_arr = np.clip(
            np.asarray(im, dtype=np.int16)
            + np.asarray(glow, dtype=np.int16)
            + (np.asarray(glow_blur, dtype=np.int16) * 7) // 10,
            0, 255,
        ).astype(np.uint8)
        Image.fromarray(out_arr, mode="RGB").save(out_dir / f"f_{i:03d}.png")


def make_shutdown_frames(bg_img: Image.Image, accent_y: int, out_dir: Path) -> None:
    bg_arr = np.asarray(bg_img.convert("RGB"), dtype=np.float32)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    for i in range(SHUT_FRAMES):
        t = i / float(SHUT_FRAMES - 1)
        if i == SHUT_FRAMES - 1:
            Image.new("RGB", (W, H), (0, 0, 0)).save(out_dir / f"s_{i:03d}.png")
            continue
        fade = 1.0 - ease_in_out_cubic(min(1.0, t / 0.72))
        half_h = max(1.0, (1.0 - ease_in_out_cubic(min(1.0, t / 0.85))) * 320.0)
        band = np.clip(1.0 - (np.abs(yy - accent_y) - half_h * 0.7) / (half_h * 0.35 + 4.0), 0.0, 1.0)
        canvas = (bg_arr * fade * band[..., None]).astype(np.uint8)
        im = Image.fromarray(canvas, mode="RGB")
        if 0.10 <= t <= 0.90:
            lf = math.sin(((t - 0.10) / 0.80) * math.pi)
            hw = int((1.0 - ease_in_out_cubic((t - 0.10) / 0.80)) * 490)
            d = ImageDraw.Draw(im)
            d.line([(512 - hw, accent_y), (512 + hw, accent_y)],
                   fill=(0, int(220 * lf), int(255 * lf)), width=2)
        im.save(out_dir / f"s_{i:03d}.png")


def main() -> None:
    specs = [
        ("cf6hva", make_cf6hva_boot_frames, 134),
        ("vbox",   make_vbox_boot_frames,   208),
    ]
    for name, fn, acc_y in specs:
        tdir = ROOT / "themes" / name
        bg_path = tdir / "wallpaper" / "home_bg.png"
        anim_dir = tdir / "anim"
        anim_dir.mkdir(parents=True, exist_ok=True)
        bg = Image.open(bg_path).convert("RGB").resize((W, H))
        with tempfile.TemporaryDirectory(prefix=f"hk-anim-{name}-") as tmp:
            td = Path(tmp)
            fn(bg, td)
            encode_boot_mkv(td, anim_dir / "boot.mkv")
            make_shutdown_frames(bg, acc_y, td)
            encode_shutdown_h264(td, anim_dir / "shutdown.h264")


if __name__ == "__main__":
    main()
