#!/bin/bash
# SPDX-License-Identifier: MIT
#
# The part "broad" of tools/arcxe-metal on the card, through Metal's own loader: Apple's frameworks asked for what
# they have (every built-in Core Image filter, the kernels of Metal Performance Shaders, scenes of SceneKit and of
# SpriteKit), a group at a time. The accelerator service is published only while a group runs; the driver's memory
# and the desktop's processes are looked at before and after.
#
# Usage: tests/metal/run_broad.sh <arcxe-metal> <arcxe-client> <record base> [groups] [seconds]
#   <arcxe-metal>   tools/arcxe-metal.m, built (out/metal/arcxe-metal: the name is on the allow list)
#   <arcxe-client>  tools/arcxe-client.c, built: says how much memory the driver has in use
#   <record base>   what each group read back goes into <record base>.<group> (tests/metal/compare.py compares it
#                   with the same group's record of Apple's device: arcxe-metal --ref --only broad --sub <group>)
#   [groups]        which groups, in this order (default "ci mps scenekit spritekit")
#   [seconds]       the longest the service stays published for one group (default 900); it is taken away as soon
#                   as the group has ended
# The environment is passed on (ARCXE_METAL_NO_FAMILY=1: the driver claims no family; AMT_BROAD_SOFTWARE=1: Core
# Image's own software renderer in place of the device).
#
# A case that ends the process is found by the name printed before it; the group is run again without it (at most
# 12 times), and the case is listed as one that ended the process, with the end of what the process wrote.
#
# To be run on the test PC as the user who owns the checkout (sudo without a password). The config is put back at the
# end and the driver brought up with it, which also takes the accelerator service away.
M=${1:?usage: tests/metal/run_broad.sh <arcxe-metal> <arcxe-client> <record base> [groups] [seconds]}; C=${2:?}; REC=${3:?}
GROUPS_=${4:-ci mps scenekit spritekit}; W=${5:-900}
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

saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; exit 1; }
mem0=$(in_use); pids0=$(pids); reports > "$T/reports0"
say "before: driver memory in use: $mem0"
say "before: $pids0"

for g in $GROUPS_; do
    skip=${AMT_BROAD_SKIP:-}; ended=
    for attempt in 1 2 3 4 5 6 7 8 9 10 11 12; do
        publish "$W"
        t0=$(date +%s)
        AMT_BROAD_SKIP=$skip "$M" --only broad --sub "$g" -v --record "$REC.$g" > "$T/$g.out" 2>&1
        code=$?
        unpublish
        [ "$(pids)" = "$pids0" ] || { bad "desktop processes changed during $g: $(pids)"; break 2; }
        if tail -1 "$T/$g.out" | grep -q -E '^[0-9]+ checks, [0-9]+ failed'; then break; fi
        # the process ended before its summary: the case named last is left out the next time
        last=$(grep -E "^   $g\." "$T/$g.out" | tail -1 | sed 's/^ *//')
        [ -n "$last" ] || { bad "$g: the process ended (exit $code) before its first case"; tail -5 "$T/$g.out" | cut -c1-300; break; }
        ended="$ended $last"
        say "       $g: the process ended (exit $code) in $last:"
        grep -v -E '^   [a-z]+\.|^  ok ' "$T/$g.out" | tail -6 | cut -c1-400 | sed 's/^/         | /'
        skip="${skip:+$skip,}$last"
    done
    cp "$T/$g.out" "$REC.$g.out" 2>/dev/null
    line=$(grep -E "^  (ok|FAIL) +(ci|mps|scenekit|spritekit): " "$T/$g.out" | tail -1 | cut -c1-300)
    n_fail=$(grep -c -E '^ +FAIL ' "$T/$g.out")
    if tail -1 "$T/$g.out" | grep -q -E '^[0-9]+ checks, [0-9]+ failed'; then
        say "  $g ($(( $(date +%s) - t0 )) s): ${line#  }"
        [ "$n_fail" = 0 ] || { say "       $n_fail failed checks:"; grep -E '^ +FAIL ' "$T/$g.out" | cut -c1-400 | sed 's/^ */         /'; }
        grep -E '^ +not run: ' "$T/$g.out" | cut -c1-300 | sed 's/^ */       /'
    fi
    [ -z "$ended" ] || { bad "$g: cases that ended the process:$ended"; }
done

sleep 1
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is back at $mem1" || bad "driver memory in use: $mem0 before, $mem1 after"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1")
if [ -z "$new" ]; then good "no new crash, panic or hang report"; else say "       new reports:"; printf '%s\n' "$new" | sed 's/^/         /'; fi
# a report of the test program itself is a case that ended it (listed above); one of a system process is a failure
printf '%s\n' "$new" | grep -v -E '^arcxe-metal|^$' | grep -q . && bad "a new report of a process that is not the test program"

say "config back: $(bring_up $saved)"
[ "$(sysctl -n debug.arcxe_metal 2>/dev/null)" = 0 ] || bad "the accelerator service is still published"
rm -rf "$T"
[ "$fails" = 0 ] && say "ALL RAN" || say "$fails FAILED"
exit $((fails != 0))
