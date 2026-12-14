#!/usr/bin/env python3
"""gen_assets.py — generates HyenaOS' original artwork (wallpapers, app icons,
menu-bar symbols, user avatar) as PNG files under build/assets/.

Everything is drawn procedurally (numpy + PIL) with 4x supersampling and Lanczos
downscaling, so the output is crisp and anti-aliased.  No third-party artwork.

Usage: python3 tools/gen_assets.py [outdir]   (default: build/assets)
"""
import math, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "assets")
FONTS = os.path.join(ROOT, "assets", "fonts")
SS = 4  # supersampling factor

def hexc(h, a=255):
    h = h.lstrip("#")
    return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16), a)

def lerp(a, b, t):
    return a + (b - a) * t

def save(img, *parts):
    path = os.path.join(OUT, *parts)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    img.save(path, optimize=True)
    return path

# ─────────────────────────────────────────────────────────────────────────────
# Wallpaper: "Savanna Dusk" — layered ridges at sunset with acacia silhouettes.
# ─────────────────────────────────────────────────────────────────────────────
def gradient_stops(stops, n):
    """stops: list of (pos 0..1, (r,g,b)) → array (n, 3) float."""
    out = np.zeros((n, 3), np.float32)
    ys = np.linspace(0, 1, n)
    for i in range(len(stops) - 1):
        p0, c0 = stops[i]
        p1, c1 = stops[i + 1]
        m = (ys >= p0) & (ys <= p1)
        t = ((ys[m] - p0) / max(p1 - p0, 1e-6))[:, None]
        t = t * t * (3 - 2 * t)  # smooth interpolation between stops
        out[m] = np.array(c0, np.float32) * (1 - t) + np.array(c1, np.float32) * t
    return out

def ridge(xs, W, seed, base, amp, waves):
    rng = np.random.default_rng(seed)
    y = np.full_like(xs, base, dtype=np.float64)
    for (freq, a) in waves:
        ph = rng.uniform(0, 2 * math.pi)
        y += a * amp * np.sin(xs / W * 2 * math.pi * freq + ph)
    return y

