#!/bin/bash
# Publishes ArcXe's accelerator service for a time, runs a command while it is there, and says what the desktop
# made of it. For the first publish on a machine, before anything is relied on: every process that uses Metal,
# WindowServer included, is told when the service appears and tries to load the driver bundle.
#
# Usage: tests/metal/publish_watch.sh <seconds> [command...]     (on the machine with the card; needs sudo)
# The driver must have been brought up by hand with metal=1 in /Library/ArcXe/config and be serving processes.
#
# It reports: whether the service was in the registry and where; the process IDs of WindowServer, Dock, Finder,
# loginwindow, SystemUIServer and ControlCenter before and after; crash, hang and panic reports that are new;
# and what the system log said meanwhile about accelerators, Metal devices, this driver and library validation.
# The whole log of the time is kept in /tmp/arcxe-publish.log.
S=${1:?usage: tests/metal/publish_watch.sh <seconds> [command...]}; shift
L=/tmp/arcxe-publish.log
T=$(mktemp -d) || exit 1
snap() { for p in WindowServer Dock Finder loginwindow SystemUIServer ControlCenter; do printf '%s=%s ' "$p" "$(pgrep -x "$p" | head -1)"; done; }
reports() { ls /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -E '\.(ips|crash|panic|diag|hang)$' | sort; }

before=$(snap); reports > "$T/before"
sudo log stream --style compact --predicate 'process == "WindowServer" OR eventMessage CONTAINS[c] "IOAccelerator" OR eventMessage CONTAINS[c] "MetalDevice" OR eventMessage CONTAINS "ArcXe" OR eventMessage CONTAINS "GPUBundles" OR eventMessage CONTAINS "Library Validation"' > "$L" 2>&1 &
LP=$!
sleep 2
echo "before:  $before"
sudo sysctl debug.arcxe_metal="$S" 2>&1 | tail -1
sleep 1
echo "service: $(ioreg -r -c ArcXeAccelerator -d 1 | grep -c 'class ArcXeAccelerator') in the registry, $(sysctl -n debug.arcxe_metal) s left"
ioreg -r -c ArcXe -d 2 | grep -E '\+-o' | sed 's/ *<class \([A-Za-z]*\),.*/ (\1)/; s/^[ |]*/    /'
if [ $# -gt 0 ]; then
    echo "--- $*"
    "$@"
    echo "--- exit status $?"
fi
while [ "$(sysctl -n debug.arcxe_metal)" != 0 ]; do sleep 1; done
sleep 3
after=$(snap); reports > "$T/after"
echo "after:   $after"
echo "service: $(ioreg -r -c ArcXeAccelerator -d 1 | grep -c 'class ArcXeAccelerator') in the registry"
[ "$before" = "$after" ] && echo "the desktop's processes are the same as before" || echo "THE DESKTOP'S PROCESSES CHANGED"
new=$(comm -13 "$T/before" "$T/after")
[ -z "$new" ] && echo "no new crash, hang or panic report" || echo "NEW REPORTS: $(echo "$new" | tr '\n' ' ')"
sudo kill "$LP" 2> /dev/null; wait "$LP" 2> /dev/null
echo "log ($L): $(grep -c . "$L") lines, $(grep -c 'WindowServer\[' "$L") of WindowServer's; about the service, the bundle and Metal devices:"
grep -i -E 'accelerator|metaldevice|arcxe|GPUBundles|library validation' "$L" | grep -v 'Filtering the log' | grep -v 'amfid' \
    | sed 's/^[0-9-]* [0-9:.]* *[A-Za-z]* *//' | cut -c1-230 | sort | uniq -c | sort -rn | head -12
rm -rf "$T"
