#!/bin/bash
# SPDX-License-Identifier: MIT
#
# The kext's display pipe on the card (kexts/ArcXe/arcxe_pipe.h; docs/HOW-IT-WORKS.md section 9), in three steps
# that are asked for one at a time, because each puts something new into the registry of a running desktop:
#
#   off    the key is off (no pipe=1): the AGDC object is refused, the accelerator answers no type 4, nothing new
#          is in the registry. Publishes the accelerator service for a few seconds.
#   agdc   the AGDC object alone: made for <seconds>, looked at (the registry, what the kernel's GPU wrangler made
#          of it, the kernel's log, WindowServer's and the desktop's processes four times a second), taken away.
#          The moment a process of the desktop changes, it is taken away at once.
#   pipe   the object and the accelerator service together, and the test program as root in the presentation
#          code's part (arcxe-metal --only pipe): the map's questions, a frame the card drew, many transactions,
#          two clients, a client killed in the middle, a surface freed before its transaction ends, a transaction
#          while the card is busy. Nothing is copied to the screen: the destination is a surface of the test's.
#
# WindowServer does not meet the pipe in any of them: the object lets no task open it, and the accelerator's pipe
# client is root's. Usage:
#   tests/metal/run_pipe.sh <arcxe-metal> <arcxe-client> off|agdc|pipe [seconds]
# To be run on the test PC as the user who owns the checkout (sudo without a password). The config is put back at
# the end and the driver brought up with it, which takes the object and the service away whatever happened.
M=${1:?usage: tests/metal/run_pipe.sh <arcxe-metal> <arcxe-client> off|agdc|pipe [seconds]}; C=${2:?}; STEP=${3:?}; W=${4:-20}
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
passed() { tail -1 "$1" | grep -q -E '^[0-9]+ checks, 0 failed'; }
agdc_objects() { ioreg -r -c AppleGraphicsDeviceControl -d 1 2>/dev/null | grep -c '^+-o '; }
ours() { ioreg -r -c ArcXeGraphicsDeviceControl -d 1 2>/dev/null | grep -c '^+-o '; }
accel() { ioreg -r -c ArcXeAccelerator -d 1 2>/dev/null | grep -c '^+-o '; }
wrangler() { ioreg -l -w0 -r -c AppleGPUWrangler -d 1 2>/dev/null | grep '"debug-gpus"' | sed 's/^ *| *//' | cut -c1-900; }
pipe_state() { ioreg -r -c ArcXe -d 1 2>/dev/null | grep '"ArcXePipe"' | sed 's/^ *| *//' | cut -c1-1400; }
field() { pipe_state | tr ',{}' '\n\n\n' | sed -n "s/^\"$1\"=//p" | head -1; }
take_away() { sudo sysctl debug.arcxe_agdc=0 > /dev/null 2>&1; sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1; }
# watches the desktop's processes four times a second for <seconds>; takes everything away at the first change
watch() {
    local n=$(( $1 * 4 )) i
    for i in $(seq 1 "$n"); do
        if [ "$(pids)" != "$pids0" ]; then
            take_away
            bad "a process of the desktop changed after $(( i / 4 )) s: everything was taken away at once ($(pids))"
            return 1
        fi
        perl -e 'select(undef,undef,undef,0.25)'
    done
    return 0
}

saved=$(cat /Library/ArcXe/config)
trap 'take_away; printf "%s\n" "$saved" | sudo tee /Library/ArcXe/config > /dev/null' INT TERM
pids0=$(pids); reports > "$T/reports0"; agdc0=$(agdc_objects)
t_start=$(date "+%Y-%m-%d %H:%M:%S")
say "before: $pids0"
say "before: objects of class AppleGraphicsDeviceControl in the registry: $agdc0 (the GPU wrangler is one)"
say "before: the wrangler's GPUs: $(wrangler)"

case "$STEP" in
off)
    say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
    mem0=$(in_use)
    say "--- the key is off: $(pipe_state)"
    opens0=$(field ClientOpens); made0=$(field AGDCPublishes)
    sudo sysctl debug.arcxe_agdc=10 > "$T/agdc.out" 2>&1
    [ "$(ours)" = 0 ] && grep -q -i 'not permitted' "$T/agdc.out" && good "the AGDC object is refused without pipe=1 ($(tr '\n' ' ' < "$T/agdc.out"))" \
        || bad "debug.arcxe_agdc without pipe=1: $(cat "$T/agdc.out"); objects: $(ours)"
    sudo sysctl debug.arcxe_metal=8 > /dev/null 2>&1; sleep 1
    sudo "$M" --only pipe --sub pipe.open > "$T/open.out" 2>&1
    grep -q 'accelerator there, AGDC object not there, IOServiceOpen type 4: 0xe00002c7' "$T/open.out" \
        && good "the accelerator answers no type 4, as in 0.9.0 ($(grep 'pipe.open' "$T/open.out" | cut -c1-120))" \
        || bad "type 4 with the key off: $(grep 'pipe.open' "$T/open.out" | cut -c1-160)"
    watch 2
    take_away
    # (the kext counts from the boot, and writes its count into the registry at a bring-up)
    bring_up level=8 auto=0 client-any-user=1 metal=1 > /dev/null
    [ "$(field ClientOpens)" = "$opens0" ] && [ "$(field AGDCPublishes)" = "$made0" ] && good "the kext made no object and opened no client (since the boot: $made0 objects, $opens0 clients)" \
        || bad "the kext's state: $(pipe_state)"
    ;;
