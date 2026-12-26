#!/usr/bin/env python3
"""Build authentic Worms World Party Remastered Android launcher icons from retail Title.bmp.

Uses graphics/NewGfx/Intro/Title.bmp (720x580 HD artwork of the 3 WWP Worms bursting
out of a golden ring) composited onto a vibrant WWP sky-blue sunburst backdrop.
Writes Android mipmap resources into gitignored inputs/res/ so zero retail artwork
is ever committed to git.
"""

from __future__ import annotations

import argparse
import math
from collections import deque
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter

# Adaptive icon layer sizes (108dp per Android spec)
ADAPTIVE_DENSITIES = {
    "mipmap-mdpi": 108,
    "mipmap-hdpi": 162,
    "mipmap-xhdpi": 216,
    "mipmap-xxhdpi": 324,
    "mipmap-xxxhdpi": 432,
}

# Legacy launcher icon sizes (48dp per Android spec)
LEGACY_DENSITIES = {
    "mipmap-mdpi": 48,
    "mipmap-hdpi": 72,
    "mipmap-xhdpi": 96,
    "mipmap-xxhdpi": 144,
    "mipmap-xxxhdpi": 192,
}


def find_title_bmp(game_dir: Path) -> Path:
    candidates = [
        game_dir / "graphics" / "NewGfx" / "Intro" / "Title.bmp",
        game_dir / "Graphics" / "NewGfx" / "Intro" / "Title.bmp",
    ]
    for p in candidates:
        if p.exists():
            return p
    for p in game_dir.rglob("*"):
        if p.is_file() and p.name.lower() == "title.bmp" and "intro" in str(p.parent).lower():
            return p
    raise FileNotFoundError(f"Could not find graphics/NewGfx/Intro/Title.bmp under {game_dir}")


def extract_title_rgba(bmp_path: Path) -> Image.Image:
    """Flood-fill exterior black key color from Title.bmp while keeping interior black outlines intact."""
    img = Image.open(bmp_path).convert("RGBA")
    w, h = img.size
    px = img.load()

    bg = bytearray(w * h)
    q: deque[tuple[int, int]] = deque()

    def is_key(x: int, y: int) -> bool:
        r, g, b, _ = px[x, y]
        return r <= 12 and g <= 12 and b <= 12

    for x in range(w):
        if is_key(x, 0):
            bg[x] = 1
            q.append((x, 0))
        if is_key(x, h - 1):
            bg[(h - 1) * w + x] = 1
            q.append((x, h - 1))
    for y in range(1, h - 1):
        if is_key(0, y):
            bg[y * w] = 1
            q.append((0, y))
        if is_key(w - 1, y):
            bg[y * w + (w - 1)] = 1
            q.append((w - 1, y))

    while q:
        cx, cy = q.popleft()
        for nx, ny in ((cx - 1, cy), (cx + 1, cy), (cx, cy - 1), (cx, cy + 1)):
            if 0 <= nx < w and 0 <= ny < h:
                idx = ny * w + nx
                if not bg[idx] and is_key(nx, ny):
                    bg[idx] = 1
                    q.append((nx, ny))

    # Clear exterior background pixels
    for y in range(h):
        row = y * w
        for x in range(w):
            if bg[row + x]:
                px[x, y] = (0, 0, 0, 0)

    # Soften 1px anti-aliased fringe against black key color to eliminate dark halo
    for y in range(1, h - 1):
        row = y * w
        for x in range(1, w - 1):
            if bg[row + x]:
                continue
            if (bg[row + x - 1] or bg[row + x + 1] or
                    bg[(y - 1) * w + x] or bg[(y + 1) * w + x]):
                r, g, b, _ = px[x, y]
                mx = max(r, g, b)
                if mx < 64:
                    alpha = int((mx / 64.0) * 235)
                    scale = 255.0 / max(mx, 1)
                    nr = min(255, int(r * min(scale, 1.8)))
                    ng = min(255, int(g * min(scale, 1.8)))
                    nb = min(255, int(b * min(scale, 1.8)))
                    px[x, y] = (nr, ng, nb, alpha)

    bbox = img.getbbox()
    if bbox:
        img = img.crop(bbox)
    return img


def render_wwp_sunburst(size: int) -> Image.Image:
    """Render a crisp WWP Remastered sky-blue radial sunburst with warm golden center glow."""
    img = Image.new("RGBA", (size, size))
    px = img.load()
    cx = (size - 1) * 0.5
    cy = (size - 1) * 0.48
    max_r = size * 0.72
    num_rays = 16

    for y in range(size):
        dy = y - cy
        for x in range(size):
            dx = x - cx
            dist = min(1.0, math.hypot(dx, dy) / max_r)
            angle = math.atan2(dy, dx)

            # Smooth radial sky gradient: bright cyan-blue center -> royal azure -> deep cobalt
            if dist < 0.45:
                u = dist / 0.45
                r = 86 + (28 - 86) * u
                g = 204 + (128 - 204) * u
                b = 255 + (226 - 255) * u
            else:
                u = (dist - 0.45) / 0.55
                r = 28 + (10 - 28) * u
                g = 128 + (52 - 128) * u
                b = 226 + (138 - 226) * u

            # Subtle sunburst rays (strongest in mid-ring)
            ray = 0.5 + 0.5 * math.cos(angle * num_rays)
            ray_smooth = ray * ray
            ray_strength = 26.0 * (1.0 - 0.35 * dist) * (0.25 + 0.75 * min(1.0, dist * 3.0))
            r += ray_strength * ray_smooth * 0.75
            g += ray_strength * ray_smooth * 0.95
            b += ray_strength * ray_smooth * 1.10

            # Warm golden halo behind the central ring
            if dist < 0.42:
                glow = (1.0 - dist / 0.42) ** 2.2
                r += 85.0 * glow
                g += 62.0 * glow
                b += 12.0 * glow

            px[x, y] = (
                max(0, min(255, int(r))),
                max(0, min(255, int(g))),
                max(0, min(255, int(b))),
                255,
            )
    return img


