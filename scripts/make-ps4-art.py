#!/usr/bin/env python3
"""Makes the PS4 home screen art and the README logo of Playfin (needs Pillow).

    python3 scripts/make-ps4-art.py

icon0.png (512x512) and pic1.png (1920x1080, shown by the PS4 behind the selected app): the Jellyfin logo over
"Playfin." and "JELLYFIN CLIENT FOR PS4", on the dark ground with a soft violet glow. The logo is drawn from
resources/branding/jellyfin-icon.svg, the Jellyfin project's own file, unmodified (its shape and its gradient are
read from it); it is under the Creative Commons Attribution-ShareAlike 4.0 licence, and so are these two pictures
(THIRD_PARTY_LICENSES). images/logo-on-dark.png and logo-on-light.png: the "Playfin." wordmark on a transparent
background for the README (GitHub's dark and light themes). images/download.png: the README's download button.
Colours from the theme (src/ui/theme.cpp); fonts: the shipped Sora.
"""
import math
import os
import re

from PIL import Image, ImageChops, ImageDraw, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BACKGROUND = (0x0E, 0x0E, 0x11)
ACCENT = (0x00, 0x70, 0xD1)
TEXT = (0xF2, 0xF2, 0xF5)
DOT = (0x2F, 0x8C, 0xFF)  # lighter than the accent: legible at icon size
GLOW = (0x2A, 0x21, 0x46)  # the light behind the logo, fading into the background
FONT = os.path.join(ROOT, "resources", "fonts", "Sora-Bold.ttf")
SUBTITLE_FONT = os.path.join(ROOT, "resources", "fonts", "Sora-SemiBold.ttf")
SUBTITLE = "JELLYFIN CLIENT FOR PS4"
MARK = os.path.join(ROOT, "resources", "branding", "jellyfin-icon.svg")
BAYER = ((0, 8, 2, 10), (12, 4, 14, 6), (3, 11, 1, 9), (15, 7, 13, 5))  # ordered dither: no bands in the glow


def cubic(p0, p1, p2, p3, steps=48):
    """The points of a cubic Bezier curve after p0"""
    points = []
    for i in range(1, steps + 1):
        t = i / steps
        u = 1 - t
        points.append(tuple(u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d
                            for a, b, c, d in zip(p0, p1, p2, p3)))
    return points


def svg_paths(text):
    """Each <path> of an SVG file as its closed outlines (lists of points). Knows the commands these paths use: M, C,
    S and Z, absolute or relative; anything else is an error rather than a wrong shape."""
    paths = []
    for data in re.findall(r'<path[^>]*\sd="([^"]*)"', text):
        tokens = re.findall(r"[A-Za-z]|-?(?:\d+\.?\d*|\.\d+)", data)
        outlines, outline, at, handle, i = [], [], (0.0, 0.0), None, 0

        def take(count):
            nonlocal i
            values = [float(v) for v in tokens[i:i + count]]
            if len(values) != count:
                raise ValueError("SVG path cut short")
            i += count
            return values

        command = None
        while i < len(tokens):
            if tokens[i].isalpha():
                command = tokens[i]
                i += 1
            if command is None or command not in "MmCcSsZz":
                raise ValueError("SVG path command not handled: %r" % command)
            origin = at if command.islower() else (0.0, 0.0)
            if command in "Zz":
                if outline:
                    outlines.append(outline)
                    at = outline[0]
                outline, handle = [], None
                command = None
            elif command in "Mm":
                x, y = take(2)
                if outline:
                    outlines.append(outline)
                at = (origin[0] + x, origin[1] + y)
                outline, handle = [at], None
                command = "l" if command == "m" else "L"  # what follows a move would be lines: not handled
            else:
                if command in "Cc":
                    x1, y1, x2, y2, x, y = take(6)
                    first = (origin[0] + x1, origin[1] + y1)
                else:  # smooth: the first handle mirrors the last one
                    x2, y2, x, y = take(4)
                    first = (2 * at[0] - handle[0], 2 * at[1] - handle[1]) if handle else at
                second = (origin[0] + x2, origin[1] + y2)
                end = (origin[0] + x, origin[1] + y)
                outline.extend(cubic(at, first, second, end))
                at, handle = end, second
        if outline:
            outlines.append(outline)
        paths.append(outlines)
    return paths


def jellyfin_mark(size):
    """Jellyfin's logo from its SVG file, `size` pixels wide and high, on a transparent ground: the file's shapes
    (holes by the even-odd rule) filled with the file's own gradient."""
    with open(MARK, encoding="utf-8") as file:
        text = file.read()
    box = [float(v) for v in re.search(r'viewBox="([^"]*)"', text).group(1).split()]
    ends = [float(re.search(r'<linearGradient[^>]*\s%s="([^"]*)"' % name, text).group(1))
            for name in ("x1", "y1", "x2", "y2")]
    stops = [tuple(int(code[i:i + 2], 16) for i in (0, 2, 4))
             for code in re.findall(r"stop-color:#([0-9A-Fa-f]{6})", text)]
    if box[:2] != [0.0, 0.0] or box[2] != box[3] or len(stops) != 2:
        raise ValueError("unexpected Jellyfin logo file")
    big = size * 4
    scale = big / box[2]
    mask = Image.new("1", (big, big), 0)
    for outlines in svg_paths(text):
        shape = Image.new("1", (big, big), 0)
        for outline in outlines:
            layer = Image.new("1", (big, big), 0)
            ImageDraw.Draw(layer).polygon([(x * scale, y * scale) for x, y in outline], fill=1)
            shape = ImageChops.logical_xor(shape, layer)
        mask = ImageChops.logical_or(mask, shape)
    alpha = mask.convert("L").resize((size, size), Image.LANCZOS)
    dx, dy = ends[2] - ends[0], ends[3] - ends[1]
    pixels = bytearray()
    for y in range(size):
        for x in range(size):
            px, py = (x + 0.5) * box[2] / size, (y + 0.5) * box[3] / size
            t = min(1.0, max(0.0, ((px - ends[0]) * dx + (py - ends[1]) * dy) / (dx * dx + dy * dy)))
            pixels.extend(round(a + (b - a) * t) for a, b in zip(stops[0], stops[1]))
    image = Image.frombytes("RGB", (size, size), bytes(pixels)).convert("RGBA")
    image.putalpha(alpha)
    return image