def wallpaper(W=1920, H=1080, variant="dusk"):
    if variant == "dusk":
        sky = [(0.00, (16, 18, 48)), (0.30, (44, 34, 96)), (0.52, (110, 54, 120)),
               (0.66, (196, 92, 120)), (0.76, (244, 150, 104)), (0.84, (255, 196, 140))]
        sun = (0.66, 0.73, (255, 220, 170))
        ridges = [((150, 76, 118), 0.70), ((104, 52, 100), 0.76),
                  ((66, 34, 78), 0.83), ((36, 20, 52), 0.90), ((18, 11, 30), 0.97)]
    else:  # "night"
        sky = [(0.00, (6, 8, 22)), (0.40, (14, 22, 52)), (0.65, (30, 46, 92)),
               (0.80, (64, 84, 140)), (0.86, (96, 112, 160))]
        sun = (0.30, 0.22, (230, 236, 255))  # moon
        ridges = [((50, 62, 108), 0.72), ((36, 46, 84), 0.78),
                  ((24, 30, 60), 0.85), ((14, 18, 40), 0.92), ((8, 10, 24), 0.98)]
    w, h = W, H
    img = np.zeros((h, w, 3), np.float32)
    img[:] = gradient_stops(sky, h)[:, None, :]

    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    # stars (upper sky only), deterministic
    rng = np.random.default_rng(7)
    ns = 420 if variant == "dusk" else 900
    sx = rng.uniform(0, w, ns); sy = rng.uniform(0, h * 0.55, ns) ** 1.0
    sb = rng.uniform(0.15, 0.9, ns) * (1 - sy / (h * 0.55)) ** 1.5
    for x, y, b in zip(sx, sy, sb):
        xi, yi = int(x), int(y)
        if 0 <= xi < w and 0 <= yi < h:
            img[yi, xi] = img[yi, xi] * (1 - b) + np.array([255, 245, 235]) * b
    # sun / moon with a wide glow
    cx, cy, scol = sun[0] * w, sun[1] * h, np.array(sun[2], np.float32)
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    glow = np.exp(-(d / (w * 0.22)) ** 2) * 0.55 + np.exp(-(d / (w * 0.07)) ** 2) * 0.35
    img = img + (scol - img) * np.clip(glow, 0, 1)[..., None]
    disk_r = w * (0.046 if variant == "dusk" else 0.028)
    disk = np.clip(disk_r + 0.75 - d, 0, 1)
    img = img * (1 - disk[..., None]) + scol * disk[..., None]

    # ridges, back to front, with atmospheric haze toward the sun
    xs = np.arange(w, dtype=np.float64)
    horizon_col = gradient_stops(sky, h)[int(h * 0.80)]
    for i, (col, base) in enumerate(ridges):
        yline = ridge(xs, w, 100 + i, base * h, h * (0.030 + 0.012 * i),
                      [(1.3, 1.0), (2.9, 0.45), (6.1, 0.18), (13.0, 0.05)])
        mask = (yy >= yline[None, :].astype(np.float32))
        # AA edge: fractional coverage on the boundary row
        frac = np.clip(yy - yline[None, :] + 0.5, 0, 1)
        haze = 0.38 * (1 - i / len(ridges))
        c = np.array(col, np.float32) * (1 - haze) + horizon_col * haze
        # vertical shading inside each ridge
        depth = np.clip((yy - yline[None, :]) / (h * 0.25), 0, 1)
        shade = c[None, None, :] * (1 - 0.35 * depth[..., None])
        img = img * (1 - frac[..., None]) + shade * frac[..., None]
        if i == 2 and variant == "dusk":
            mid = img
    out = Image.fromarray(np.clip(img + rng.uniform(-1.2, 1.2, img.shape), 0, 255).astype(np.uint8))

    # acacia silhouettes (supersampled vector drawing)
    big = Image.new("RGBA", (w * SS, h * SS), (0, 0, 0, 0))
    dr = ImageDraw.Draw(big)
    tree_col = (24, 14, 34, 255) if variant == "dusk" else (10, 12, 28, 255)
    def acacia(x, ground, s):
        x, ground, s = x * SS, ground * SS, s * SS
        # trunk: two leaning branches meeting low
        dr.line([(x, ground), (x - 6 * s, ground - 55 * s)], fill=tree_col, width=int(5 * s))
        dr.line([(x, ground - 20 * s), (x + 18 * s, ground - 60 * s)], fill=tree_col, width=int(4 * s))
        dr.line([(x - 2 * s, ground - 35 * s), (x - 26 * s, ground - 58 * s)], fill=tree_col, width=int(3 * s))
        # flat umbrella crown made of overlapping ellipses
        for (dx, dy, rx, ry) in [(-34, -66, 34, 9), (0, -71, 46, 11), (30, -64, 36, 9),
                                 (-12, -62, 40, 8), (52, -60, 20, 6), (-58, -60, 18, 5)]:
            dr.ellipse([x + (dx - rx) * s, ground + (dy - ry) * s,
                        x + (dx + rx) * s, ground + (dy + ry) * s], fill=tree_col)
    ground_y = lambda fx: ridge(np.array([fx * w]), w, 103, ridges[3][1] * h, h * (0.030 + 0.036),
                                [(1.3, 1.0), (2.9, 0.45), (6.1, 0.18), (13.0, 0.05)])[0]
    acacia(0.18 * w, ground_y(0.18) + 6, 1.25)
    acacia(0.80 * w, ground_y(0.80) + 6, 0.9)
    acacia(0.86 * w, ground_y(0.86) + 8, 0.6)
    small = big.resize((w, h), Image.LANCZOS)
    out = out.convert("RGBA")
    out.alpha_composite(small)
    return out.convert("RGB")

