"""Decode the leading fields of Adobe RGBTable payloads in XMP presets."""
from __future__ import annotations

import struct
import sys
from pathlib import Path
import xml.etree.ElementTree as ET

ALPHABET = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+=^!/*?`'|()[]{}@%$#"
REVERSE = {char: index for index, char in enumerate(ALPHABET)}


def base85_decode(text: str) -> bytes:
    """Decode Adobe/DNG little-endian radix 85."""
    out = bytearray()
    position = 0
    while position < len(text):
        chunk = text[position:position + 5]
        position += len(chunk)
        number = 0
        for place, char in enumerate(chunk):
            try:
                digit = REVERSE[char]
            except KeyError as error:
                raise ValueError(f'invalid digit {char!r}') from error
            number += digit * (85 ** place)
        for byte_index in range(min(4, len(chunk) - 1)):
            out.append((number >> (8 * byte_index)) & 0xFF)
    return bytes(out)


def main() -> None:
    for argument in sys.argv[1:]:
        path = Path(argument)
        root = ET.parse(path).getroot()
        desc = next(root.iter('{http://www.w3.org/1999/02/22-rdf-syntax-ns#}Description'))
        fingerprint = next(value for key, value in desc.attrib.items() if key.endswith('RGBTable'))
        payload = next(value for key, value in desc.attrib.items() if key.endswith('Table_' + fingerprint))
        raw = base85_decode(payload)
        print(path.name)
        print(' payload chars', len(payload), 'bytes', len(raw))
        print(' prefix', payload[:12], 'hex', raw[:32].hex())
        print(' wordsLE', struct.unpack('<4I', raw[:16]))
        print(' wordsBE', struct.unpack('>4I', raw[:16]))


if __name__ == '__main__':
    main()
