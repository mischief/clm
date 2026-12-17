#!/bin/sh
# SPDX-License-Identifier: ISC
# Verify that every CLM_API function in the given installed headers has a
# .Fn or .Fo entry in some man/*.3 page. It reads the headers, not a
# shared library, so it also covers the static archives.
set -e

MANDIR="${1:?usage: check-header-docs.sh MANDIR HEADER...}"
shift

TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT

# Join each CLM_API declaration up to its "(" and keep the last word
# before it: the function name.
for h in "$@"; do
	awk '
		/CLM_API/ { decl = ""; on = 1 }
		on {
			decl = decl " " $0
			if (index(decl, "(") > 0) {
				sub(/\(.*/, "", decl)
				n = split(decl, w, /[ \t*]+/)
				print w[n]
				on = 0
			}
		}
	' "$h"
done | grep '^clm_' | sort -u > "$TMPD/declared.txt"

grep -h '\.\(Fn\|Fo\) ' "$MANDIR"/*.3 2>/dev/null \
	| awk '{print $2}' | sort -u > "$TMPD/documented.txt"

TOTAL=$(wc -l < "$TMPD/declared.txt")
MISSING=$(comm -23 "$TMPD/declared.txt" "$TMPD/documented.txt")

echo "header doc coverage: $TOTAL functions in $# headers"
if [ -n "$MISSING" ]; then
	echo "undocumented:"
	echo "$MISSING" | sed 's/^/  /'
	exit 1
fi
