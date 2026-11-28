#!/bin/bash
# The Metal driver on the card: tools/arcxe-metal run in the ways that matter, with the driver's memory and the
# desktop looked at before and after. On the machine with the card, as an ordinary user with passwordless sudo.
#
# Usage: tests/metal/run_metal.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [seconds]
#   <arcxe-metal>   tools/arcxe-metal.m, built; its name must be in /Library/ArcXe/metal-allow
#   <arcxe-client>  tools/arcxe-client.c, built: says how much memory the driver has in use, and is the old client test
#   <arcxe-vk>      tools/arcxe-vk.c, built, with libvulkan_intel.dylib beside it: the Vulkan test
#   [seconds]       how long the accelerator service is published for each group of runs (default 120)
# The bundle must be installed (package/install_metal.sh). The config in /Library/ArcXe/config is put back at the
# end and the driver brought up with it, which also takes the accelerator service away.
set -u
M=${1:?usage: tests/metal/run_metal.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [seconds]}; C=${2:?}; V=${3:?}; W=${4:-120}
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
# the last line of a run of the test program: "<n> checks, <m> failed, ..."
summary() { tail -1 "$1" | grep -E '^[0-9]+ checks, [0-9]+ failed' || echo "NO SUMMARY ($(tail -1 "$1" | cut -c1-120))"; }
passed() { tail -1 "$1" | grep -q -E '^[0-9]+ checks, 0 failed'; }
run() {   # run <what> <command...>: one run that must pass
    local what=$1; shift
    "$@" > "$T/run.out" 2>&1
    if passed "$T/run.out"; then good "$what: $(summary "$T/run.out")"; else bad "$what: $(summary "$T/run.out")"; grep FAIL "$T/run.out" | head -5; fi
}

saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; exit 1; }
mem0=$(in_use); pids0=$(pids); reports > "$T/reports0"
say "before: driver memory in use: $mem0"
say "before: $pids0"

say "--- once, as this user and as root"
publish "$W"
run "as $(id -un)" "$M"
run "as root" sudo "$M"
say "--- repeated"
run "1000 frames on one device" "$M" --frames 1000
run "20 sequences in one process" "$M" --loop 20
n=0; for _ in $(seq 1 20); do "$M" > "$T/p.out" 2>&1; passed "$T/p.out" && n=$((n + 1)); done
[ $n -eq 20 ] && good "20 processes in a row, each with a device of its own: 20 passed" || bad "20 processes in a row: $n passed"
publish "$W"
for k in 1 2 3 4 5; do "$M" --frames 50 --loop 4 > "$T/par.$k" 2>&1 & done; wait
n=0; for k in 1 2 3 4 5; do passed "$T/par.$k" && n=$((n + 1)); done
[ $n -eq 5 ] && good "5 processes at once, 4 sequences of 50 frames each: 5 passed ($(summary "$T/par.1"))" || bad "5 processes at once: $n passed"

say "--- processes that exit in the middle"
n=0; for _ in $(seq 1 16); do "$M" --die-mid > "$T/d.out" 2>&1; grep -q "exiting without waiting" "$T/d.out" && n=$((n + 1)); done
[ $n -eq 16 ] && good "16 processes exited after committing a frame, without waiting and without giving anything back" || bad "exit in the middle: $n of 16 got as far as the commit"
"$M" --frames 3000 > "$T/long.out" 2>&1 &
n=0; for _ in $(seq 1 8); do "$M" --die-mid > "$T/d.out" 2>&1; grep -q "exiting without waiting" "$T/d.out" && n=$((n + 1)); done
wait
passed "$T/long.out" && [ $n -eq 8 ] && good "8 more beside a process drawing 3000 frames, which passed: $(summary "$T/long.out")" \
    || bad "exit in the middle beside a running process: $n of 8, the other: $(summary "$T/long.out")"

say "--- who gets a device"
publish "$W"
cp "$M" "$T/not-on-the-list"
"$T/not-on-the-list" --only devices > "$T/n.out" 2>&1
grep -q "Metal lists 0" "$T/n.out" && good "a process whose name is not on the list: Metal lists no device" || bad "a process not on the list: $(head -1 "$T/n.out")"
ARCXE_METAL=1 "$T/not-on-the-list" > "$T/n.out" 2>&1
passed "$T/n.out" && good "the same with ARCXE_METAL=1: $(summary "$T/n.out")" || bad "not on the list, with ARCXE_METAL=1: $(summary "$T/n.out")"
ARCXE_METAL=0 "$M" --only devices > "$T/n.out" 2>&1
grep -q "Metal lists 0" "$T/n.out" && good "a listed process with ARCXE_METAL=0: Metal lists no device" || bad "ARCXE_METAL=0: $(head -1 "$T/n.out")"

say "--- a device that outlives the service"
publish 3
"$M" --frames 20000 > "$T/out.out" 2>&1
left=$(sysctl -n debug.arcxe_metal); gone=$(ioreg -r -c ArcXeAccelerator -d 1 | grep -c ArcXeAccelerator)
passed "$T/out.out" && [ "$left" = 0 ] && [ "$gone" = 0 ] \
    && good "20000 frames on a device whose service was taken away after 3 s: $(summary "$T/out.out")" \
    || bad "device outliving the service (service left $left s, in registry $gone): $(summary "$T/out.out")"
"$M" --only devices > "$T/n.out" 2>&1
grep -q "Metal lists 0" "$T/n.out" && good "with the service gone, a new process is listed no device" || bad "service gone: $(head -1 "$T/n.out")"

say "--- afterwards"
sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1
sleep 2
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is what it was: $mem1" || bad "driver memory in use: $mem1 (before: $mem0)"
sudo "$C" > "$T/c.out" 2>&1; grep -q -E '^[0-9]+ checks, 0 failed' "$T/c.out" && good "arcxe-client: $(grep -E 'checks,' "$T/c.out" | tail -1)" || bad "arcxe-client: $(tail -1 "$T/c.out")"
sudo "$C" --anv > "$T/c.out" 2>&1; grep -q ' 0 failed' "$T/c.out" && good "arcxe-client --anv: $(grep -E 'checks,' "$T/c.out" | tail -1 | cut -c1-60)" || bad "arcxe-client --anv: $(tail -1 "$T/c.out")"
run "arcxe-vk" sudo "$V"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1" | tr '\n' ' ')
[ -z "$new" ] && good "no new crash, hang or panic report" || bad "new reports: $new"
say "restoring the config: $(printf '%s' "$saved" | tr '\n' ' ') -> $(bring_up $saved)"
say "$([ $fails -eq 0 ] && echo "ALL PASSED" || echo "$fails FAILED")"
rm -rf "$T"
exit $((fails > 0))
