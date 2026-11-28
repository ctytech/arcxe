#!/bin/bash
# arcxe-metal --window on the machine with the card: a window of the test program's own, drawn by the card, ON THE
# SCREEN OF WHOEVER IS LOGGED IN AT THE CONSOLE. Run over SSH as that user (passwordless sudo). This is the one
# script of the project that shows something to a person: run it only when they have said yes.
#
# Usage: tests/metal/run_window.sh <arcxe-metal> <arcxe-client> <outfile> [how] [window options...]
#   <arcxe-metal>   tools/arcxe-metal.m, built; its name must be in /Library/ArcXe/metal-allow
#   <arcxe-client>  tools/arcxe-client.c, built: says how much memory the driver has in use
#   <outfile>       where the program's output goes (it is also printed at the end)
#   [how]           plain (default): the accelerator service is published until the program has its device (at most
#                                    PUBLISH seconds, default 6), then taken away; the window goes on
#                   timer:           the service is published for PUBLISH seconds and left to the kext's timer
#                   kill:            as plain, and the program is killed (SIGKILL) KILL_AFTER seconds (default 6)
#                                    after its window came up, while it presents
#   WINDOW_ENV="NAME=value ..."   what the program is to have in its environment (ARCXE_METAL_ABSENT=<file> and the
#                   like; sudo hands nothing on by itself)
#   [window options] passed on: --view layer|mtkview|skview|scnview, --seconds n, --size WxH, --script ..., --fbonly,
#                   --capture file.png, --record file. Without --seconds the window stays 20 s.
#
# What it does: brings the driver up (level 8, serving processes, metal=1), notes the driver's memory in use, the
# desktop's processes and the reports folders; publishes the service; starts the program inside the console user's
# session (launchctl asuser, which is how a process that is not started from the desktop reaches WindowServer); every
# second looks at WindowServer's process ID and at the driver's memory; when the program has ended (or after its
# time and 20 s more, when it is killed) takes the service away, puts the config back and says what it found.
# IF WINDOWSERVER'S PROCESS ID CHANGES the program is killed at once, the service is taken away, and the script
# says so and ends.
set -u
M=${1:?usage: tests/metal/run_window.sh <arcxe-metal> <arcxe-client> <outfile> [plain|timer|kill] [window options...]}; C=${2:?}; OUT=${3:?}
shift 3
# (the program is started from another process's directory: its path is made whole)
case "$M" in /*) ;; *) M="$PWD/$M" ;; esac
case "$OUT" in /*) ;; *) OUT="$PWD/$OUT" ;; esac
HOW=plain
case "${1:-}" in plain|timer|kill) HOW=$1; shift ;; esac
PUBLISH=${PUBLISH:-6}; KILL_AFTER=${KILL_AFTER:-6}
SECONDS_WANTED=20
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do [ "${args[i]}" = --seconds ] && SECONDS_WANTED=${args[i + 1]:-20}; done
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
unpublish() { sudo sysctl debug.arcxe_metal=0 > /dev/null 2>&1; }

console=$(stat -f %Su /dev/console)
[ "$console" = "$(id -un)" ] || { say "the user at the console is '$console', not $(id -un): nothing is started"; exit 1; }
uid=$(id -u)
ws0=$(pgrep -x WindowServer | head -1)
[ -n "$ws0" ] || { say "no WindowServer: nothing is started"; exit 1; }
saved=$(cat /Library/ArcXe/config)
say "bring-up: $(bring_up level=8 auto=0 client-any-user=1 metal=1)"
ioreg -r -c ArcXe -d 1 | grep -q '"ArcXeServing" = Yes' || { say "the driver is not serving processes"; bring_up $saved > /dev/null; exit 1; }
mem0=$(in_use); pids0=$(pids); reports > "$T/reports0"
say "before: driver memory in use: $mem0"
say "before: $pids0"

sudo sysctl debug.arcxe_metal="$PUBLISH" > /dev/null 2>&1 || { say "the accelerator service could not be published"; bring_up $saved > /dev/null; exit 1; }
sleep 1
: > "$OUT"
say "--- $(date '+%H:%M:%S') starting in the session of $console: $(basename "$M") --window ${args[*]} ($HOW)"
# inside the console user's session, as that user; the program's name stays what the allow list names
# (sudo hands no environment on: WINDOW_ENV="NAME=value ..." names what the program is to have of it)
sudo launchctl asuser "$uid" sudo -u "$console" /usr/bin/env ${WINDOW_ENV:-} "$M" --window ${args[@]+"${args[@]}"} > "$OUT" 2>&1 &
launcher=$!
up=0; killed=0; samples=""; taken_away=0; gone_at=""
limit=$((SECONDS_WANTED + 25))
for ((s = 1; s <= limit; s++)); do
    sleep 1
    ws=$(pgrep -x WindowServer | head -1)
    if [ "$ws" != "$ws0" ]; then
        sudo pkill -9 -x "$(basename "$M")"; unpublish
        say "  STOP: WindowServer's process ID changed ($ws0 -> ${ws:-none}) $s s after the start: the program was killed and the service taken away"
        fails=$((fails + 1)); break
    fi
    grep -q '^window: number' "$OUT" 2>/dev/null && [ $up -eq 0 ] && up=$s
    # the service: taken away once the program has its device (plain, kill), or left to the timer
    if [ "$HOW" != timer ] && [ $taken_away -eq 0 ] && { [ $up -gt 0 ] || grep -q 'checks, ' "$OUT"; }; then unpublish; taken_away=$s; fi
    if [ "$HOW" = timer ] && [ -z "$gone_at" ] && ! ioreg -r -c ArcXeAccelerator -d 1 | grep -q ArcXeAccelerator; then gone_at=$s; fi
    if [ "$HOW" = kill ] && [ $up -gt 0 ] && [ $killed -eq 0 ] && [ $((s - up)) -ge "$KILL_AFTER" ]; then
        sudo pkill -9 -x "$(basename "$M")" && killed=$s
    fi
    m=$(sudo sysctl -n debug.arcxe_metal 2>/dev/null)
    # (every ten seconds: what the driver has in use while the window draws; it must not grow from one look to the next)
    if [ $((s % 10)) -eq 0 ]; then
        now=$(in_use); samples="$samples|$now"
        say "       $s s: WindowServer $ws, the service's seconds left: ${m:-?}, driver memory in use: $now"
    fi
    pgrep -x "$(basename "$M")" > /dev/null || break
done
if pgrep -x "$(basename "$M")" > /dev/null; then
    sudo pkill -9 -x "$(basename "$M")"
    bad "the program was still running $limit s after its start and was killed"
fi
wait $launcher 2>/dev/null
unpublish
sleep 2
say "--- the program's output"
cut -c1-400 "$OUT" | sed 's/^/    /'
say "--- afterwards"
[ $up -gt 0 ] && good "the window came up $up s after the start" || bad "the program did not say that its window came up"
case $HOW in
plain)  tail -1 "$OUT" | grep -q -E '^[0-9]+ checks, 0 failed' && good "the program: $(tail -1 "$OUT")" || bad "the program: $(tail -1 "$OUT" | cut -c1-200)"
        [ $taken_away -gt 0 ] && good "the service was taken away $taken_away s after the start; the window went on" ;;
timer)  tail -1 "$OUT" | grep -q -E '^[0-9]+ checks, 0 failed' && good "the program: $(tail -1 "$OUT")" || bad "the program: $(tail -1 "$OUT" | cut -c1-200)"
        [ -n "$gone_at" ] && good "the kext's timer took the service away $gone_at s after the start, while the window was up" || bad "the service was not seen to go while the program ran" ;;
kill)   [ $killed -gt 0 ] && good "the program was killed $killed s after the start, $((killed - up)) s after its window came up, while it presented" || bad "the program was not killed" ;;
esac
# while the window drew: the first look and the last must be the same (a frame leaves nothing behind)
if [ -n "$samples" ]; then
    first=$(printf '%s' "$samples" | cut -d'|' -f2); last=$(printf '%s' "$samples" | awk -F'|' '{print $NF}')
    n=$(printf '%s' "$samples" | awk -F'|' '{print NF - 1}')
    if [ "$n" -ge 2 ]; then
        # (what is in use goes up and down by a surface as frames come and go: it must not have grown)
        kib() { printf '%s' "$1" | sed -n "s/.*$2 \([0-9]*\) KiB.*/\1/p"; }
        if [ "$(kib "$last" system)" -le "$(kib "$first" system)" ] && [ "$(kib "$last" video)" -le "$(kib "$first" video)" ]; then
            good "while the window drew, the driver's memory in use did not grow over $n looks: first $first; last $last"
        else
            bad "while the window drew, the driver's memory in use grew from $first to $last"
        fi
    fi
fi
mem1=$(in_use)
[ "$mem1" = "$mem0" ] && good "driver memory in use is what it was: $mem1" || bad "driver memory in use: $mem1 (before: $mem0)"
pids1=$(pids)
[ "$pids1" = "$pids0" ] && good "WindowServer, Dock, Finder, loginwindow, SystemUIServer, ControlCenter: the same processes as before" || bad "desktop processes changed: $pids1"
reports > "$T/reports1"
new=$(comm -13 "$T/reports0" "$T/reports1" | tr '\n' ' ')
[ -z "$new" ] && good "no new crash, hang or panic report" || bad "new reports: $new"
sudo dmesg | grep 'ArcXe: ERROR' | tail -2 | sed 's/^.*ArcXe: ERROR: //' | cut -c1-200 | sed 's/^/       kernel log: /'
say "restoring the config: $(printf '%s' "$saved" | tr '\n' ' ') -> $(bring_up $saved)"
say "$([ $fails -eq 0 ] && echo "ALL PASSED" || echo "$fails FAILED")"
rm -rf "$T"
exit $((fails > 0))
