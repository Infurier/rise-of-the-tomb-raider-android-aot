#!/usr/bin/env python3
"""Generate launcher icons from the Rise of the Tomb Raider artwork in
docs/icon_512.png (eclipse/Lara icon) across all mipmap densities:
legacy square, round (circular mask), and adaptive foreground (80% inset
on black). Requires Pillow; if it is unavailable and icons already exist,
this is a no-op so builds never fail on icon generation.
usage: make_icon.py <res dir>"""
import os, sys

SIZES = {'mdpi': 48, 'hdpi': 72, 'xhdpi': 96, 'xxhdpi': 144, 'xxxhdpi': 192}
SRC = 'docs/icon_512.png'


def main():
    res = sys.argv[1] if len(sys.argv) > 1 else 'android/app/src/main/res'
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        existing = os.path.join(res, 'mipmap-xxxhdpi', 'ic_launcher.png')
        if os.path.exists(existing):
            print('make_icon: Pillow unavailable, keeping existing ROTTR icons')
            return
        raise SystemExit('make_icon: Pillow required to generate icons')

    art = Image.open(SRC).convert('RGB')
    for density, size in SIZES.items():
        out_dir = os.path.join(res, f'mipmap-{density}')
        os.makedirs(out_dir, exist_ok=True)

        square = art.resize((size, size), Image.LANCZOS)
        square.save(os.path.join(out_dir, 'ic_launcher.png'), optimize=True)

        # Round: circular mask over the artwork.
        mask = Image.new('L', (size * 4, size * 4), 0)
        ImageDraw.Draw(mask).ellipse((0, 0, size * 4, size * 4), fill=255)
        mask = mask.resize((size, size), Image.LANCZOS)
        round_icon = Image.new('RGBA', (size, size), (0, 0, 0, 0))
        round_icon.paste(square, (0, 0), mask)
        round_icon.save(os.path.join(out_dir, 'ic_launcher_round.png'), optimize=True)

        # Adaptive foreground: artwork inset to 80% on black.
        inset = int(size * 0.8)
        fg = Image.new('RGB', (size, size), (0, 0, 0))
        fg.paste(art.resize((inset, inset), Image.LANCZOS),
                 ((size - inset) // 2, (size - inset) // 2))
        fg.save(os.path.join(out_dir, 'ic_launcher_foreground.png'), optimize=True)
    print('make_icon: ROTTR launcher icons generated from', SRC)


if __name__ == '__main__':
    main()
