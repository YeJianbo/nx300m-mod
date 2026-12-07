"""Verify a prepared NX300M release against its uploaded GitHub asset digests."""

import argparse
import json
import re
from pathlib import Path


def verify(tag: str, release: dict, sums: str) -> None:
    if release["tag_name"] != tag:
        raise ValueError(f"Draft tag must be {tag}")

    assets = {asset["name"]: asset for asset in release["assets"]}
    if any(asset["state"] != "uploaded" or asset["size"] <= 0 for asset in assets.values()):
        raise ValueError("All draft attachments must be uploaded and nonempty")

    required = {f"NX300M-MOD-{kind}-{tag}.zip" for kind in ("Windows", "SD", "Upgrade")}
    apk = [name for name in assets if re.fullmatch(r"NXConnect-NX300M-v[0-9][\w.-]*\.apk", name)]
    guide = [name for name in assets if re.fullmatch(r"INSTALL[\w.-]*\.md", name)]
    if len(apk) != 1 or len(guide) != 1:
        raise ValueError("Attach one NXConnect APK and one INSTALL Markdown document")
    required.update(apk)
    missing = (required | set(guide) | {"SHA256SUMS.txt"}) - assets.keys()
    if missing:
        raise ValueError("Missing attachments: " + ", ".join(sorted(missing)))

    checksums = {}
    for line in sums.splitlines():
        if not line.strip():
            continue
        match = re.fullmatch(r"([a-fA-F0-9]{64})[ \t]+[*]?(.+)", line)
        if not match:
            raise ValueError("Invalid SHA256SUMS.txt line")
        digest, name = match.groups()
        if name in checksums or name not in assets or name == "SHA256SUMS.txt":
            raise ValueError(f"Invalid checksum entry: {name}")
        checksums[name] = digest.lower()

    for name in required | checksums.keys():
        digest = checksums.get(name)
        if not digest or assets[name].get("digest") != f"sha256:{digest}":
            raise ValueError(f"Missing or incorrect checksum: {name}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("release", type=Path)
    parser.add_argument("checksums", type=Path)
    args = parser.parse_args()
    try:
        verify(args.tag, json.loads(args.release.read_text(encoding="utf-8")),
               args.checksums.read_text(encoding="utf-8-sig"))
    except ValueError as error:
        parser.exit(1, f"{error}\n")
    print(f"Release {args.tag}: package checksums match")


if __name__ == "__main__":
    main()
