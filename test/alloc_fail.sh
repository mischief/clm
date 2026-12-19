#!/bin/sh
# Run the test suite with random allocation failures, once per seed, and
# report crashes, sanitizer reports and leaks. Failed checks and timeouts
# are expected and not reported. Needs a -Dalloc_fail=true ASan build and jq.
# usage: test/alloc_fail.sh BUILDDIR [SEEDS] [N] [TEST...]
set -eu

dir=$1
seeds=${2:-20}
rate=${3:-500}
shift $(($# < 3 ? $# : 3))
out=$dir/alloc-fail
mkdir -p "$out"

# ASan prints a stack for a UBSan trap (SIGILL) and a crash too.
export ASAN_OPTIONS=halt_on_error=1:abort_on_error=1:handle_sigill=1
# Tests that crash leave their temp files: give each seed its own TMPDIR,
# short enough for unix socket paths, and remove it after the seed.
tmp=$(mktemp -d /tmp/clm-af.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
found=0
s=1
while [ "$s" -le "$seeds" ]; do
	mkdir "$tmp/$s"
	CLM_ALLOC_FAIL=$s:$rate TMPDIR=$tmp/$s \
	    meson test -C "$dir" --no-rebuild \
	    --timeout-multiplier 0.3 --no-suite docs --no-suite gtk "$@" \
	    >/dev/null 2>&1 || true
	rm -rf "${tmp:?}/$s"
	log=$dir/meson-logs/testlog.json
	# The first frame in clm's own code, past the allocator wrapper,
	# says where to look: test/ means the test, not the library.
	hits=$(jq -r --arg s "$s" 'select(.result != "TIMEOUT" and
	    (.returncode < 0 or .returncode > 128 or
	     ((.stdout // "") + (.stderr // "") |
	      test("AddressSanitizer|LeakSanitizer|runtime error"))))
	    | ((.stdout // "") + (.stderr // "")) as $o
	    | ($o | [scan("Leak|AddressSanitizer: [a-z-]+")] | first // "crash")
	      as $kind
	    | ([$o | scan("in [A-Za-z_0-9]+ \\.\\./[^ \n]+")
	        | select(test("alloc_fail\\.c") | not)] | first // "?") as $at
	    | "seed \($s): \(.name) rc=\(.returncode) \($kind) \($at)"' "$log")
	if [ -n "$hits" ]; then
		echo "$hits"
		cp "$log" "$out/seed-$s.json"
		found=1
	fi
	s=$((s + 1))
done
if [ "$found" -eq 0 ]; then
	echo "no findings in $seeds seeds"
else
	echo "logs in $out"
fi
