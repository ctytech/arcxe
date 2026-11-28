#!/bin/bash
# One bring-up asked for by hand, on the machine with the card: writes the settings into /Library/ArcXe/config,
# asks for the run, waits for its end, and prints how it ended and what the driver says of it. What the test scripts
# do inside themselves (tests/metal/run_parts.sh: bring_up), as a tool of its own.
# Usage: tools/arcxe-bringup.sh [-q] level=8 auto=0 [key=value ...]      (needs sudo without a password)
#   -q   only the line the run ended with
set -u
QUIET=0; [ "${1:-}" = "-q" ] && { QUIET=1; shift; }
[ $# -gt 0 ] || { echo "usage: $0 [-q] level=<n> auto=0 [key=value ...]" >&2; exit 2; }
T=/Library/ArcXe/trace.log
printf '%s\n' "$@" | sudo -n tee /Library/ArcXe/config > /dev/null || { echo "cannot write /Library/ArcXe/config" >&2; exit 1; }
n0=$(sudo -n grep -c '== end\|== off' $T)
sudo -n sysctl debug.arcxe_run=1 > /dev/null || { echo "the run was refused (sysctl debug.arcxe_run)" >&2; exit 1; }
ended=0
for _ in $(seq 1 1200); do
    [ "$(sudo -n grep -c '== end\|== off' $T)" != "$n0" ] && { ended=1; break; }
    perl -e 'select(undef,undef,undef,0.25)'
done
[ $ended = 1 ] || { echo "no end after 300 s; the trace's last lines:"; sudo -n tail -5 $T; exit 3; }
END=$(sudo -n grep '== end\|== off' $T | tail -1 | sed 's/^\[ *[0-9]* ms\] //')
echo "$END"
[ $QUIET = 1 ] && exit 0
ioreg -r -c ArcXe -d 1 -w0 | grep -E '"ArcXe(State|Stage|StageNumber|FailedStage|Error|Serving)" = ' | sed 's/^[ |]*//'
exit 0
