"""Export the 1116 screening list to a workspace JSON for review."""
from __future__ import annotations

import csv
import io
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path(r'F:\Pictures\jpg\2026\1116\筛选清单.csv')


def main() -> None:
    rows = list(csv.DictReader(io.open(SOURCE, encoding='utf-8-sig')))
    out = [{key: row[key] for key in
            ('id', 'category', 'reason', 'preferred', 'raw', 'jpg', 'preview_type')}
           for row in rows]
    destination = ROOT / 'scratch/1116-all.json'
    destination.write_text(json.dumps(out, ensure_ascii=False, indent=1), encoding='utf-8')
    print(destination)
    print('rows', len(out))


if __name__ == '__main__':
    main()