# ─────────────────────────────────────────────────────────────────────────────
# Icons: superellipse ("squircle") tiles with gradients, drawn at 4x.
# ─────────────────────────────────────────────────────────────────────────────
N = 512            # master canvas
BODY = 0.86        # tile size relative to canvas (rest: shadow margin)

def squircle_mask(size, n=5.0):
    s = size
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    u = (xx + 0.5) / s * 2 - 1
    v = (yy + 0.5) / s * 2 - 1
    f = np.abs(u) ** n + np.abs(v) ** n
    # soft edge ≈ 1.5px at master scale
    edge = np.clip((1 - f) * s / 6.0, 0, 1)
    return Image.fromarray((edge * 255).astype(np.uint8))

def vgrad(size, top, bot):
    a = np.linspace(0, 1, size)[:, None, None]
    t = np.array(top, np.float32)[None, None, :]
    b = np.array(bot, np.float32)[None, None, :]
    g = t * (1 - a) + b * a
    g = np.repeat(g, size, axis=1)
    return Image.fromarray(g.astype(np.uint8), "RGBA")

def tile(top, bot):
    """Returns (canvas RGBA N×N, body box, draw) with a gradient squircle + shadow."""
    canvas = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    bs = int(N * BODY)
    off = (N - bs) // 2
    mask = squircle_mask(bs)
    # drop shadow
    sh = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    shm = Image.new("L", (N, N), 0)
    shm.paste(mask, (off, off + int(N * 0.018)))
    shm = shm.filter(ImageFilter.GaussianBlur(N * 0.018))
    sh.putalpha(shm.point(lambda v: v * 0.45))
    canvas.alpha_composite(sh)
    body = vgrad(bs, hexc(top), hexc(bot))
    # subtle top sheen
    sheen = Image.new("RGBA", (bs, bs), (255, 255, 255, 0))
    sd = ImageDraw.Draw(sheen)
    sd.ellipse([-bs * 0.3, -bs * 0.95, bs * 1.3, bs * 0.42], fill=(255, 255, 255, 26))
    body.alpha_composite(sheen)
    body.putalpha(mask)
    canvas.alpha_composite(body, (off, off))
    # hairline inner border for definition
    rim = Image.new("RGBA", (bs, bs), (255, 255, 255, 0))
    inner = squircle_mask(bs - 6).resize((bs - 6, bs - 6))
    ring = Image.new("L", (bs, bs), 0); ring.paste(mask, (0, 0))
    hole = Image.new("L", (bs, bs), 0); hole.paste(inner, (3, 3))
    ringa = np.clip(np.array(ring, np.int16) - np.array(hole, np.int16), 0, 255).astype(np.uint8)
    rim.putalpha(Image.fromarray((ringa * 0.22).astype(np.uint8)))
    canvas.alpha_composite(rim, (off, off))
    return canvas, (off, off, off + bs, off + bs)

