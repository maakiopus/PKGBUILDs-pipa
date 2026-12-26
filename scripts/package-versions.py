#!/usr/bin/env python3
"""Print the package names and versions a PKGBUILD should currently produce.

Output is one `<name> <epoch:pkgver-pkgrel>` line per split package. CI uses it
to detect published artifacts that are older than the source, regardless of
which push introduced the change.
"""

import subprocess
import sys
from pathlib import Path

BASH_EXTRACT = r"""
source "$1" >/dev/null || exit 1
if [[ -z "${pkgver:-}" || -z "${pkgrel:-}" ]]; then
    exit 0
fi
suffix="${epoch:+$epoch:}${pkgver}-${pkgrel}"
for name in "${pkgname[@]}"; do
    [[ -n "$name" ]] && printf '%s %s\n' "$name" "$suffix"
done
"""


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <PKGBUILD>", file=sys.stderr)
        return 1

    pkgbuild = Path(sys.argv[1]).resolve()
    if not pkgbuild.is_file():
        print(f"PKGBUILD not found: {pkgbuild}", file=sys.stderr)
        return 1

    proc = subprocess.run(
        ["bash", "-c", BASH_EXTRACT, "_", str(pkgbuild)],
        cwd=pkgbuild.parent,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        if proc.stderr:
            sys.stderr.write(proc.stderr)
        return proc.returncode
    sys.stdout.write(proc.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
