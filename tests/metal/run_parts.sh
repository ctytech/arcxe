#!/bin/bash
# The parts of tools/arcxe-metal that came after the triangle (tools/metal/: bind, texture, raster, compute, blit,
# gaps, every, argbuf, caps, frameworks, layer, lost), on the card, through Metal's own loader: the accelerator service is
# published, the program finds the card as Metal lists it, and the driver's memory and the desktop are looked at
# before and after. On the machine with the card, as an ordinary user with passwordless sudo.
# tests/metal/run_metal.sh is the same for the parts that were there first, tests/metal/run_broad.sh for the part
# "broad" (Apple's frameworks asked for what they have).
#
# Usage: tests/metal/run_parts.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [record file] [seconds] [debug bundle]
#   <arcxe-metal>   tools/arcxe-metal.m and tools/metal/*.m, built (build/build_metal_tests.sh); its name must be
#                   in /Library/ArcXe/metal-allow
#   <arcxe-client>  tools/arcxe-client.c, built: says how much memory the driver has in use
#   <arcxe-vk>      tools/arcxe-vk.c, built, with libvulkan_intel.dylib beside it
#   [record file]   where the first run writes what it read back (for tests/metal/compare.py against a record of
#                   `arcxe-metal --ref --all` made on a Mac with a Metal device of Apple's); default: none
#                   the frameworks' results go into <record file>.frameworks, the layer's into <record file>.layer
#   [seconds]       how long the accelerator service is published for each group of runs (default 60); it is taken
#                   away again as soon as the group's processes have their devices
#   [debug bundle]  an ArcXeMTLDriver.bundle built with Mesa's assertions on (build/build_metal.sh with the debug
#                   driver of build/build_anv.sh): every part, the frameworks and the lost device once more with it,
#                   through the development path (--bundle; such a bundle is not installed, so not Metal's loader)
# The bundle must be installed (package/install_metal.sh). The config in /Library/ArcXe/config is put back at the
# end and the driver brought up with it, which also takes the accelerator service away.
#
# KNOWN: checks that are known to fail, as a regular expression over the lines the program prints for them: limits
# of the driver that README.md lists; a run in which nothing else fails passes. Default: none (the driver has no
# limit left that a check of these parts fails on).
set -u
M=${1:?usage: tests/metal/run_parts.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [record file] [seconds] [debug bundle]}; C=${2:?}; V=${3:?}
REC=${4:-}; W=${5:-60}; DEBUG=${6:-}
KNOWN=${KNOWN:-'^$'}
T=$(mktemp -d) || exit 1
fails=0
say() { printf '%s\n' "$*"; }
bad() { say "  FAIL $*"; fails=$((fails + 1)); }
good() { say "  ok   $*"; }

bring_up() {
    printf '%s\n' "$@" | sudo tee /Library/ArcXe/config > /dev/null
    local n0; n0=$(grep -c '== end\|== off' /Library/ArcXe/trace.log)
    sudo sysctl debug.arcxe_run=1 > /dev/null
    for _ in $(seq 1 600); do
        [ "$(grep -c '== end\|== off' /Library/ArcXe/trace.log)" != "$n0" ] && break
        perl -e 'select(undef,undef,undef,0.25)'
    done
    grep '== end\|== off' /Library/ArcXe/trace.log | tail -1 | sed 's/^\[ *[0-9]* ms\] //'
}
in_use() { sudo "$C" 2>&1 | sed -n 's/.*in use at open: //p' | head -1; }
pids() { for p in WindowServer Dock Finder loginwindow SystemUIServer ControlCenter; do printf '%s=%s ' "$p" "$(pgrep -x "$p" | head -1)"; done; }
reports() { ls /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -E '\.(ips|crash|panic|diag|hang)$' | sort; }
publish() { sudo sysctl debug.arcxe_metal="$1" > /dev/null 2>&1 || bad "the accelerator service could not be published"; sleep 1; }
unpublish() { sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1; }
summary() { tail -1 "$1" | grep -E '^[0-9]+ checks, [0-9]+ failed' || echo "NO SUMMARY ($(tail -1 "$1" | cut -c1-120))"; }
# a run passes if it ended with its summary and every failed check is a known one
unknown_fails() { grep -E '^ +FAIL ' "$1" | grep -v -E "$KNOWN"; }
passed() { tail -1 "$1" | grep -q -E '^[0-9]+ checks, [0-9]+ failed' && [ -z "$(unknown_fails "$1")" ]; }
known_count() { grep -E '^ +FAIL ' "$1" | grep -c -E "$KNOWN"; }
run() {   # run <what> <output file> <command...>: one run that must pass
    local what=$1 out=$2; shift 2
    "$@" > "$out" 2>&1
    if passed "$out"; then
        good "$what: $(summary "$out"), $(known_count "$out") of them known limits"
    else
        bad "$what: $(summary "$out")"; unknown_fails "$out" | head -8 | cut -c1-300
    fi
}

saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; exit 1; }
mem0=$(in_use); pids0=$(pids); reports > "$T/reports0"
say "before: driver memory in use: $mem0"
say "before: $pids0"

say "--- every part once, through Metal's loader, as $(id -un)"
publish "$W"
run "all parts" "$T/all.out" "$M" --all --unannounced ${REC:+--record "$REC"}
unpublish
grep -E '^[a-z]+: [0-9]+ checks' "$T/all.out" | sed 's/^/       /'
grep -E '^ +(skip|FAIL) ' "$T/all.out" | cut -c1-260 | sed 's/^ */       /'
grep -E '^ +caps: ' "$T/all.out" | cut -c1-300

say "--- Apple's frameworks on the device: Core Image, MetalKit, Metal Performance Shaders, SpriteKit, SceneKit"
publish "$W"
run "frameworks" "$T/fw.out" "$M" --only frameworks ${REC:+--record "$REC.frameworks"}
unpublish
grep -E '^ +(skip|FAIL) |asked the driver|^ +-\[|MPSSupportsMTLDevice' "$T/fw.out" | cut -c1-260 | sed 's/^ */       /'

say "--- a CAMetalLayer on the device, without a window: drawables, presenting, what is then in a drawable's surface"
publish "$W"
run "layer" "$T/layer.out" "$M" --only layer ${REC:+--record "$REC.layer"}
ARCXE_METAL_SURFACE_COPY=1 "$M" --only layer > "$T/layer-copy.out" 2>&1
unpublish
grep -E '^ +(skip|FAIL) ' "$T/layer.out" | cut -c1-260 | sed 's/^ */       /'
if passed "$T/layer-copy.out"; then good "layer, the surfaces kept in step through the CPU (ARCXE_METAL_SURFACE_COPY=1): $(summary "$T/layer-copy.out")"; else bad "layer through the CPU: $(summary "$T/layer-copy.out")"; unknown_fails "$T/layer-copy.out" | head -8 | cut -c1-300; fi

# a process that is killed while the card copies frames into surfaces whose pages it was given: the kext has to
# take the pages back, and the next process draws
publish "$W"
killed=0
for k in 1 2 3 4; do
    "$M" --only layer --sub cost -v > "$T/kill.$k" 2>&1 &
    victim=$!
    sleep 2
    grep -q 'cost: 640 x 480' "$T/kill.$k" && kill -9 $victim 2>/dev/null && killed=$((killed + 1))
    wait $victim 2>/dev/null
done
run "layer again, after them" "$T/layer2.out" "$M" --only layer
unpublish
[ $killed -eq 4 ] && good "4 processes were killed while they presented frames of 1280 x 720 and 2560 x 1440 pixels" || bad "only $killed of 4 processes could be killed while they presented"

say "--- repeated"
publish "$W"
run "every part five times in one process" "$T/loop.out" "$M" --all --unannounced --loop 5
# (each sequence of a run looks for the service again, so it stays until the three are done)
for k in 1 2 3; do "$M" --all --unannounced --loop 2 > "$T/par.$k" 2>&1 & done
wait; unpublish
n=0; for k in 1 2 3; do passed "$T/par.$k" && n=$((n + 1)); done
[ $n -eq 3 ] && good "3 processes at once, every part twice each: 3 passed ($(summary "$T/par.1"))" || { bad "3 processes at once: $n passed"; for k in 1 2 3; do unknown_fails "$T/par.$k" | head -3 | cut -c1-300; done; }

