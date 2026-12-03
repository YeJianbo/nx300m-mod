"""Check the v2 HUD captures for right-edge clipping.

The panel is 800 px wide after rotation; the HUD places every widget inside
[8, 792]. A clipped glyph would leave ink in the last few columns, so the
check is: the x=795..799 band of each capture must be background-coloured.

Run after tools/probe_lut_hud_vm.py has produced its PPM captures.
"""
from pathlib import Path
import sys

from PIL import Image


def main(directory: str) -> int:
    root = Path(directory)
    failures = []
    for name in ('classic.ppm.gz', 'hud.ppm.gz', 'drawer-after.ppm.gz'):
        path = root / name
        if not path.exists():
            failures.append(f'{name}: missing')
            print(f'{name}: MISSING')
            continue
        image = Image.open(path).rotate(90, expand=True).convert('RGB')
        width, height = image.size
        columns = range(width - 5, width)
        ink = None
        for y in range(height):
            for x in columns:
                pixel = image.getpixel((x, y))
                # The panel background is (23,24,26); any ink is visibly brighter.
                if max(pixel) > 60:
                    ink = f'{name}: ink at ({x},{y}) = {pixel}'
                    break
            if ink:
                break
        if ink:
            failures.append(ink)
            print(f'{name}: {width}x{height} right-edge band INK')
        else:
            print(f'{name}: {width}x{height} right-edge band clean')
    for failure in failures:
        print('FAIL ' + failure)
    print('RESULT', 'FAIL' if failures else 'PASS')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else 'outputs/review/2026-12-03-hud-v2'))
