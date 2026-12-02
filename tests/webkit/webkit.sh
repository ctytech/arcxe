#!/bin/bash
# The checks of tests/browser/ in WebKit (tools/arcxe-webkit.m), on the machine with the card: started in the session
# of the user who is logged in, as that user, and afterwards what the driver and the sandbox said about WebKit's GPU
# process meanwhile. Needs no checkout there: copy this script, arcxe-webkit and the scripts to one folder.
#
#   webkit.sh <arcxe-webkit> [arcxe-webkit's arguments: --show, --seconds n, --url URL, script.js ...]
#
# Needs passwordless sudo there (launchctl asuser, and the system log). Safari is not touched: the program's web
# view has a data store of its own that is not kept. Its GPU process is a new one: WebKit starts one for each
# program that shows web content.
set -u
[ $# -ge 1 ] || { sed -n '2,10p' "$0"; exit 2; }
PROG=$(cd "$(dirname "$1")" && pwd)/$(basename "$1"); shift
CONSOLE=$(stat -f %Su /dev/console)
[ "$CONSOLE" != root ] || { echo "nobody is logged in at the console"; exit 1; }
OUT=$(mktemp -t arcxe-webkit)
START=$(date "+%Y-%m-%d %H:%M:%S")
sudo -n launchctl asuser "$(id -u "$CONSOLE")" sudo -n -u "$CONSOLE" "$PROG" "$@" > "$OUT" 2>&1
RC=$?
cat "$OUT"; rm -f "$OUT"
echo "== exit $RC"
/bin/sleep 2
echo "== WebKit's GPU processes since $START: the driver's lines and the sandbox's (count, line)"
sudo -n /usr/bin/log show --start "$START" --style compact \
    --predicate 'process == "com.apple.WebKit.GPU" OR (sender == "Sandbox" AND eventMessage CONTAINS "com.apple.WebKit.GPU") OR (eventMessage CONTAINS "Sandbox:" AND eventMessage CONTAINS "com.apple.WebKit.GPU")' 2>/dev/null |
    grep -E "ArcXe|Sandbox|deny|allow|Metal|GPUBundles|IOAccel" | grep -v "MetaData" |
    sed -E 's/^[0-9-]+ [0-9:.]+ +[A-Za-z]+ +//; s/\[[0-9]+:[0-9a-f]+\]//; s/com\.apple\.WebKit\.GPU\([0-9]+\)/com.apple.WebKit.GPU(pid)/' |
    sort | uniq -c | sort -rn | head -60
echo "== crash reports of WebKit's GPU process since $START"
find "/Users/$CONSOLE/Library/Logs/DiagnosticReports" /Library/Logs/DiagnosticReports -name "com.apple.WebKit.GPU*" -newermt "$START" 2>/dev/null
exit $RC