def layer():
    im = Image.new("RGBA", (N * SS // 2, N * SS // 2), (0, 0, 0, 0))  # 2x layer for vector parts
    return im, ImageDraw.Draw(im), SS // 2

def flatten(canvas, lay):
    canvas.alpha_composite(lay.resize((N, N), Image.LANCZOS))

def font(name, px):
    return ImageFont.truetype(os.path.join(FONTS, name), px)

def icon_terminal():
    c, (x0, y0, x1, y1) = tile("#3a3f4b", "#121419")
    lay, d, k = layer()
    bs = x1 - x0
    f = font("JetBrainsMono-Bold.ttf", int(bs * 0.30 * k))
    d.text(((x0 + bs * 0.18) * k, (y0 + bs * 0.22) * k), ">_", font=f, fill=(236, 240, 245, 255))
    # status dot row like a tiny window bar
    for i, col in enumerate(["#ff5f57", "#febc2e", "#28c840"]):
        cx = (x0 + bs * (0.16 + i * 0.085)) * k; cy = (y0 + bs * 0.12) * k; r = bs * 0.028 * k
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=hexc(col))
    flatten(c, lay); return c

def icon_files():
    c, (x0, y0, x1, y1) = tile("#7cc4ff", "#2f7fe0")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    d.rounded_rectangle([X(0.16), Y(0.26), X(0.50), Y(0.40)], radius=bs * 0.05 * k, fill=(210, 236, 255, 255))
    d.rounded_rectangle([X(0.16), Y(0.32), X(0.84), Y(0.76)], radius=bs * 0.06 * k, fill=(196, 228, 255, 255))
    d.rounded_rectangle([X(0.16), Y(0.38), X(0.84), Y(0.78)], radius=bs * 0.06 * k, fill=(255, 255, 255, 255))
    d.rounded_rectangle([X(0.16), Y(0.38), X(0.84), Y(0.44)], radius=bs * 0.03 * k, fill=(232, 244, 255, 255))
    flatten(c, lay); return c

def icon_web():
    c, (x0, y0, x1, y1) = tile("#ffffff", "#dfe6f0")
    lay, d, k = layer(); bs = x1 - x0
    cx, cy, r = (x0 + bs / 2) * k, (y0 + bs / 2) * k, bs * 0.34 * k
    # globe body gradient via concentric ellipses
    for i in range(60, 0, -1):
        t = i / 60
        col = (int(lerp(40, 110, 1 - t)), int(lerp(120, 200, 1 - t)), int(lerp(235, 255, 1 - t)), 255)
        rr = r * t
        d.ellipse([cx - rr - (1 - t) * r * 0.25, cy - rr - (1 - t) * r * 0.25,
                   cx + rr - (1 - t) * r * 0.25, cy + rr - (1 - t) * r * 0.25], fill=col)
    d.ellipse([cx - r, cy - r, cx + r, cy + r], outline=(255, 255, 255, 230), width=int(bs * 0.012 * k))
    lw = int(bs * 0.013 * k); wcol = (255, 255, 255, 200)
    for fr in (0.36, 0.72):
        d.ellipse([cx - r * fr, cy - r, cx + r * fr, cy + r], outline=wcol, width=lw)
    d.line([cx, cy - r, cx, cy + r], fill=wcol, width=lw)
    for fy in (-0.5, 0, 0.5):
        yy = cy + r * fy; half = r * math.sqrt(1 - fy * fy)
        d.line([cx - half, yy, cx + half, yy], fill=wcol, width=lw)
    flatten(c, lay); return c

def icon_text():
    c, (x0, y0, x1, y1) = tile("#fffaf0", "#f1e3b8")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    for i in range(6):
        y = 0.30 + i * 0.085
        d.line([X(0.20), Y(y), X(0.80 if i % 3 != 2 else 0.58), Y(y)], fill=(170, 160, 140, 255), width=int(bs * 0.014 * k))
    d.line([X(0.20), Y(0.20), X(0.62), Y(0.20)], fill=(60, 60, 70, 255), width=int(bs * 0.03 * k))
    # pencil
    p0, p1 = (X(0.42), Y(0.82)), (X(0.84), Y(0.40))
    d.line([p0, p1], fill=(255, 176, 32, 255), width=int(bs * 0.075 * k))
    d.line([(X(0.79), Y(0.45)), p1], fill=(240, 120, 120, 255), width=int(bs * 0.075 * k))
    d.polygon([(X(0.36), Y(0.88)), (X(0.40), Y(0.76)), (X(0.48), Y(0.84))], fill=(240, 214, 170, 255))
    d.polygon([(X(0.36), Y(0.88)), (X(0.375), Y(0.835)), (X(0.405), Y(0.865))], fill=(50, 50, 50, 255))
    flatten(c, lay); return c

def gear(d, cx, cy, r_out, r_in, teeth, hole, col, bg):
    pts = []
    for i in range(teeth * 4):
        a = i / (teeth * 4) * 2 * math.pi
        rr = r_out if (i % 4) in (1, 2) else r_in
        pts.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
    d.polygon(pts, fill=col)
    d.ellipse([cx - r_in * 0.98, cy - r_in * 0.98, cx + r_in * 0.98, cy + r_in * 0.98], fill=col)
    d.ellipse([cx - hole, cy - hole, cx + hole, cy + hole], fill=bg)

def icon_settings():
    c, (x0, y0, x1, y1) = tile("#9a9aa2", "#55555c")
    lay, d, k = layer(); bs = x1 - x0
    cx, cy = (x0 + bs / 2) * k, (y0 + bs / 2) * k
    gear(d, cx, cy, bs * 0.36 * k, bs * 0.29 * k, 12, bs * 0.10 * k, (236, 236, 240, 255), (0, 0, 0, 0))
    d.ellipse([cx - bs * 0.2 * k, cy - bs * 0.2 * k, cx + bs * 0.2 * k, cy + bs * 0.2 * k], outline=(150, 150, 158, 255), width=int(bs * 0.03 * k))
    d.ellipse([cx - bs * 0.1 * k, cy - bs * 0.1 * k, cx + bs * 0.1 * k, cy + bs * 0.1 * k], fill=(110, 110, 118, 255))
    flatten(c, lay); return c

def icon_photos():
    c, (x0, y0, x1, y1) = tile("#ffffff", "#e9e9ee")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    d.rounded_rectangle([X(0.14), Y(0.20), X(0.86), Y(0.80)], radius=bs * 0.06 * k, fill=(120, 190, 255, 255))
    d.rounded_rectangle([X(0.14), Y(0.20), X(0.86), Y(0.48)], radius=bs * 0.06 * k, fill=(150, 205, 255, 255))
    d.ellipse([X(0.62), Y(0.28), X(0.76), Y(0.42)], fill=(255, 214, 90, 255))
    d.polygon([(X(0.14), Y(0.80)), (X(0.38), Y(0.44)), (X(0.56), Y(0.70)), (X(0.66), Y(0.58)), (X(0.86), Y(0.80))], fill=(64, 168, 96, 255))
    d.polygon([(X(0.38), Y(0.44)), (X(0.45), Y(0.54)), (X(0.31), Y(0.54))], fill=(240, 250, 255, 255))
    flatten(c, lay); return c

def icon_calc():
    c, (x0, y0, x1, y1) = tile("#ffab3d", "#f26b00")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    f = font("Inter-Bold.ttf", int(bs * 0.2 * k))
    for i, (sym, gx, gy) in enumerate([("+", 0.2, 0.2), ("−", 0.53, 0.2), ("×", 0.2, 0.53), ("=", 0.53, 0.53)]):
        d.rounded_rectangle([X(gx), Y(gy), X(gx + 0.27), Y(gy + 0.27)], radius=bs * 0.06 * k,
                            fill=(255, 255, 255, 235 if i < 3 else 255))
        tw = d.textlength(sym, font=f)
        d.text((X(gx + 0.135) - tw / 2, Y(gy + 0.015)), sym, font=f, fill=(242, 110, 0, 255))
    flatten(c, lay); return c

def icon_clock():
    c, (x0, y0, x1, y1) = tile("#2c2c30", "#111114")
    lay, d, k = layer(); bs = x1 - x0
    cx, cy, r = (x0 + bs / 2) * k, (y0 + bs / 2) * k, bs * 0.36 * k
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(250, 250, 250, 255))
    for i in range(12):
        a = i / 12 * 2 * math.pi
        r0 = r * (0.80 if i % 3 else 0.74)
        d.line([cx + r0 * math.sin(a), cy - r0 * math.cos(a), cx + r * 0.9 * math.sin(a), cy - r * 0.9 * math.cos(a)],
               fill=(30, 30, 30, 255), width=int(bs * (0.016 if i % 3 else 0.026) * k))
    def hand(angle_deg, length, width, col):
        a = math.radians(angle_deg)
        d.line([cx, cy, cx + length * math.sin(a), cy - length * math.cos(a)], fill=col, width=int(width))
    hand(300, r * 0.5, bs * 0.035 * k, (20, 20, 20, 255))
    hand(60, r * 0.72, bs * 0.025 * k, (20, 20, 20, 255))
    hand(200, r * 0.78, bs * 0.012 * k, (255, 120, 0, 255))
    d.ellipse([cx - bs * 0.025 * k, cy - bs * 0.025 * k, cx + bs * 0.025 * k, cy + bs * 0.025 * k], fill=(255, 120, 0, 255))
    flatten(c, lay); return c

