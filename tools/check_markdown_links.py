"""Fail when a relative Markdown link points at a file the public snapshot lacks.

Links are resolved against the layout the export actually produces, not the
working tree: ``docs/repository/*.md`` become the repository root, and a few
public docs are re-placed under ``docs/``. Checking the working tree directly
would report links that only exist because of local process notes.

Only files the public snapshot carries are scanned; personal notes, probe
output and one-off research scripts stay out of scope.
"""
from __future__ import annotations

import posixpath
import re
from pathlib import Path
import sys

# The checker lives next to export_github_source.py; running it as a script
# (python -I tools/check_markdown_links.py) does not put that dir on sys.path.
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
import export_github_source

ROOT = Path(__file__).resolve().parents[1]
LINK = re.compile(r'(?<!\!)\[[^\]]*\]\(([^)\s]+)(?:\s+"[^"]*")?\)')
SKIP_PREFIXES = ('http://', 'https://', 'mailto:', '#', 'data:')


def public_paths() -> set[str]:
    """Every path the export writes, as POSIX paths relative to the export root.

    Directories are included when any exported file lives under them, so a link
    to ``THIRD_PARTY_NOTICES`` (a directory of .txt files) resolves.
    """
    paths = set(export_github_source.PLACED_TEMPLATES.values())
    for base in export_github_source.SOURCE_DIRS:
        for item in (ROOT / base).rglob('*'):
            if item.is_file() and '.git' not in item.parts and export_github_source.allowed(item):
                rel = item.relative_to(ROOT)
                paths.add(rel.as_posix())
                paths.update(parent.as_posix() for parent in rel.parents if parent.parts)
    return paths


def exported_location(source: Path) -> str | None:
    """Where a local Markdown file ends up in the snapshot, or None if dropped."""
    rel = source.relative_to(ROOT).as_posix()
    if rel in export_github_source.PLACED_TEMPLATES:
        return export_github_source.PLACED_TEMPLATES[rel]
    # The working-tree README.md is the developer page; the template replaces it.
    if rel in set(export_github_source.PLACED_TEMPLATES.values()):
        return None
    return rel if rel in public_paths() else None


def markdown_files() -> list[Path]:
    candidates = [ROOT / 'README.md']
    for base in export_github_source.SOURCE_DIRS:
        candidates.extend((ROOT / base).rglob('*.md'))
    return sorted(p for p in candidates
                  if p.is_file() and '.git' not in p.parts
                  and export_github_source.allowed(p))


def markdown_targets(text: str) -> list[str]:
    # Images are stripped by export_github_source.sanitize, so only real links
    # matter here;  tags never reach the snapshot either.
    return [m.group(1) for m in LINK.finditer(text)]


def broken_links() -> list[tuple[str, str, str]]:
    """Return (snapshot path, link, reason) for links that would 404 publicly."""
    known = public_paths()
    failures = []
    for path in markdown_files():
        location = exported_location(path)
        if location is None:
            continue
        for link in markdown_targets(path.read_text('utf-8')):
            if link.startswith(SKIP_PREFIXES):
                continue
            raw = link.split('#', 1)[0].split('?', 1)[0]
            if not raw:
                continue
            if raw.startswith('/'):
                failures.append((location, link, 'absolute path'))
                continue
            resolved = posixpath.normpath(posixpath.join(posixpath.dirname(location), raw))
            if resolved.startswith('..'):
                failures.append((location, link, 'escapes the snapshot'))
            elif resolved not in known:
                failures.append((location, link, 'missing from the snapshot'))
    return failures


def main() -> int:
    failures = broken_links()
    for source, link, reason in failures:
        print(f'{source}: {reason}: {link}', file=sys.stderr)
    print(f'{len(markdown_files())} files, {len(failures)} broken links')
    return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
