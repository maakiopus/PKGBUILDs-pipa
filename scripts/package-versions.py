#!/usr/bin/env python3
"""Print the package names and versions a PKGBUILD should currently produce.

Output is one `<name> <epoch:pkgver-pkgrel>` line per split package. CI uses it
to detect published artifacts that are older than the source, regardless of
which push introduced the change.
"""

import re
import sys
from pathlib import Path


def value(text: str, key: str) -> str:
    match = re.search(rf"^{key}=(.*)$", text, re.MULTILINE)
    if not match:
        return ""
    return match.group(1).strip().strip("\"'")


def names(text: str) -> list[str]:
    variables = {
        key: val.strip().strip("\"'")
        for key, val in re.findall(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$", text, re.MULTILINE)
    }

    def expand(token: str) -> str:
        for _ in range(5):
            changed = re.sub(
                r"\$\{?([A-Za-z_][A-Za-z0-9_]*)\}?",
                lambda m: variables.get(m.group(1), m.group(0)),
                token,
            )
            if changed == token:
                break
            token = changed
        return token

    array = re.search(r"^pkgname=\(([^)]*)\)", text, re.MULTILINE | re.DOTALL)
    raw = expand(array.group(1) if array else value(text, "pkgname"))
    # Strip comments first: words in `# ...` annotations inside the array
    # (e.g. pipewire's "# splits") would otherwise become bogus pkg names
    # and mark the package for rebuild on every CI run.
    raw = re.sub(r"#.*", "", raw)
    return [token for token in re.findall(r"[A-Za-z0-9@._+-]+", raw) if not token.startswith("#")]


def main() -> int:
    text = Path(sys.argv[1]).read_text()
    pkgver, pkgrel, epoch = value(text, "pkgver"), value(text, "pkgrel"), value(text, "epoch")
    if not pkgver or not pkgrel:
        return 0
    suffix = f"{epoch}:{pkgver}-{pkgrel}" if epoch else f"{pkgver}-{pkgrel}"
    for name in names(text):
        print(name, suffix)
    return 0


if __name__ == "__main__":
    sys.exit(main())