def icon_activity():
    c, (x0, y0, x1, y1) = tile("#2a2d34", "#0f1114")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    for i in range(1, 5):
        d.line([X(0.14), Y(0.2 + i * 0.14), X(0.86), Y(0.2 + i * 0.14)], fill=(60, 66, 76, 255), width=int(bs * 0.006 * k))
    pts = [(0.14, 0.62), (0.30, 0.62), (0.38, 0.40), (0.47, 0.78), (0.56, 0.30), (0.64, 0.62), (0.86, 0.62)]
    d.line([(X(a), Y(b)) for a, b in pts], fill=(60, 230, 120, 255), width=int(bs * 0.035 * k), joint="curve")
    flatten(c, lay); return c

def icon_launchpad():
    c, (x0, y0, x1, y1) = tile("#7d8596", "#3f4552")
    lay, d, k = layer(); bs = x1 - x0
    cols = ["#ff5f57", "#febc2e", "#28c840", "#0a84ff", "#bf5af2", "#ff9f0a", "#64d2ff", "#ff375f", "#30d158"]
    for i, col in enumerate(cols):
        gx, gy = i % 3, i // 3
        X0 = (x0 + bs * (0.2 + gx * 0.215)) * k; Y0 = (y0 + bs * (0.2 + gy * 0.215)) * k
        s = bs * 0.17 * k
        d.rounded_rectangle([X0, Y0, X0 + s, Y0 + s], radius=s * 0.28, fill=hexc(col))
    flatten(c, lay); return c

