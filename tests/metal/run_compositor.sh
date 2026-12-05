#!/bin/bash
# SPDX-License-Identifier: MIT
#
# The part "compositor" of tools/arcxe-metal on the card, through Metal's own loader: Core Animation's renderer
# (CARenderer, the code WindowServer composites with) on a texture of the device, drawing layer trees of the kind a
# desktop has at 2560 x 1440, offscreen. No window, no login session, nothing of WindowServer's: a process of the
# test program's own. The accelerator service is published only while the part runs; the driver's memory and the
# desktop's processes are looked at before and after, and WindowServer's process ID while it runs. The part runs a
# second time in a store of its own that starts empty and holds what one small case put there (what the regression of
# stage 19 met: Core Animation drawing with its generic shader while it makes the cases' own pipelines), and a third
# time with the device answering GPU family Common1 alone, as WindowServer's did until 2026-12-05.
#
# Usage: tests/metal/run_compositor.sh <arcxe-metal> <arcxe-client> <record> [seconds] [debug bundle]
#   <arcxe-metal>    tools/arcxe-metal.m, built (out/metal/arcxe-metal: the name is on the allow list)
#   <arcxe-client>   tools/arcxe-client.c, built: says how much memory the driver has in use
#   <record>         what each case read back (tests/metal/compare_compositor.py compares it with the record of
#                    Apple's device: arcxe-metal-ref --ref --only compositor --record <file> on a Mac); 365 MB
#   [seconds]        the longest the service stays published (default 900); it is taken away when the part has ended
#   [debug bundle]   a bundle with Mesa's assertions on (out/metal-debug/ArcXeMTLDriver.bundle): the part once more
#                    with it, loaded by hand (no record)
# The environment is passed on (AMT_COMPOSITOR_FRAMES=<n>, AMT_COMPOSITOR_PNG=<dir>, the driver's switches).
#
# To be run on the test PC as the user who owns the checkout (sudo without a password). The config is put back at
# the end and the driver brought up with it, which also takes the accelerator service away.
M=${1:?usage: tests/metal/run_compositor.sh <arcxe-metal> <arcxe-client> <record> [seconds] [debug bundle]}; C=${2:?}; REC=${3:?}
W=${4:-900}; DEBUG=${5:-}
T=$(mktemp -d) || exit 1
fails=0
say() { printf '%s\n' "$*"; }
bad() { say "  FAIL $*"; fails=$((fails + 1)); }
good() { say "  ok   $*"; }

# shellcheck source=tests/metal/bring_up.sh
. "$(dirname "$0")/bring_up.sh" || exit 1
in_use() { sudo "$C" 2>&1 | sed -n 's/.*in use at open: //p' | head -1; }
pids() { for p in WindowServer Dock Finder loginwindow SystemUIServer ControlCenter; do printf '%s=%s ' "$p" "$(pgrep -x "$p" | head -1)"; done; }
reports() { ls /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -E '\.(ips|crash|panic|diag|hang)$' | sort; }
publish() { sudo sysctl debug.arcxe_metal="$1" > /dev/null 2>&1 || bad "the accelerator service could not be published"; sleep 1; }
unpublish() { sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1; }
summary() { tail -1 "$1"; }
passed() { tail -1 "$1" | grep -q -E '^[0-9]+ checks, 0 failed'; }

saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; exit 1; }
mem0=$(in_use); pids0=$(pids); ws0=$(pgrep -x WindowServer | head -1); reports > "$T/reports0"
say "before: driver memory in use: $mem0"
say "before: $pids0"

say "--- Core Animation's renderer on a texture of the device, through Metal's loader"
publish "$W"
t0=$(date +%s)
"$M" --only compositor --record "$REC" > "$T/comp.out" 2>&1 &
run=$!
# WindowServer is told of the service like every process that uses Metal: if it becomes another process while the
# service is there, the part is ended and the service taken away at once
while kill -0 $run 2>/dev/null; do
    if [ "$(pgrep -x WindowServer | head -1)" != "$ws0" ]; then
        kill -9 $run 2>/dev/null; unpublish
        bad "WindowServer is another process than before ($ws0): the part was ended and the service taken away"
        break
    fi
    sleep 1
done
wait $run 2>/dev/null
unpublish
cp "$T/comp.out" "$REC.out" 2>/dev/null
if passed "$T/comp.out"; then good "compositor ($(( $(date +%s) - t0 )) s): $(summary "$T/comp.out")"; else bad "compositor: $(summary "$T/comp.out")"; fi
grep -E '^ +(FAIL|skip) ' "$T/comp.out" | cut -c1-300 | sed 's/^ */       /'
grep -E '^  time ' "$T/comp.out" | sed 's/^ */       /'
grep -E '^  settle ' "$T/comp.out" | sed 's/^ */       /'
grep -E 'asked the driver|^ +-\[' "$T/comp.out" | cut -c1-200 | sed 's/^ */       /'

