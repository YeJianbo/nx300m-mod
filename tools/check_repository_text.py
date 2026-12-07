"""Check tracked source for Unicode BOMs and Markdown file links."""

import codecs
import posixpath
import re
import subprocess
from pathlib import Path
from urllib.parse import unquote


ROOT = Path(__file__).resolve().parents[1]
TEXT_EXTENSIONS = {
    ".bat", ".c", ".cmake", ".cpp", ".css", ".gradle", ".h", ".html", ".java",
    ".js", ".json", ".kt", ".kts", ".md", ".ps1", ".py", ".rs", ".sh",
    ".toml", ".txt", ".xml", ".yaml", ".yml",
}
BOMS = (codecs.BOM_UTF8, codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE,
        codecs.BOM_UTF32_LE, codecs.BOM_UTF32_BE)
FENCES = re.compile(r"^[ \t]{0,3}(\x60{3,}|~{3,})[^\n]*\n.*?^[ \t]{0,3}\1[ \t]*$",
                    re.MULTILINE | re.DOTALL)
INLINE_LINK = re.compile(r"""\[[^]\n]*\]\(\s*(<[^>\n]+>|[^)\s]+)(?:\s+["'][^)\n]*["'])?\s*\)""")
REFERENCE_LINK = re.compile(r"^[ \t]{0,3}\[(?!\^)[^]\n]+\]:[ \t]*(<[^>\n]+>|[^ \t\n]+)",
                            re.MULTILINE)
EXTERNAL = re.compile(r"^(?:[a-zA-Z][a-zA-Z0-9+.-]*:|//)")


def main() -> int:
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
    files = {Path(name.decode("utf-8")) for name in tracked.split(b"\0") if name}
    targets = {path.as_posix() for path in files}
    targets.update(parent.as_posix() for path in files for parent in path.parents)
    errors = 0
    for path in sorted(files):
        if path.suffix.lower() not in TEXT_EXTENSIONS:
            continue
        with (ROOT / path).open("rb") as source:
            if source.read(4).startswith(BOMS):
                print(f"{path}: unexpected Unicode BOM")
                errors += 1
                continue
        if path.suffix.lower() != ".md":
            continue

        text = FENCES.sub("", (ROOT / path).read_text(encoding="utf-8"))
        for link in INLINE_LINK.findall(text) + REFERENCE_LINK.findall(text):
            link = link.removeprefix("<").removesuffix(">")
            if EXTERNAL.match(link):
                continue
            relative = unquote(link.split("#", 1)[0].split("?", 1)[0])
            if not relative:
                continue
            target = posixpath.normpath(posixpath.join(path.parent.as_posix(), relative))
            if target not in targets:
                print(f"{path}: missing repository link {link}")
                errors += 1

    print(f"{len(files)} tracked paths checked, {errors} BOM or link error(s)")
    return int(errors != 0)


if __name__ == "__main__":
    raise SystemExit(main())