def icon_games():
    c, (x0, y0, x1, y1) = tile("#ff4d6d", "#a3002f")
    lay, d, k = layer(); bs = x1 - x0
    X = lambda v: (x0 + bs * v) * k; Y = lambda v: (y0 + bs * v) * k
    d.rounded_rectangle([X(0.16), Y(0.36), X(0.84), Y(0.66)], radius=bs * 0.15 * k, fill=(255, 255, 255, 255))
    d.ellipse([X(0.16), Y(0.44), X(0.40), Y(0.76)], fill=(255, 255, 255, 255))
    d.ellipse([X(0.60), Y(0.44), X(0.84), Y(0.76)], fill=(255, 255, 255, 255))
    red = (200, 20, 60, 255)
    d.rectangle([X(0.26), Y(0.47), X(0.30), Y(0.59)], fill=red)
    d.rectangle([X(0.22), Y(0.51), X(0.34), Y(0.55)], fill=red)
    for (a, b) in [(0.66, 0.47), (0.72, 0.53), (0.66, 0.59), (0.60, 0.53)]:
        r = bs * 0.028
        d.ellipse([X(a) - r * k, Y(b) - r * k, X(a) + r * k, Y(b) + r * k], fill=red)
    flatten(c, lay); return c

def icon_trash():
    c = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    lay, d, k = layer()
    X = lambda v: N * v * k; Y = lambda v: N * v * k
    body = [(X(0.24), Y(0.24)), (X(0.76), Y(0.24)), (X(0.70), Y(0.92)), (X(0.30), Y(0.92))]
    d.polygon(body, fill=(225, 228, 236, 200))
    for i in range(5):
        xa = 0.33 + i * 0.085
        d.line([X(xa), Y(0.32), X(xa + (0.5 - xa) * 0.12), Y(0.86)], fill=(170, 175, 188, 220), width=int(N * 0.014 * k))
    d.rounded_rectangle([X(0.20), Y(0.17), X(0.80), Y(0.25)], radius=N * 0.03 * k, fill=(240, 242, 248, 235))
    flatten(c, lay)
    sh = c.split()[3].filter(ImageFilter.GaussianBlur(8))
    shadow = Image.new("RGBA", (N, N), (0, 0, 0, 0)); shadow.putalpha(sh.point(lambda v: v * 0.4))
    out = Image.new("RGBA", (N, N), (0, 0, 0, 0)); out.alpha_composite(shadow, (0, 8)); out.alpha_composite(c)
    return out

