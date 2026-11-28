#!/bin/bash
# One watched publish of ArcXe's accelerator service on a machine whose desktop processes CAN load the driver
# bundle (library validation lifted by the machine's owner: docs/HOW-IT-WORKS.md section 9). Every process that
# uses Metal, WindowServer included, is told when the service appears, loads the bundle and asks its class for a
# device; the bundle's gate refuses all but the test program. This script publishes for a time, watches the
# desktop's processes four times a second meanwhile, takes the service away at once if one of them changes, and
# then says what each process did with the bundle.
#
# Usage: tests/metal/publish_desktop.sh <seconds> <arcxe-client> [command...]
#   <seconds>       how long the service is published (the kext's own timer takes it away; 1 to 3600)
#   <arcxe-client>  tools/arcxe-client.c, built: says how much memory the driver has in use
#   [command...]    run while the service is there (the test program, say); without one nothing is run
# On the machine with the card, as an ordinary user with passwordless sudo; the bundle must be installed
# (package/install_metal.sh). The config in /Library/ArcXe/config is put back at the end and the driver brought
# up with it, which takes the service away whatever happened. The machine's owner should be at its screen for
# the first publish after a change of this kind: a hang of a desktop process shows there and not here.
#
# What it reports:
#   - the desktop's processes (WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter) before and
#     after, and every other process that was there before and is gone after;
#   - the gate's own record: its line in the system log for each process that loaded the bundle and asked, with
#     the answer (the bundle writes one line per question: metal/ArcXeMTLDriver.m);
#   - which of the desktop's processes have the bundle's file mapped afterwards (lsof: the kernel's list of a
#     process's files; nothing is attached to);
#   - what the kernel said of the bundle (library validation, a sandbox refusing the list), what any process said
#     of it (a load that failed), what WindowServer logged meanwhile, and whether the watchdog said anything;
#   - WindowServer's processor time before and after (a process that hangs stops using any);
#   - crash, hang and panic reports that are new; the driver's memory in use before and after.
# Exit status 0 when the desktop's processes are the same, no report is new and the command (if any) succeeded.
# PUBLISH_DRY=1 does everything but publish (the bring-up, the looks, the reports): to try the script itself.
set -u
DRY=${PUBLISH_DRY:-0}
S=${1:?usage: tests/metal/publish_desktop.sh <seconds> <arcxe-client> [command...]}; C=${2:?}; shift 2
T=$(mktemp -d) || exit 1
DESK="WindowServer Dock Finder loginwindow SystemUIServer ControlCenter"
BIN=/Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/MacOS/ArcXeMTLDriver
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
pids() { for p in $DESK; do printf '%s=%s ' "$p" "$(pgrep -x "$p" | head -1)"; done; }
everyone() { ps -axo pid=,comm= | awk '{ pid=$1; $1=""; sub(/^ /, ""); n=split($0, a, "/"); print pid, a[n] }' | sort -n; }
reports() { ls /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -E '\.(ips|crash|panic|diag|hang|spin)$' | sort; }
ws_time() { ps -o time= -p "$(pgrep -x WindowServer | head -1)" 2>/dev/null | tr -d ' '; }
tenth() { perl -e 'select(undef,undef,undef,0.25)'; }

[ -f "$BIN" ] || { say "the bundle is not installed ($BIN)"; exit 1; }
saved=$(cat /Library/ArcXe/config)
everyone > "$T/early"          # (a process counts as "there before" only if it was also there now, a bring-up earlier)
say "the bundle's binary: sha256 $(shasum -a 256 "$BIN" | cut -c1-16); boot-args: $(nvram boot-args 2>/dev/null | cut -f2)"
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; bring_up $saved > /dev/null; exit 1; }
mem0=$(in_use); pids0=$(pids); reports > "$T/reports0"; everyone > "$T/now"; wst0=$(ws_time)
comm -12 "$T/early" "$T/now" > "$T/all0"
say "before: driver memory in use: $mem0"
say "before: $pids0"
say "before: $(grep -c . "$T/all0") processes; WindowServer has used $wst0 of processor time"