agdc)
    say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 pipe=1)"
    mem0=$(in_use)
    say "--- the AGDC object alone, for $W s"
    sudo dmesg > "$T/dmesg0" 2>/dev/null
    sudo sysctl debug.arcxe_agdc="$W" > "$T/agdc.out" 2>&1 || bad "the object was not made: $(cat "$T/agdc.out")"
    watch 1
    [ "$(ours)" = 1 ] && good "the object is in the registry" || bad "the object is not in the registry"
    ioreg -l -w0 -r -c ArcXeGraphicsDeviceControl -d 1 > "$T/object.txt" 2>&1
    say "       $(grep -E '^\+-o' "$T/object.txt" | cut -c1-200)"
    grep -E '"(NeedsPolicyDriver|IOUserClientClass|ArcXeVersion|IOClass|IOProviderClass)"' "$T/object.txt" | sed 's/^ *| */       /' | cut -c1-160
    say "       its parent: $(ioreg -r -c ArcXeGraphicsDeviceControl -t 2>/dev/null | grep -E '^\s*[| ]*\+-o' | tail -2 | head -1 | sed 's/^[ |]*+-o //' | cut -c1-80)"
    [ "$(agdc_objects)" = $((agdc0 + 1)) ] && good "objects of the class: $agdc0 before, $(agdc_objects) now" || bad "objects of the class: $agdc0 before, $(agdc_objects) now"
    say "       the wrangler's GPUs now: $(wrangler)"
    [ "$(ioreg -r -c AppleGraphicsDevicePolicy -d 1 2>/dev/null | grep -c '^+-o ')" = 0 ] \
        && good "AppleGraphicsDevicePolicy has not attached (no object of its class)" || bad "an AppleGraphicsDevicePolicy object is in the registry"
    say "       what the object was asked: $(pipe_state | tr ',' '\n' | grep -E 'Asked|LastUnknown|BadSizes' | tr '\n' ' ')"
    [ "$(field AskedInit)" -ge 1 ] 2>/dev/null && good "the wrangler asked attribute 3, its start signal, and was refused ($(field AskedInit) time(s))" \
        || say "       (attribute 3 was not asked within the first second)"
    watch $(( W > 6 ? W - 4 : 2 ))
    say "       what the object was asked by the end: $(pipe_state | tr ',' '\n' | grep -E 'Asked|LastUnknown|BadSizes' | tr '\n' ' ')"
    sudo sysctl debug.arcxe_agdc=0 > /dev/null 2>&1
    sleep 1
    [ "$(ours)" = 0 ] && [ "$(agdc_objects)" = "$agdc0" ] && good "taken away: objects of the class back at $agdc0" || bad "after taking it away: $(ours) of ours, $(agdc_objects) of the class"
    say "       the wrangler's GPUs after: $(wrangler)"
    sudo dmesg > "$T/dmesg1" 2>/dev/null
    say "       the kernel's log meanwhile:"
    comm -13 "$T/dmesg0" "$T/dmesg1" 2>/dev/null | cut -c1-200 | sed 's/^/         /' | head -30
    watch 2
    ;;