# ─────────────────────────────────────────────────────────────────────────────
# Monochrome symbols (white + alpha) rendered directly at their target size.
# ─────────────────────────────────────────────────────────────────────────────
def symbol(size, painter):
    big = Image.new("RGBA", (size * 8, size * 8), (0, 0, 0, 0))
    painter(ImageDraw.Draw(big), size * 8)
    return big.resize((size, size), Image.LANCZOS)

def sym_wifi(d, S):
    cx, cy = S * 0.5, S * 0.86
    for i, r in enumerate([0.80, 0.56, 0.32]):
        rr = S * r
        d.pieslice([cx - rr, cy - rr, cx + rr, cy + rr], 225, 315, fill=(255, 255, 255, 255))
        ri = rr - S * 0.13
        d.pieslice([cx - ri, cy - ri, cx + ri, cy + ri], 225, 315, fill=(0, 0, 0, 0))
    d.ellipse([cx - S * 0.1, cy - S * 0.1, cx + S * 0.1, cy + S * 0.1], fill=(255, 255, 255, 255))

def sym_search(d, S):
    w = int(S * 0.12)
    d.ellipse([S * 0.12, S * 0.10, S * 0.68, S * 0.66], outline=(255, 255, 255, 255), width=w)
    d.line([S * 0.60, S * 0.58, S * 0.88, S * 0.86], fill=(255, 255, 255, 255), width=int(S * 0.14))

def sym_control(d, S):
    for i, y in enumerate((0.30, 0.70)):
        d.rounded_rectangle([S * 0.08, S * (y - 0.15), S * 0.92, S * (y + 0.15)], radius=S * 0.15,
                            outline=(255, 255, 255, 255), width=int(S * 0.08))
        kx = 0.30 if i == 0 else 0.70
        d.ellipse([S * (kx - 0.11), S * (y - 0.11), S * (kx + 0.11), S * (y + 0.11)], fill=(255, 255, 255, 255))

def sym_volume(d, S):
    d.polygon([(S * 0.08, S * 0.36), (S * 0.26, S * 0.36), (S * 0.50, S * 0.14), (S * 0.50, S * 0.86),
               (S * 0.26, S * 0.64), (S * 0.08, S * 0.64)], fill=(255, 255, 255, 255))
    for r in (0.20, 0.34):
        d.arc([S * (0.5 - r), S * (0.5 - r), S * (0.5 + r) + S * 0.1, S * (0.5 + r)], 300, 60,
              fill=(255, 255, 255, 255), width=int(S * 0.08))

# ── the HyenaOS logo: the hyena of assets/brand (tools/brand_svg.py) ──────────
import subprocess
BRAND = os.path.join(ROOT, "assets", "brand")

def svg_raster(path, size):
    """An SVG rendered by nanosvg (build/svg2png, built here if missing)."""
    tool = os.path.join(ROOT, "build", "svg2png")
    if not os.path.exists(tool):
        os.makedirs(os.path.dirname(tool), exist_ok=True)
        subprocess.run(["cc", "-O2", "-w", "-I" + os.path.join(ROOT, "vendor", "nanosvg"), "-o", tool,
                        os.path.join(ROOT, "tools", "svg2png.c"), "-lm"], check=True)
    raw = subprocess.run([tool, path, str(size)], check=True, stdout=subprocess.PIPE).stdout
    return Image.frombytes("RGBA", (size, size), raw)