# Core Animation makes the pipeline a layer needs on a thread of its own the first time, and draws the layer with a
# generic shader of its own meanwhile; on the card the two ways round a blend differently (by 1 of 255), so the part
# compares frames only once Core Animation has its pipelines (docs/HOW-IT-WORKS.md section 9, "Core Animation's own
# pipelines"). Whether frames are drawn the first way depends on what Mesa's cache on disk holds: the regression of
# stage 19 met a cache that had Core Animation's generic pipeline (an earlier process had made it) and not the cases'
# own, and 6 checks "drawn again" failed. The part once more, through the loader, in a store of its own that holds
# only what one small case put there: that state again. It must pass, and at least one case must have waited for
# Core Animation's pipelines, or this run did not meet the state it is for.
say "--- the part in a store that holds only what one small case put there (Core Animation's generic pipeline on disk, the cases' own not)"
STORE="$T/store"
mkdir -m 700 "$STORE"
# (its record goes through a pipe into a digest: a second record of 350 MB on disk in the same session went past the
# writes macOS allows a process a day, and it wrote a report of it)
mkfifo "$T/s-comp.fifo"
shasum -a 256 < "$T/s-comp.fifo" | cut -d' ' -f1 > "$T/s-comp.sum" &
summer=$!
publish "$W"
env -u AMT_COMPOSITOR_SETTLE ARCXE_METAL_SHADER_STORE="$STORE" "$M" --only compositor --sub orientation > "$T/s-first.out" 2>&1
env -u AMT_COMPOSITOR_SETTLE ARCXE_METAL_SHADER_STORE="$STORE" "$M" --only compositor --record "$T/s-comp.fifo" > "$T/s-comp.out" 2>&1 &
run=$!
while kill -0 $run 2>/dev/null; do
    if [ "$(pgrep -x WindowServer | head -1)" != "$ws0" ]; then
        kill -9 $run 2>/dev/null; unpublish
        bad "WindowServer is another process than before ($ws0): the part was ended and the service taken away"
        break
    fi
    sleep 1
done
wait $run 2>/dev/null
unpublish
# (a program that never opened its record leaves the digest waiting for a writer: it is given one, briefly)
if kill -0 $summer 2>/dev/null; then ( exec 3> "$T/s-comp.fifo" ) & opener=$!; sleep 1; kill $opener 2>/dev/null; fi
wait $summer 2>/dev/null
if passed "$T/s-first.out"; then good "the small case first: $(summary "$T/s-first.out")"; else bad "the small case first: $(summary "$T/s-first.out")"; fi
if passed "$T/s-comp.out"; then good "the part: $(summary "$T/s-comp.out")"; else bad "the part: $(summary "$T/s-comp.out")"; grep -E '^ +FAIL ' "$T/s-comp.out" | cut -c1-300 | sed 's/^ */       /'; fi
waited=$(grep -c '^  settle ' "$T/s-comp.out")
grep -E '^  settle ' "$T/s-comp.out" | sed 's/^ */       /'
[ "$waited" -gt 0 ] && good "Core Animation was still making pipelines after the first frame in $waited case(s), and the frames compared were drawn after it had them" ||
    bad "no case waited for Core Animation's pipelines: this run did not meet the state it is for"
# What Mesa's cache holds changes when Core Animation's pipelines are there, and must not change a picture: the
# second run's 24 pictures are the first run's, byte for byte (a store of the user's own, warm or not, against one
# that is cold for the cases)
if [ -s "$REC" ] && [ "$(shasum -a 256 < "$REC" | cut -d' ' -f1)" = "$(cat "$T/s-comp.sum")" ]; then good "its pictures are the first run's, byte for byte (the two records' SHA-256)"
else bad "its pictures are not the first run's (the SHA-256 of $REC and of the second run's record differ; record the second run and compare them with tests/metal/compare.py)"; fi

# What WindowServer was told until 2026-12-05, and is told again with desktop-family=1 in the kext's config: GPU
# family Common1 alone, with which Core Animation draws with its functions for floats (...Xc...) where it draws a
# device of family Mac2 with those for halves (...Xh...; the two runs above). The part once more with that answer,
# through the loader, no record: the way back has to stay one.
say "--- the part with the answer of before (ARCXE_METAL_FAMILY=common1: Core Animation's functions for floats)"
publish "$W"
ARCXE_METAL_FAMILY=common1 "$M" --only compositor > "$T/c1-comp.out" 2>&1
unpublish
[ "$(pgrep -x WindowServer | head -1)" = "$ws0" ] || bad "WindowServer is another process than before ($ws0)"
if grep -q 'families: Common1 1 Common2 0 Common3 0 Mac2 0 Metal3 0' "$T/c1-comp.out"; then good "the device answered Common1 alone"; else bad "the device did not answer Common1 alone: $(grep 'families:' "$T/c1-comp.out")"; fi
if passed "$T/c1-comp.out"; then good "the part: $(summary "$T/c1-comp.out")"; else bad "the part: $(summary "$T/c1-comp.out")"; grep -E '^ +FAIL ' "$T/c1-comp.out" | cut -c1-300 | sed 's/^ */       /'; fi

if [ -n "$DEBUG" ]; then
    say "--- with Mesa's assertions on (the development path: $DEBUG)"
    ARCXE_METAL=1 AMT_COMPOSITOR_FRAMES=3 "$M" --bundle "$DEBUG" --only compositor > "$T/d-comp.out" 2>&1
    if passed "$T/d-comp.out"; then good "compositor: $(summary "$T/d-comp.out")"; else bad "compositor: $(summary "$T/d-comp.out")"; grep -E 'FAIL|ssert' "$T/d-comp.out" | head -8 | cut -c1-300; fi
fi

sleep 1
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is back at $mem1" || bad "driver memory in use: $mem0 before, $mem1 after"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1")
if [ -z "$new" ]; then good "no new crash, panic or hang report"; else bad "new reports: $(printf '%s ' $new)"; fi

say "config back: $(bring_up $saved)"
[ "$(sysctl -n debug.arcxe_metal 2>/dev/null)" = 0 ] || bad "the accelerator service is still published"
rm -rf "$T"
[ "$fails" = 0 ] && say "ALL PASSED" || say "$fails FAILED"
exit $((fails != 0))