def compose_foreground(trio: Image.Image, canvas_size: int, fill_frac: float) -> Image.Image:
    """Place the 3-Worms Title artwork cleanly inside the icon canvas with subtle drop shadow."""
    tw, th = trio.size
    max_dim = int(round(canvas_size * fill_frac))
    scale = min(max_dim / tw, max_dim / th)
    nw = max(1, int(round(tw * scale)))
    nh = max(1, int(round(th * scale)))
    scaled = trio.resize((nw, nh), Image.Resampling.LANCZOS)

    layer = Image.new("RGBA", (canvas_size, canvas_size), (0, 0, 0, 0))
    px = (canvas_size - nw) // 2
    py = (canvas_size - nh) // 2 + int(round(canvas_size * 0.01))

    # Crisp dark-navy drop shadow so the Worms pop off the sky-blue rays
    alpha = scaled.getchannel("A")
    shadow = Image.new("RGBA", (nw, nh), (6, 22, 64, 0))
    shadow.putalpha(alpha.point(lambda a: int(a * 0.52)))
    shadow_layer = Image.new("RGBA", (canvas_size, canvas_size), (0, 0, 0, 0))
    off = max(2, int(round(canvas_size * 0.018)))
    shadow_layer.paste(shadow, (px + off // 2, py + off), shadow)
    shadow_layer = shadow_layer.filter(ImageFilter.GaussianBlur(radius=max(1.5, canvas_size * 0.018)))

    layer = Image.alpha_composite(layer, shadow_layer)
    layer.paste(scaled, (px, py), scaled)
    return layer


def make_rounded_mask(size: int, radius_frac: float) -> Image.Image:
    mask = Image.new("L", (size, size), 0)
    draw = ImageDraw.Draw(mask)
    r = int(round(size * radius_frac))
    draw.rounded_rectangle((0, 0, size - 1, size - 1), radius=r, fill=255)
    return mask


def make_circle_mask(size: int) -> Image.Image:
    mask = Image.new("L", (size, size), 0)
    draw = ImageDraw.Draw(mask)
    draw.ellipse((0, 0, size - 1, size - 1), fill=255)
    return mask


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir", type=Path, help="Path to Worms World Party Remastered game directory")
    ap.add_argument("out_res_dir", type=Path, help="Output Android res directory (e.g. inputs/res)")
    ap.add_argument("--preview", type=Path, default=None, help="Optional 512x512 composite preview PNG path")
    args = ap.parse_args()

    title_bmp = find_title_bmp(args.game_dir.resolve())
    trio = extract_title_rgba(title_bmp)

    # Build master 512x512 adaptive background + foreground (68% safe-zone fill so nothing ever clips)
    master_bg = render_wwp_sunburst(512)
    master_fg = compose_foreground(trio, 512, fill_frac=0.66)

    # Full-bleed legacy icon master (larger fill inside rounded-square/circle since no 108->72 crop)
    legacy_fg = compose_foreground(trio, 512, fill_frac=0.88)
    legacy_full = Image.alpha_composite(master_bg, legacy_fg)

    out_res = args.out_res_dir.resolve()
    for folder, px in ADAPTIVE_DENSITIES.items():
        d = out_res / folder
        d.mkdir(parents=True, exist_ok=True)
        master_bg.resize((px, px), Image.Resampling.LANCZOS).save(d / "ic_wwp_bg.png", optimize=True)
        master_fg.resize((px, px), Image.Resampling.LANCZOS).save(d / "ic_wwp_fg.png", optimize=True)

    sq_mask_512 = make_rounded_mask(512, 0.22)
    rd_mask_512 = make_circle_mask(512)
    legacy_sq = legacy_full.copy()
    legacy_sq.putalpha(sq_mask_512)
    legacy_rd = legacy_full.copy()
    legacy_rd.putalpha(rd_mask_512)

    for folder, px in LEGACY_DENSITIES.items():
        d = out_res / folder
        d.mkdir(parents=True, exist_ok=True)
        legacy_sq.resize((px, px), Image.Resampling.LANCZOS).save(d / "ic_launcher.png", optimize=True)
        legacy_rd.resize((px, px), Image.Resampling.LANCZOS).save(d / "ic_launcher_round.png", optimize=True)

    if args.preview:
        args.preview.parent.mkdir(parents=True, exist_ok=True)
        legacy_sq.save(args.preview, optimize=True)

    print(f"[build_wwp_icon] Generated Option A WWP icons from {title_bmp.name} -> {out_res}")


if __name__ == "__main__":
    main()