def logo(size=256):
    """The hyena on a squircle of the Savanna Dusk sky."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import brand_svg
    S = size * SS
    arr = np.zeros((S, S, 4), np.float32)
    ys = np.linspace(0, 1, S)
    stops = [(o, np.array(hexc(c)[:3], np.float32)) for o, c in brand_svg.STOPS]
    for c in range(3):
        col = np.interp(ys, [o for o, _ in stops], [v[c] for _, v in stops])
        arr[:, :, c] = col[:, None]
    arr[:, :, 3] = 255
    bg = Image.fromarray(arr.astype(np.uint8), "RGBA")
    bg.alpha_composite(svg_raster(os.path.join(BRAND, "hyenaos-art.svg"), S))
    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, S - 1, S - 1], radius=S * brand_svg.RADIUS / 1024, fill=255)
    bg.putalpha(mask)
    return bg.resize((size, size), Image.LANCZOS)

def logo_symbol(size):
    """The menu-bar glyph: the hyena's head as one solid white shape, with only
    the eyes and nostrils cut out.  The drawing's pieces are separated by thin
    gaps (its outlines): everything the outside cannot reach is filled."""
    S = size * 8
    big = np.asarray(svg_raster(os.path.join(BRAND, "hyenaos-glyph.svg"), S), np.float32)
    opaque = big[:, :, 3] > 128
    holes = opaque & (big[:, :, 0] < 128)              # eyes, nostrils (drawn black)
    shape = Image.fromarray(((opaque) * 255).astype(np.uint8), "L")
    k = S // 40 | 1                                    # as wide as the drawing's outlines
    shape = shape.filter(ImageFilter.MaxFilter(k)).filter(ImageFilter.MinFilter(k))   # close the gaps
    pad = Image.new("L", (S + 2, S + 2), 0); pad.paste(shape, (1, 1))
    ImageDraw.floodfill(pad, (0, 0), 128)              # the outside
    inside = np.asarray(pad, np.uint8)[1:-1, 1:-1] != 128
    alpha = (inside & ~holes).astype(np.float32)
    out = np.zeros((S, S, 4), np.uint8); out[:, :, :3] = 255; out[:, :, 3] = (alpha * 255).astype(np.uint8)
    return Image.fromarray(out, "RGBA").resize((size, size), Image.LANCZOS)

def avatar(size=256):
    return logo(size)                                 # the default user picture is the logo

ICONS = {
    "terminal": icon_terminal, "files": icon_files, "web": icon_web, "text": icon_text,
    "settings": icon_settings, "photos": icon_photos, "calculator": icon_calc,
    "clock": icon_clock, "activity": icon_activity, "launchpad": icon_launchpad,
    "games": icon_games, "trash": icon_trash,
}

def main():
    os.makedirs(OUT, exist_ok=True)
    for v in ("dusk", "night"):
        print(save(wallpaper(variant=v), "wallpapers", "savanna-%s.png" % v))
    for name, fn in ICONS.items():
        master = fn()
        for sz in (256, 128, 64, 32):
            save(master.resize((sz, sz), Image.LANCZOS), "icons", "%s-%d.png" % (name, sz))
        print("icon", name)
    syms = {"wifi": sym_wifi, "search": sym_search, "control": sym_control, "volume": sym_volume}
    for name, fn in syms.items():
        for sz in (16, 18, 32):
            save(symbol(sz, fn), "symbols", "%s-%d.png" % (name, sz))
    for sz in (16, 18, 32):
        save(logo_symbol(sz), "symbols", "logo-%d.png" % sz)
    save(avatar(256), "avatar.png")
    save(logo(512), "logo.png")
    print("done →", OUT)

if __name__ == "__main__":
    main()