pipe)
    say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1 pipe=1)"
    mem0=$(in_use)
    say "--- the object and the accelerator service, and the test program in the presentation code's part"
    sudo sysctl debug.arcxe_agdc=900 > /dev/null 2>&1 || bad "the object was not made"
    sudo sysctl debug.arcxe_metal=900 > /dev/null 2>&1 || bad "the accelerator service was not published"
    watch 1
    [ "$(ours)" = 1 ] && [ "$(accel)" -ge 1 ] && good "both are in the registry" || bad "in the registry: $(ours) object, $(accel) accelerator"
    ws0=$(pgrep -x WindowServer | head -1)
    t0=$(date +%s)
    sudo /usr/bin/env ${PIPE_ENV:-AMT_PIPE_X=1} "$M" --only pipe ${PIPE_SUB:+--sub "$PIPE_SUB"} > "$T/pipe.out" 2>&1 &
    run=$!
    while kill -0 $run 2>/dev/null; do
        if [ "$(pids)" != "$pids0" ]; then
            sudo pkill -9 -x arcxe-metal 2>/dev/null; take_away
            bad "a process of the desktop changed: the test was ended and everything taken away ($(pids))"
            break
        fi
        sleep 1
    done
    wait $run 2>/dev/null
    cp "$T/pipe.out" "${PIPE_OUT:-/tmp/arcxe-pipe.out}" 2>/dev/null
    if passed "$T/pipe.out"; then good "pipe ($(( $(date +%s) - t0 )) s): $(tail -1 "$T/pipe.out")"; else bad "pipe: $(tail -1 "$T/pipe.out")"; fi
    grep -E '^ +(FAIL|skip) ' "$T/pipe.out" | cut -c1-330 | sed 's/^ */       /'
    grep -E '^pipe\.(busy|many):' "$T/pipe.out" | cut -c1-330 | sed 's/^/       /'
    if [ -z "${PIPE_SUB:-}" ]; then
        # the control of pipe.busy: without the driver's marks the pipe copies what the surface holds
        sudo /usr/bin/env ARCXE_METAL_PIPE_MARKS=0 "$M" --only pipe --sub pipe.busy -v > "$T/nomarks.out" 2>&1
        say "       without the driver's marks: $(grep '^pipe.busy:' "$T/nomarks.out" | cut -c1-330)"
        # a process that is not root's gets no client
        "$M" --only pipe --sub pipe.open > "$T/open.out" 2>&1
        grep -q 'IOServiceOpen type 4: 0xe00002c1' "$T/open.out" && good "a process that is not root's is refused a client ($(grep 'pipe.open' "$T/open.out" | cut -c1-110))" \
            || bad "type 4 for a process that is not root's: $(grep 'pipe.open' "$T/open.out" | cut -c1-160)"
    fi
    say "       the wrangler's GPUs meanwhile: $(wrangler)"
    take_away
    sleep 1
    # (the kext writes its count into the registry when the object is asked for or taken away; it counts from the boot)
    say "       the kext's count since the boot: $(pipe_state)"
    [ "$(field ClientsOpen)" = 0 ] && good "no client is left open" || bad "clients left open: $(field ClientsOpen)"
    [ "$(ours)" = 0 ] && [ "$(accel)" = 0 ] && [ "$(agdc_objects)" = "$agdc0" ] && good "taken away: no object, no accelerator" || bad "after: $(ours) object, $(accel) accelerator"
    sleep 1
    log show --start "$t_start" --style compact --predicate 'eventMessage BEGINSWITH "ArcXeMTL gate"' 2> /dev/null > "$T/gate.log"
    others=$(grep 'a device:' "$T/gate.log" | grep -v -E 'gate: arcxe-metal(-other-[0-9]+)? \(' | grep -c .)
    [ "$others" -eq 0 ] && good "no process but the test program was given a Metal device ($(grep -c 'ArcXeMTL gate' "$T/gate.log") questions)" \
        || bad "$others answers gave a device to another process"
    ;;
*)
    say "no such step: $STEP"; exit 2 ;;
esac

# what user space said of it: WindowServer's and CoreDisplay's lines about a pipe, an AGDC object or an accelerator
log show --start "$t_start" --style compact --predicate '(process == "WindowServer") AND (eventMessage CONTAINS[c] "AGDC" OR eventMessage CONTAINS[c] "IOPresentment" OR eventMessage CONTAINS[c] "display pipe" OR eventMessage CONTAINS[c] "accelerator")' 2>/dev/null | grep -v '^Timestamp' > "$T/ws.log"
[ -s "$T/ws.log" ] && { say "       WindowServer's log of the time ($(wc -l < "$T/ws.log" | tr -d ' ') lines):"; head -12 "$T/ws.log" | cut -c1-220 | sed 's/^/         /'; } \
    || good "no line of WindowServer's about a pipe, an AGDC object or an accelerator"
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is back at $mem1" || bad "driver memory in use: $mem0 before, $mem1 after"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1")
if [ -z "$new" ]; then good "no new crash, panic or hang report"; else bad "new reports: $(printf '%s ' $new)"; fi
say "config back: $(bring_up $saved)"
[ "$(ours)" = 0 ] && [ "$(accel)" = 0 ] && good "nothing of the pipe is in the registry" || bad "left in the registry: $(ours) object, $(accel) accelerator"
[ "$fails" -eq 0 ] && say "ALL PASSED ($STEP)" || say "$fails FAILED ($STEP)"
exit $(( fails > 0 ))
