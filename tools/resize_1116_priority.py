"""Resize the 1116 priority photos for review."""
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
IDS = [
    'SAM_5428', 'SAM_5439', 'SAM_5440', 'SAM_5442', 'SAM_5460', 'SAM_5464',
    'SAM_5465', 'SAM_5467', 'SAM_5477', 'SAM_5483', 'SAM_5484', 'SAM_5514',
    'SAM_5517', 'SAM_5518', 'SAM_5521', 'SAM_5524', 'SAM_5528', 'SAM_5532',
    'SAM_5536', 'SAM_5537', 'SAM_5542', 'SAM_5543', 'SAM_5546', 'SAM_5560',
    'SAM_5564', 'SAM_5567', 'SAM_5571', 'SAM_5577', 'SAM_5584', 'SAM_5589',
    'SAM_5595', 'SAM_5608', 'SAM_5609', 'SAM_5616', 'SAM_5620', 'SAM_5624',
    'SAM_5626', 'SAM_5627', 'SAM_5630',
]
SOURCE = ROOT / 'F:/Pictures/jpg/2026/1116'


def main() -> None:
    # 优先修图 lives under the same 1116 jpg tree; locate by filename.
    base = Path(r'F:\Pictures\jpg\2026\1116')
    for name in IDS:
        matches = list(base.rglob(name + '.JPG'))
        if not matches:
            print('missing', name)
            continue
        image = Image.open(matches[0]).convert('RGB')
        image.thumbnail((900, 900), Image.Resampling.LANCZOS)
        image.save(ROOT / 'scratch' / (name + '.jpg'), quality=88)
    print('done')


if __name__ == '__main__':
    main()
