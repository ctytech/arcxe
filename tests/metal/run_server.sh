#!/bin/bash
# SPDX-License-Identifier: MIT
#
# The part "server" of tools/arcxe-metal on the card, through Metal's own loader: what a compositor asks of a
# device beyond Core Animation's renderer (the dispatch queues of a command queue, shared events, also between two
# processes with a surface, a surface that has not changed, the store of translated shaders, the headless switch,
# Core Animation on a queue of its own, and SkyLight's and CoreDisplay's own pipelines built from their own shader
# libraries and drawn with). No window, no login session, nothing of WindowServer's: processes of the test
# program's own. The accelerator service is published only while the part runs; the driver's memory and the
# desktop's processes are looked at before and after, WindowServer's process ID while it runs, and afterwards the
# gate's own record of who was given a device.
#
# Usage: tests/metal/run_server.sh <arcxe-metal> <arcxe-client> <record> [seconds] [debug bundle]
#   <arcxe-metal>    tools/arcxe-metal.m, built (out/metal/arcxe-metal: the name is on the allow list)
#   <arcxe-client>   tools/arcxe-client.c, built: says how much memory the driver has in use
#   <record>         what the cases read back (tests/metal/compare.py compares it with the record of Apple's
#                    device: arcxe-metal-ref --ref --only server --record <file> on a Mac)
#   [seconds]        the longest the service stays published (default 900); it is taken away when the part has ended
#   [debug bundle]   a bundle with Mesa's assertions on (out/metal-debug/ArcXeMTLDriver.bundle): the part once more
#                    with it, loaded by hand (no record; without the slowest of SkyLight's shadow shaders, which
#                    Mesa with assertions takes minutes to compile)
#
# To be run on the test PC as the user who owns the checkout (sudo without a password). The config is put back at
# the end and the driver brought up with it, which also takes the accelerator service away.
M=${1:?usage: tests/metal/run_server.sh <arcxe-metal> <arcxe-client> <record> [seconds] [debug bundle]}; C=${2:?}; REC=${3:?}
W=${4:-900}; DEBUG=${5:-}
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
summary() { tail -1 "$1"; }
passed() { tail -1 "$1" | grep -q -E '^[0-9]+ checks, 0 failed'; }

saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; exit 1; }
mem0=$(in_use); pids0=$(pids); ws0=$(pgrep -x WindowServer | head -1); reports > "$T/reports0"
root_store0=$(sudo ls /var/root/Library/Caches/ArcXe 2>/dev/null | wc -l | tr -d ' ')
say "before: driver memory in use: $mem0"
say "before: $pids0"

say "--- what a compositor asks beyond Core Animation's renderer, through Metal's loader"
t_start=$(date "+%Y-%m-%d %H:%M:%S")
publish "$W"
t0=$(date +%s)
"$M" --only server --record "$REC" > "$T/server.out" 2>&1 &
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
cp "$T/server.out" "$REC.out" 2>/dev/null
if passed "$T/server.out"; then good "server ($(( $(date +%s) - t0 )) s): $(summary "$T/server.out")"; else bad "server: $(summary "$T/server.out")"; fi
grep -E '^ +(FAIL|skip) ' "$T/server.out" | cut -c1-330 | sed 's/^ */       /'
grep -E '^  time ' "$T/server.out" | cut -c1-230 | sed 's/^ */       /'

# as root: the same device, and no store of shaders anywhere of root's
sudo "$M" --only server --sub store > "$T/root.out" 2>&1
sudo "$M" --only server --sub blur > "$T/root-blur.out" 2>&1
unpublish
root_store1=$(sudo ls /var/root/Library/Caches/ArcXe 2>/dev/null | wc -l | tr -d ' ')
if passed "$T/root-blur.out" && [ "$root_store0" = "$root_store1" ] && grep -q "a process of root's keeps no store" "$T/root.out"; then
    good "as root: the blur's shaders compile and draw ($(summary "$T/root-blur.out")), and nothing was kept in root's cache folder"
else
    bad "as root: $(summary "$T/root-blur.out"); entries in root's cache folder before $root_store0, after $root_store1"
fi

if [ -n "$DEBUG" ]; then
    say "--- with Mesa's assertions on (the development path: $DEBUG)"
    for c in small queues event surface headless ca_queue blur coredisplay mps; do
        ARCXE_METAL=1 "$M" --bundle "$DEBUG" --only server --sub "$c" > "$T/d-$c.out" 2>&1
        if passed "$T/d-$c.out"; then good "server, $c: $(summary "$T/d-$c.out")"; else bad "server, $c: $(summary "$T/d-$c.out")"; grep -E 'FAIL|ssert' "$T/d-$c.out" | head -6 | cut -c1-300; fi
    done
    assertions=$(cat "$T"/d-*.out | grep -c -i 'assertion')
    [ "$assertions" -eq 0 ] && good "no assertion of Mesa's" || bad "$assertions lines with an assertion"
fi

sleep 2
say "--- the gate's record of the time"
log show --start "$t_start" --style compact --predicate 'eventMessage BEGINSWITH "ArcXeMTL gate"' 2> /dev/null > "$T/gate.log"
others=$(grep 'a device:' "$T/gate.log" | grep -v -E 'gate: arcxe-metal(-other-[0-9]+)? \(' | grep -c .)
say "       $(grep -c 'ArcXeMTL gate' "$T/gate.log") questions of $(sed -n 's/.*ArcXeMTL gate: \(.*\) (\([0-9]*\)): .*/\2/p' "$T/gate.log" | sort -u | grep -c .) processes; $(grep -c 'a device:' "$T/gate.log") answered with a device"
[ "$others" -eq 0 ] && good "no process but the test program (and its copy under another name, with ARCXE_METAL=1) was given a device" \
    || { bad "$others answers gave a device to another process"; grep 'a device:' "$T/gate.log" | grep -v -E 'gate: arcxe-metal(-other-[0-9]+)? \(' | head -4 | cut -c1-200; }
grep -q 'ArcXeMTL gate: WindowServer (.*no device: WindowServer gets none' "$T/gate.log" && good "WindowServer asked and was refused by name" \
    || say "       (WindowServer's question is not in the log of this time)"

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
