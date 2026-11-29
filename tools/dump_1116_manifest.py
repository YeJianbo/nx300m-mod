"""Dump the 1116 photo curation CSV to JSON for review."""
from __future__ import annotations

import csv
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CSV = Path(r'F:\Pictures\jpg\2026\1116\筛选清单.csv')
OUT = ROOT / 'scratch/1116-all.json'


def main() -> None:
    with CSV.open(encoding='utf-8-sig', newline='') as handle:
        rows = list(csv.DictReader(handle))
    items = [{key: row[key] for key in ('id', 'category', 'reason', 'preferred', 'raw', 'jpg', 'preview_type')}
             for row in rows]
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(items, ensure_ascii=False, indent=1), encoding='utf-8')
    print('written', len(items), OUT)


if __name__ == '__main__':
    main()
