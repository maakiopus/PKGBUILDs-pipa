#!/usr/bin/env bash
# Bump firefox to the latest Mozilla release. Exits without changes when current.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
pkgbuild=$root/firefox/PKGBUILD
versions_url=https://product-details.mozilla.org/1.0/firefox_versions.json
archive_url=https://archive.mozilla.org/pub/firefox/releases

latest=$(curl -fsSL "$versions_url" |
	python3 -c 'import json, sys; print(json.load(sys.stdin)["LATEST_FIREFOX_VERSION"])')
current=$(sed -n 's/^pkgver=//p' "$pkgbuild")

if [ "$latest" = "$current" ]; then
	echo "firefox is current at $current"
	exit 0
fi

tarball="$archive_url/$latest/linux-aarch64/en-US/firefox-$latest.tar.xz"
sum=$(curl -fsSL "$tarball" | sha512sum | cut -d' ' -f1)

python3 - "$pkgbuild" "$latest" "$sum" <<'PY'
import re
import sys

path, version, tarball_sum = sys.argv[1:4]
text = open(path).read()
text = re.sub(r'^pkgver=.*$', f'pkgver={version}', text, count=1, flags=re.M)
text = re.sub(r'^pkgrel=.*$', 'pkgrel=1', text, count=1, flags=re.M)
text = re.sub(r"(sha512sums=\(')[0-9a-f]{128}'", rf"\g<1>{tarball_sum}'", text, count=1)
open(path, 'w').write(text)
PY

echo "firefox updated to $latest"
