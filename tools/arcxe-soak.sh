#!/bin/bash
# Watches a WindowServer that composites on the card (the boot session, docs/HANDOFF.md) and writes one line a
# minute: its process, age, CPU and memory, who is at the console, and the display pipe's counts. It only reads
# (a read of sysctl debug.arcxe_agdc makes the kext write its report anew; ioreg; ps): nothing of the session is
# touched, no bring-up is asked for, no device is opened. It ends when that WindowServer is gone (and then says
# what the trace and the reports folder have of it) or after the given number of hours.
#
# Usage, on the machine with the card, as any user:
#   nohup tools/arcxe-soak.sh [log file: out/vm/soak.log] [hours: 12] [seconds between lines: 60] > /dev/null 2>&1 &
set -u
LOG=${1:-out/vm/soak.log}; HOURS=${2:-12}; STEP=${3:-60}
mkdir -p "$(dirname "$LOG")"
WS=$(pgrep -x WindowServer | head -1)
[ -n "$WS" ] || { echo "no WindowServer" >> "$LOG"; exit 1; }
pipe() {
    sysctl -n debug.arcxe_agdc > /dev/null 2>&1
    ioreg -r -c ArcXe -d 1 -w0 | grep -o '"ArcXePipe" = {[^}]*}' | tr ',' '\n' \
        | grep -E '"(Begun|Completed|Failed[A-Za-z]*|Dropped|GaveUpWaiting|ClientsOpen|QueuedNow)"=' | tr -d '"' | tr '\n' ' '
}
reports() { ls /Library/Logs/DiagnosticReports 2>/dev/null | grep -c -E '\.(ips|panic|hang|spin|diag)$'; }
R0=$(reports)
{
    echo "== soak of WindowServer $WS begins $(date '+%Y-%m-%d %H:%M:%S'), a line every $STEP s, $HOURS h at most"
    echo "   compositor: $(/usr/bin/log show --last 30m --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "BootSet"' 2>/dev/null | grep "WindowServer\[$WS" | tail -1 | sed 's/^.*\] //')"
    echo "   kexts: $(kmutil showloaded 2>/dev/null | grep -o 'com.arcxe.driver.[A-Za-z]* ([0-9.]*)' | tr '\n' ' ')"
} >> "$LOG"
END=$(( $(date +%s) + HOURS * 3600 ))
while [ "$(date +%s)" -lt "$END" ]; do
    now=$(pgrep -x WindowServer | head -1)
    if [ "$now" != "$WS" ]; then
        {
            echo "== $(date '+%H:%M:%S') WindowServer $WS is gone (now: ${now:-none})"
            echo "   reports: $R0 before, $(reports) now; newest: $(ls -t /Library/Logs/DiagnosticReports | head -3 | tr '\n' ' ')"
            echo "   trace: $(tail -4 /Library/ArcXe/trace.log 2>/dev/null | cut -c1-300)"
            echo "   pipe: $(pipe)"
        } >> "$LOG"
        exit 0
    fi
    # (no rss: WindowServer ended after pgrep above; round again, where pgrep finds it gone)
    rss=$(ps -o rss= -p "$WS" | tr -d ' ')
    [ -n "$rss" ] || { sleep 1; continue; }
    echo "$(date '+%H:%M:%S') ws=$WS age=$(ps -o etime= -p "$WS" | tr -d ' ') cpu=$(ps -o pcpu= -p "$WS" | tr -d ' ') rss=$(( rss / 1024 ))M console=$(stat -f %Su /dev/console) load=$(sysctl -n vm.loadavg | awk '{print $2}') reports=$(reports) $(pipe)" >> "$LOG"
    sleep "$STEP"
done
echo "== $(date '+%H:%M:%S') the $HOURS h are over; WindowServer $WS still there. pipe: $(pipe)" >> "$LOG"
