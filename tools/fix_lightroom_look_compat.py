"""Normalize RGBTable look XMPs for Lightroom Classic 15.0 / Camera Raw 18.0."""
from __future__ import annotations

import argparse
from pathlib import Path


def compatible(text: str) -> str:
    text = text.replace('crs:PresetType="Normal"', 'crs:PresetType="Look"')
    text = text.replace('crs:SupportsAmount2="True" ', '')
    text = text.replace('crs:SupportsHighDynamicRange="True"',
                        'crs:SupportsHighDynamicRange="False"')
    text = text.replace('crs:Version="18.1.1"', 'crs:Version="18.0"')
    return text


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    args.destination.parent.mkdir(parents=True, exist_ok=True)
    args.destination.write_text(compatible(args.source.read_text(encoding='utf-8')),
                                encoding='utf-8', newline='\n')
    print(args.destination)


if __name__ == '__main__':
    main()
