"""Contact sheet for the 1116 priority-edit photos."""
from __future__ import annotations

import json
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    rows = json.loads((ROOT / 'scratch/1116-all.json').read_text(encoding='utf-8'))
    priority = [row for row in rows if row['category'] == '优先修图']
    font = ImageFont.truetype('C:/Windows/Fonts/msyh.ttc', 18)
    cell, label_h, columns = 320, 26, 5
    rows_count = (len(priority) + columns - 1) // columns
    sheet = Image.new('RGB', (columns * cell, rows_count * (cell + label_h)), 'white')
    draw = ImageDraw.Draw(sheet)
    for index, row in enumerate(priority):
        image = Image.open(row['jpg']).convert('RGB')
        image.thumbnail((cell, cell), Image.Resampling.LANCZOS)
        x = (index % columns) * cell
        y = (index // columns) * (cell + label_h)
        sheet.paste(image, (x + (cell - image.width) // 2, y))
        draw.text((x + 6, y + cell + 3), row['id'], fill='black', font=font)
    out = ROOT / 'scratch/1116-priority-contact.jpg'
    sheet.save(out, quality=88)
    print(len(priority), sheet.size, out)


if __name__ == '__main__':
    main()