say "--- a kernel that never ends"
publish "$W"
"$M" --only lost -v > "$T/lost.out" 2>&1
unpublish
if passed "$T/lost.out"; then good "lost: $(summary "$T/lost.out")"; else bad "lost: $(summary "$T/lost.out")"; grep FAIL "$T/lost.out" | head -8 | cut -c1-300; fi
grep -E 'status [0-9], error' "$T/lost.out" | cut -c1-330
sudo dmesg | grep 'ArcXe: ERROR' | tail -2 | sed 's/^.*ArcXe: ERROR: //' | cut -c1-200 | sed 's/^/       kernel log: /'
publish "$W"
run "every part again, in a new process, after the lost device" "$T/after.out" "$M" --all --unannounced
unpublish
# the same beside a process that is drawing: that one must not notice
publish "$W"
"$M" --all --unannounced --loop 4 > "$T/beside.out" 2>&1 &
beside=$!
sleep 2
"$M" --only lost > "$T/lost2.out" 2>&1
wait $beside; unpublish
if passed "$T/lost2.out"; then good "lost, beside a process that draws: $(summary "$T/lost2.out")"; else bad "lost, beside a process that draws: $(summary "$T/lost2.out")"; grep FAIL "$T/lost2.out" | head -8 | cut -c1-300; fi
if passed "$T/beside.out"; then good "the process that drew meanwhile, every part four times: $(summary "$T/beside.out")"; else bad "the process that drew meanwhile: $(summary "$T/beside.out")"; unknown_fails "$T/beside.out" | head -8 | cut -c1-300; fi

if [ -n "$DEBUG" ]; then
    say "--- with Mesa's assertions on (the development path: $DEBUG)"
    dbg() { ARCXE_METAL=1 "$M" --bundle "$DEBUG" "$@"; }
    dbg --all --unannounced > "$T/d-all.out" 2>&1
    if passed "$T/d-all.out"; then good "every part: $(summary "$T/d-all.out")"; else bad "every part: $(summary "$T/d-all.out")"; grep -E 'FAIL|ssert' "$T/d-all.out" | head -8 | cut -c1-300; fi
    dbg --only frameworks > "$T/d-fw.out" 2>&1
    if passed "$T/d-fw.out"; then good "frameworks: $(summary "$T/d-fw.out")"; else bad "frameworks: $(summary "$T/d-fw.out")"; grep -E 'FAIL|ssert' "$T/d-fw.out" | head -8 | cut -c1-300; fi
    dbg --only layer > "$T/d-layer.out" 2>&1
    if passed "$T/d-layer.out"; then good "layer: $(summary "$T/d-layer.out")"; else bad "layer: $(summary "$T/d-layer.out")"; grep -E 'FAIL|ssert' "$T/d-layer.out" | head -8 | cut -c1-300; fi
    dbg --all --unannounced --loop 3 > "$T/d-beside.out" 2>&1 &
    beside=$!
    sleep 2
    dbg --only lost > "$T/d-lost.out" 2>&1
    wait $beside
    if passed "$T/d-lost.out"; then good "lost, beside a process that draws: $(summary "$T/d-lost.out")"; else bad "lost: $(summary "$T/d-lost.out")"; grep -E 'FAIL|ssert' "$T/d-lost.out" | head -8 | cut -c1-300; fi
    if passed "$T/d-beside.out"; then good "the process that drew meanwhile: $(summary "$T/d-beside.out")"; else bad "the process that drew meanwhile: $(summary "$T/d-beside.out")"; grep -E 'FAIL|ssert' "$T/d-beside.out" | head -8 | cut -c1-300; fi
    assertions=$(cat "$T"/d-*.out | grep -c -i 'assertion')
    [ "$assertions" -eq 0 ] && good "no assertion of Mesa's" || bad "$assertions lines with an assertion"
fi

say "--- afterwards"
sleep 2
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is what it was: $mem1" || bad "driver memory in use: $mem1 (before: $mem0)"
sudo "$C" > "$T/c.out" 2>&1; grep -q -E '^[0-9]+ checks, 0 failed' "$T/c.out" && good "arcxe-client: $(grep -E 'checks,' "$T/c.out" | tail -1)" || bad "arcxe-client: $(tail -1 "$T/c.out")"
sudo "$C" --anv > "$T/c.out" 2>&1; grep -q ' 0 failed' "$T/c.out" && good "arcxe-client --anv: $(grep -E 'checks,' "$T/c.out" | tail -1 | cut -c1-60)" || bad "arcxe-client --anv: $(tail -1 "$T/c.out")"
sudo "$V" > "$T/v.out" 2>&1; tail -1 "$T/v.out" | grep -q -E '^[0-9]+ checks, 0 failed' && good "arcxe-vk: $(tail -1 "$T/v.out")" || bad "arcxe-vk: $(tail -1 "$T/v.out")"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1" | tr '\n' ' ')
[ -z "$new" ] && good "no new crash, hang or panic report" || bad "new reports: $new"
say "restoring the config: $(printf '%s' "$saved" | tr '\n' ' ') -> $(bring_up $saved)"
say "$([ $fails -eq 0 ] && echo "ALL PASSED" || echo "$fails FAILED")"
rm -rf "$T"
exit $((fails > 0))