def glow(width, height, centre_x, centre_y, radius):
    """The background with a round light at (centre_x, centre_y) that is gone at `radius`"""
    pixels = bytearray()
    for y in range(height):
        row = BAYER[y & 3]
        for x in range(width):
            t = min(1.0, math.hypot(x + 0.5 - centre_x, y + 0.5 - centre_y) / radius)
            dither = (row[x & 3] + 0.5) / 16
            pixels.extend(int(a + (b - a) * t + dither) for a, b in zip(GLOW, BACKGROUND))
    return Image.frombytes("RGB", (width, height), bytes(pixels))


def emblem(width, height, scale, centre_x, top):
    """The home screen art: the Jellyfin logo, "Playfin." under it and the subtitle in spaced capitals. Measures are
    those of the 512 icon times `scale`; the block is centred on `centre_x` and starts at `top`."""
    def at(value):
        return value * scale

    image = glow(width, height, centre_x, top + at(512 * 0.36), at(512 * 0.6))
    mark = jellyfin_mark(round(at(240)))
    image.paste(mark, (round(centre_x - mark.width / 2), round(top + at(44))), mark)
    layer = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    draw = ImageDraw.Draw(layer)
    font = ImageFont.truetype(FONT, round(at(84)))
    name_width = draw.textlength("Playfin", font=font)
    x = centre_x - (name_width + draw.textlength(".", font=font)) / 2
    draw.text((x, top + at(388)), "Playfin", font=font, fill=TEXT, anchor="ls")
    draw.text((x + name_width, top + at(388)), ".", font=font, fill=DOT, anchor="ls")
    small = ImageFont.truetype(SUBTITLE_FONT, round(at(18)))
    spacing = at(2.4)
    x = centre_x - (sum(draw.textlength(ch, font=small) for ch in SUBTITLE) + spacing * (len(SUBTITLE) - 1)) / 2
    for ch in SUBTITLE:
        draw.text((x, top + at(438)), ch, font=small, fill=TEXT + (209,), anchor="ls")  # 82 %
        x += draw.textlength(ch, font=small) + spacing
    image.paste(layer, (0, 0), layer)
    return image


def wordmark(text_colour, dot_colour, size=160, margin=16):
    """"Playfin." alone, cropped to its ink plus a margin, on a transparent background."""
    font = ImageFont.truetype(FONT, size)
    probe = ImageDraw.Draw(Image.new("RGBA", (1, 1)))
    name_width = probe.textlength("Playfin", font=font)
    left, top, right, bottom = probe.textbbox((0, 0), "Playfin.", font=font)
    image = Image.new("RGBA", (right - left + 2 * margin, bottom - top + 2 * margin), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    origin = (margin - left, margin - top)
    draw.text(origin, "Playfin", font=font, fill=text_colour)
    draw.text((origin[0] + name_width, origin[1]), ".", font=font, fill=dot_colour)
    return image


def download_button(scale=2):
    """"Download for PS4" with an arrow into a tray, white on the accent, drawn at `scale` for sharp screens."""
    font = ImageFont.truetype(FONT, 22 * scale)
    label = "Download for PS4"
    probe = ImageDraw.Draw(Image.new("RGBA", (1, 1)))
    text_width = probe.textlength(label, font=font)
    pad, icon, gap, height = 22 * scale, 22 * scale, 12 * scale, 56 * scale
    image = Image.new("RGBA", (round(pad + icon + gap + text_width + pad), height), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    draw.rounded_rectangle((0, 0, image.width - 1, height - 1), radius=height // 2, fill=ACCENT)
    stroke = round(2.6 * scale)
    left, top = pad, (height - icon) / 2
    middle = left + icon / 2
    draw.line((middle, top, middle, top + icon * 0.62), fill=TEXT, width=stroke)
    head = icon * 0.3
    draw.line((middle - head, top + icon * 0.62 - head, middle, top + icon * 0.62), fill=TEXT, width=stroke, joint="curve")
    draw.line((middle + head, top + icon * 0.62 - head, middle, top + icon * 0.62), fill=TEXT, width=stroke, joint="curve")
    draw.line((left, top + icon * 0.72, left, top + icon, left + icon, top + icon, left + icon, top + icon * 0.72),
              fill=TEXT, width=stroke, joint="curve")
    draw.text((left + icon + gap, height / 2), label, font=font, fill=TEXT, anchor="lm")
    return image


def main():
    out = os.path.join(ROOT, "resources", "ps4", "sce_sys")
    emblem(512, 512, 1.0, 256, 0).save(os.path.join(out, "icon0.png"))
    emblem(1920, 1080, 1.5, 960, 156).save(os.path.join(out, "pic1.png"))
    images = os.path.join(ROOT, "images")
    os.makedirs(images, exist_ok=True)
    wordmark(TEXT, DOT).save(os.path.join(images, "logo-on-dark.png"))
    wordmark(BACKGROUND, ACCENT).save(os.path.join(images, "logo-on-light.png"))
    download_button().save(os.path.join(images, "download.png"))


if __name__ == "__main__":
    main()