t0=$(date "+%Y-%m-%d %H:%M:%S")
stopped=""
if [ "$DRY" = 1 ]; then
    say "PUBLISH_DRY=1: NOT published; looking for 3 s"
    dry_end=$(( $(date +%s) + 3 ))
else
    sudo sysctl debug.arcxe_metal="$S" > /dev/null 2>&1 || bad "the accelerator service could not be published"
fi
if [ $# -gt 0 ]; then
    say "published at $t0 for $S s; running: $*"
    "$@" > "$T/cmd.out" 2>&1 &
    CP=$!
else
    say "published at $t0 for $S s; nothing is run meanwhile"
    CP=""
fi
tenth
say "service: $(ioreg -r -c ArcXeAccelerator -d 1 | grep -c 'class ArcXeAccelerator') in the registry, $(sysctl -n debug.arcxe_metal) s left"
looks=0
while :; do
    now=$(pids); looks=$((looks + 1))
    if [ "$now" != "$pids0" ]; then
        sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1
        stopped="after $looks looks: $now"
        [ -n "$CP" ] && kill "$CP" 2> /dev/null
        break
    fi
    left=$(sysctl -n debug.arcxe_metal)
    [ "$DRY" = 1 ] && [ "$(date +%s)" -lt "$dry_end" ] && left=1
    if [ "$left" = 0 ]; then
        [ -z "$CP" ] && break
        kill -0 "$CP" 2> /dev/null || break
    fi
    tenth
done
cmd_status=0
if [ -n "$CP" ]; then wait "$CP"; cmd_status=$?; fi
t1=$(date "+%Y-%m-%d %H:%M:%S")
sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1
sleep 3
say "the service was there from $t0 to $t1; the desktop's processes were looked at $looks times"
[ -z "$stopped" ] || bad "A DESKTOP PROCESS CHANGED WHILE THE SERVICE WAS THERE; the service was taken away at once ($stopped)"
if [ -n "$CP" ]; then
    say "--- the command's last lines (exit status $cmd_status)"
    tail -4 "$T/cmd.out" | sed 's/^/    /'
    [ $cmd_status -eq 0 ] || bad "the command failed (exit status $cmd_status)"
fi

say "--- the desktop afterwards"
pids1=$(pids); everyone > "$T/all1"; wst1=$(ws_time)
say "after:  $pids1"
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
gone=$(comm -23 "$T/all0" "$T/all1" | awk '{print $2 "(" $1 ")"}' | tr '\n' ' ')
say "  processes that were there before and are gone ($(comm -23 "$T/all0" "$T/all1" | grep -c .)): ${gone:-none}"
say "  WindowServer's processor time: $wst0 before, $wst1 after"
[ "$wst1" != "$wst0" ] && good "WindowServer went on using the processor" || say "  NOTE WindowServer used no processor time meanwhile (an idle screen, or a hang: look at the screen)"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1" | tr '\n' ' ')
[ -z "$new" ] && good "no new crash, hang or panic report" || bad "new reports: $new"

say "--- the gate's record: who loaded the bundle and asked, and the answer (process, times asked, answer)"
log show --start "$t0" --style compact --predicate 'eventMessage BEGINSWITH "ArcXeMTL gate"' 2> /dev/null > "$T/gate.log"
sed -n 's/.*ArcXeMTL gate: \(.*\) ([0-9]*): \(.*\)$/\1|\2/p' "$T/gate.log" | sort | uniq -c | sort -k2 | awk -F'|' '{ printf "    %-44s %s\n", $1, $2 }'
say "  $(sed -n 's/.*ArcXeMTL gate: \(.*\) (\([0-9]*\)): .*/\2/p' "$T/gate.log" | sort -u | grep -c .) processes asked, $(grep -c 'a device:' "$T/gate.log") answers were a device"
if grep 'a device:' "$T/gate.log" | grep -v -E 'gate: arcxe-metal \(' | grep -q .; then
    bad "A PROCESS THAT IS NOT THE TEST PROGRAM WAS GIVEN A DEVICE"; grep 'a device:' "$T/gate.log" | grep -v -E 'gate: arcxe-metal \(' | head -5
else
    good "no process but the test program was given a device"
fi
for p in $DESK; do
    grep -q "ArcXeMTL gate: $p (" "$T/gate.log" && say "    $p asked: $(grep "ArcXeMTL gate: $p (" "$T/gate.log" | tail -1 | sed 's/.*): //')" || say "    $p did not ask"
done

say "--- which of the desktop's processes have the bundle's binary mapped"
for p in $DESK; do
    pid=$(pgrep -x "$p" | head -1)
    [ -n "$pid" ] || continue
    sudo lsof -n -p "$pid" 2> /dev/null | grep -q "ArcXeMTLDriver.bundle/Contents/MacOS/ArcXeMTLDriver" && say "    $p ($pid): mapped" || say "    $p ($pid): not mapped"
    sudo lsof -n -p "$pid" 2> /dev/null | grep -q -E "libarcxe_metal|libvulkan_intel|libnvmtl_translate" && bad "$p has the driver itself mapped: it is loaded only for a process that gets a device"
done

say "--- the kernel, about the bundle"
log show --start "$t0" --style compact --predicate 'process == "kernel" AND (eventMessage CONTAINS "ArcXeMTL" OR eventMessage CONTAINS "GPUBundles" OR eventMessage CONTAINS "Library Validation" OR eventMessage CONTAINS "metal-allow")' 2> /dev/null \
    | grep -v -E '^Timestamp|^Filtering' | sed 's/^[0-9-]* [0-9:.]* *[A-Za-z]* *//' | sed 's/([0-9]*)/(pid)/g' | cut -c1-250 | sort | uniq -c | sort -rn | head -12 > "$T/kernel.log"
[ -s "$T/kernel.log" ] && cat "$T/kernel.log" || say "    nothing"
say "--- any process, about a bundle that did not load"
log show --start "$t0" --style compact --predicate '(eventMessage CONTAINS "GPUBundles" OR eventMessage CONTAINS "ArcXeMTLDriver") AND NOT (eventMessage BEGINSWITH "ArcXeMTL gate") AND process != "kernel" AND process != "sudo" AND process != "log"' 2> /dev/null \
    | grep -v -E '^Timestamp|^Filtering' | sed 's/^[0-9-]* [0-9:.]* *[A-Za-z]* *//' | cut -c1-250 | sort | uniq -c | sort -rn | head -8 > "$T/load.log"
[ -s "$T/load.log" ] && cat "$T/load.log" || say "    nothing"
say "--- WindowServer's own lines meanwhile"
log show --start "$t0" --end "$t1" --style compact --predicate 'process == "WindowServer"' 2> /dev/null | grep -v -E '^Timestamp|^Filtering' > "$T/ws.log"
say "    $(grep -c . "$T/ws.log") lines; about accelerators, Metal, GPUs or displays:"
grep -i -E 'accelerat|metal|gpu|compositor|display pipe|CoreDisplay|wrangler|assert|abort|fail' "$T/ws.log" | grep -v 'ArcXeMTL gate' | sed 's/^[0-9-]* [0-9:.]* *[A-Za-z]* *//' | cut -c1-230 | sort | uniq -c | sort -rn | head -10
say "--- the watchdog"
log show --start "$t0" --style compact --predicate '(process == "watchdogd" AND eventMessage CONTAINS[c] "WindowServer") OR (eventMessage CONTAINS[c] "unresponsive" AND process != "log" AND process != "sudo")' 2> /dev/null | grep -v -E '^Timestamp|^Filtering' | cut -c1-200 | head -5 > "$T/wd.log"
[ -s "$T/wd.log" ] && cat "$T/wd.log" || say "    nothing"

say "--- afterwards"
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is what it was: $mem1" || bad "driver memory in use: $mem1 (before: $mem0)"
say "the kext's count: $(ioreg -r -c ArcXe -d 1 | grep '"ArcXeMetal"' | sed 's/.*= //' | cut -c1-200)"
say "restoring the config: $(printf '%s' "$saved" | tr '\n' ' ') -> $(bring_up $saved)"
say "service: $(ioreg -r -c ArcXeAccelerator -d 1 | grep -c 'class ArcXeAccelerator') in the registry"
say "$([ $fails -eq 0 ] && echo "ALL PASSED" || echo "$fails FAILED")"
rm -rf "$T"
exit $((fails > 0))
