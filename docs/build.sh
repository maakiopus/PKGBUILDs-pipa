#!/bin/sh
# Build the wiki into ../wiki. Requires mdbook (cargo install mdbook).
set -eu
cd "$(dirname "$0")"
command -v mdbook >/dev/null 2>&1 || {
    echo "mdbook not found. Install it with: cargo install mdbook" >&2
    exit 1
}
exec mdbook build
