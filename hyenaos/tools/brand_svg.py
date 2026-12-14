#!/usr/bin/env python3
"""Derives HyenaOS's logo and menu-bar glyph from the hyena drawing
(assets/brand/hyena-source.svg, from the author's snoutspace project):
the same shapes, recoloured with the "Savanna Dusk" palette.

    tools/brand_svg.py → assets/brand/hyenaos-{logo,art,glyph}.svg
"""
import os, re

HERE = os.path.dirname(os.path.abspath(__file__))
BRAND = os.path.join(HERE, "..", "assets", "brand")

# source colour → role
ROLE = {
    "rgb(135, 126, 255)": "sky",      # background, and the holes cut into the head
    "rgb(255, 255, 255)": "head",
    "rgb(212, 209, 255)": "fur",      # tuft, snout, neck shading
    "rgb(161, 154, 248)": "nose",
    "rgb(127, 120, 220)": "spot",
}
LOGO = {"head": "#fbf6f2", "fur": "#f2c08f", "nose": "#d57273", "spot": "#783b77", "dark": "#2a1430"}

def paths():
    s = open(os.path.join(BRAND, "hyena-source.svg")).read()
    for m in re.finditer(r"<path(.*?)/>", s, re.S):
        body = m.group(1)
        d = re.search(r'\sd="([^"]*)"', body).group(1)
        rest = body.replace(d, "")
        f = re.search(r'fill="([^"]*)"', rest) or re.search(r"fill:\s*([^;\"]+)", rest)
        nums = [float(x) for x in re.findall(r"-?\d+\.\d+", d)]
        xs, ys = nums[0::2], nums[1::2]
        area = (max(xs) - min(xs)) * (max(ys) - min(ys))
        yield " ".join(d.replace("&#10;", " ").replace("&#9;", " ").split()), f.group(1).strip() if f else "", (min(xs), min(ys), max(xs), max(ys)), area

def role(fill, bbox, area):
    if area < 50:
        return None                                   # tracing specks
    r = ROLE.get(fill, "head")
    if r == "sky" and bbox[2] - bbox[0] > 1000:
        return "background"
    return r

def is_sparkle(bbox):
    x0, y0, x1, y1 = bbox                             # small white stars around the head
    return (x1 - x0) < 100 and (y1 - y0) < 110 and (x0 > 820 or x1 < 180)

GRADIENT = ('<linearGradient id="dusk" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="0" y2="1024">'
            '<stop offset="0" stop-color="#1d1b48"/><stop offset=".42" stop-color="#4a2a6a"/>'
            '<stop offset=".74" stop-color="#b9566f"/><stop offset="1" stop-color="#f2a97c"/></linearGradient>')
STOPS = [(0, "#1d1b48"), (0.42, "#4a2a6a"), (0.74, "#b9566f"), (1, "#f2a97c")]   # the same, for gen_assets.py
RADIUS = 232                                          # of the 1024 squircle (the app icons' proportion)
SHIFT = 16                                            # the drawing is 1024×1008: its neck reaches the bottom

def main():
    art, glyph = [], []
    for d, fill, bbox, area in paths():
        r = role(fill, bbox, area)
        if r is None or r == "background": continue
        if r == "sky":                                # holes: ears show the sky, eyes and nostrils are dark
            small = (bbox[2] - bbox[0]) < 160 and (bbox[3] - bbox[1]) < 160
            art.append(f'<path fill="{LOGO["dark"] if small else "url(#dusk)"}" d="{d}"/>')
        else:
            art.append(f'<path fill="{LOGO[r]}" d="{d}"/>')
        if is_sparkle(bbox): continue
        # glyph (menu bar, 16–18 px): the head as a solid silhouette; only the eyes
        # and nostrils are cut out (black = transparent)
        small = (bbox[2] - bbox[0]) < 160 and (bbox[3] - bbox[1]) < 160
        cut = r == "sky" and bbox[1] < 700            # eyes, nostrils, inside of the ears
        glyph.append(f'<path fill="{"#000" if cut else "#fff"}" d="{d}"/>')
    head = 'viewBox="0 0 1024 1024" xmlns="http://www.w3.org/2000/svg"'
    group = lambda body: f'<g transform="translate(0 {SHIFT})">\n' + "\n".join(body) + "\n</g>"
    files = {
        # the drawing alone (gen_assets.py puts it on the squircle)
        "hyenaos-art.svg": f"<svg {head}>\n<defs>{GRADIENT}</defs>\n{group(art)}\n</svg>\n",
        # the complete logo, for the web and documents
        "hyenaos-logo.svg": (f"<svg {head}>\n<defs>{GRADIENT}<clipPath id=\"sq\"><rect width=\"1024\" height=\"1024\" rx=\"{RADIUS}\"/></clipPath></defs>\n"
                             f'<rect width="1024" height="1024" rx="{RADIUS}" fill="url(#dusk)"/>\n'
                             f'<g clip-path="url(#sq)">{group(art)}</g>\n</svg>\n'),
        "hyenaos-glyph.svg": f"<svg {head}>\n{group(glyph)}\n</svg>\n",
    }
    for name, text in files.items():
        open(os.path.join(BRAND, name), "w").write(text)
    print("wrote", ", ".join(files))

if __name__ == "__main__":
    main()
