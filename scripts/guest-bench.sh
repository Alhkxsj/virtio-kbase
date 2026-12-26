#!/bin/sh
# Guest-side vkmark reference suite. Run inside the GNOME session (needs WAYLAND_DISPLAY / DISPLAY).
# Usage: guest-bench.sh [size] [timeout_s]   e.g. guest-bench.sh 1200x2600 180
SIZE=${1:-1200x2600}
T=${2:-180}
OUT=${OUT:-/tmp/guest-bench-$(date +%H%M%S)}
mkdir -p "$OUT"
run() {
	name=$1; shift
	echo "== $name: vkmark $* -s $SIZE"
	timeout -k 5 "$T" vkmark "$@" -s "$SIZE" >"$OUT/$name.log" 2>&1
	rc=$?
	score=$(grep -a 'vkmark Score' "$OUT/$name.log" | awk '{print $NF}')
	echo "   rc=$rc score=${score:-n/a}"
	echo "$name,$rc,${score:-}" >>"$OUT/summary.csv"
}
echo "name,rc,score" >"$OUT/summary.csv"
run headless --winsys headless
[ -n "$WAYLAND_DISPLAY" ] && run wayland --winsys wayland --present-mode mailbox
[ -n "$WAYLAND_DISPLAY" ] && run wayland-immediate --winsys wayland --present-mode immediate
[ -n "$DISPLAY" ] && run xcb --winsys xcb --present-mode immediate
echo "results: $OUT/summary.csv"
cat "$OUT/summary.csv"
