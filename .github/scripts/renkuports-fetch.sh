#!/bin/bash
# SPDX-License-Identifier: MIT
# Usage: renkuports-fetch.sh <download-dir>
# Downloads every package pinned in build/jam/repositories/RenkuPorts/arm64
# (or the definition in $RENKUPORTS_DEF, such as RenkuPorts/x86_64) into
# <download-dir>, for jam to build that repository without the server's index.
# Each file must match its SHA-256 in <definition>.sha256: the server is
# outside the tree, so the sums are what we trust. Exits non-zero on any
# missing sum, failed download or mismatch.
#
# Run it after arm64-pins.sh, which pins every package in <download-dir> into
# the HaikuPorts repository.
set -euo pipefail
dir=$1
[ -d "$dir" ] || { echo "usage: $0 <download-dir>" >&2; exit 1; }
def=${RENKUPORTS_DEF:-build/jam/repositories/RenkuPorts/arm64}
sums=$def.sha256
arch=$(basename "$def")
url=$(grep -o 'https://[^ ]*' "$def")

# The definition's fields are separated by lines that start with ":". The 3rd
# field lists the "any" packages, the 4th those of the architecture.
files=$(awk -v arch="$arch" '
	/^[ \t]*:/ { field++; next }
	/^[ \t]*(#|$)/ { next }
	field == 3 { print $1 "-any.hpkg" }
	field == 4 { print $1 "-" arch ".hpkg" }
' "$def")
[ -n "$files" ] || { echo "no packages in $def" >&2; exit 1; }

for f in $files; do
	want=$(awk -v f="$f" '$2 == f { print $1 }' "$sums")
	[ -n "$want" ] || { echo "$f: no SHA-256 in $sums" >&2; exit 1; }
	curl -fsSL --retry 5 -o "$dir/$f" "$url/packages/$f"
	got=$(sha256sum "$dir/$f" | cut -d' ' -f1)
	if [ "$got" != "$want" ]; then
		echo "$f: SHA-256 $got, expected $want" >&2
		rm -f "$dir/$f"
		exit 1
	fi
	echo "$f: OK"
done
