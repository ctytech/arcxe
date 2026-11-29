#!/bin/bash
# Starts Google Chrome on the machine with the card, over SSH, in the session of the user who is logged in there,
# with a profile of its own (the user's own Chrome and its profile are not touched) and the DevTools protocol on a
# port that an SSH tunnel brings to this Mac. For the checks of tests/browser/ (docs/DEVELOPMENT.md, "A browser").
#
# Usage: tests/browser/chrome.sh <user@host> [user|root|root-nosandbox] [seconds] [NAME=value ...] [-- chrome arguments]
#   user             as the logged-in user, sandboxed: what a person's own Chrome is (default). The driver gives its
#                    GPU process a device if /Library/GPUBundles/ArcXeMTLDriver.allow names it and the kext's config
#                    has client-any-user=1
#   root             as root, sandboxed: the kext admits root without client-any-user
#   root-nosandbox   as root with --no-sandbox: the driver's switches that write files work (ARCXE_METAL_DUMP=<dir>)
#   seconds          how long to wait before the browser's log is shown (default 12)
#   NAME=value       into the browser's environment: ARCXE_METAL=1, ARCXE_METAL_VK_ERRORS=1, ARCXE_METAL_LENIENT=0, ...
# Needs passwordless sudo on that machine (launchctl asuser, to be in the logged-in user's session).
# The browser's log is /tmp/arcxe-chrome.log there; the driver's lines are also in the system log
# (log show --last 5m --predicate 'eventMessage CONTAINS "ArcXeMTL"').
# Then, on this Mac:  ssh -f -N -L 9333:127.0.0.1:9333 <user@host>;  node tests/browser/cdp.mjs gpu
set -u
HOST=${1:?usage: tests/browser/chrome.sh <user@host> [user|root|root-nosandbox] [seconds] [NAME=value ...] [-- chrome arguments]}
WHO=${2:-user}; SECS=${3:-12}
[ $# -ge 3 ] && shift 3 || shift $#
ENVS=""; while [ $# -gt 0 ] && [ "$1" != "--" ]; do ENVS="$ENVS $1"; shift; done
[ "${1:-}" = "--" ] && shift
ARGS="$*"
case "$WHO" in
    user) AS='sudo -u "$CONSOLE" env'; EXTRA="" ;;
    root) AS='sudo env'; EXTRA="" ;;
    root-nosandbox) AS='sudo env'; EXTRA="--no-sandbox" ;;
    *) echo "user, root or root-nosandbox" >&2; exit 2 ;;
esac
# (the old one is ended and given time to go: a browser started while the port is still held listens on [::1] only)
ssh -o BatchMode=yes "$HOST" /bin/bash -s <<REMOTE
CONSOLE=\$(stat -f %Su /dev/console)
[ "\$CONSOLE" != root ] || { echo "nobody is logged in at the console"; exit 1; }
sudo pkill -f user-data-dir=/tmp/arcxe-chrome-test; sleep 4
sudo rm -rf /tmp/arcxe-chrome-test
nohup sudo launchctl asuser \$(id -u "\$CONSOLE") $AS $ENVS "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" $EXTRA \
    --user-data-dir=/tmp/arcxe-chrome-test --no-first-run --no-default-browser-check --remote-debugging-port=9333 \
    --enable-logging=stderr --v=0 $ARGS about:blank > /tmp/arcxe-chrome.log 2>&1 &
sleep $SECS
grep -E 'DevTools listening|ArcXeMTL|GPU process|EGL|bind\(\)' /tmp/arcxe-chrome.log | cut -c1-400 | awk '!seen[\$0]++' | head -40
REMOTE
