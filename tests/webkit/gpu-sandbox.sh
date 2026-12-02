#!/bin/bash
# The Metal test program inside WebKit's own GPU-process sandbox, on the machine with the card, as the logged-in
# user. Needs no checkout there: copy this script and tools' arcxe-metal (build/build_metal_tests.sh) to one folder.
#
#   gpu-sandbox.sh [--filter] [--report-calls] <arcxe-metal> [arcxe-metal's arguments]
#
# The profile is the one the system's WebKit applies to com.apple.WebKit.GPU (the OS cryptex's copy, the one
# Safari uses; the base system's if there is none), taken as it is, with the parameters WebKit gives it. The
# program applies it to itself after it has started and before the first part runs (arcxe-metal --sandbox), as
# the GPU process does: sandbox-exec cannot stand in, because the profile's system-call filter would stop dyld.
#
# Added to the profile for the test program only, and printed before the run:
#   - write and write_nocancel, for the program's own output (the GPU process may not call either);
# nothing else. Whatever else is refused is refused to the driver too, and is in the log lines printed after the run
# (the sandbox reports every refusal; its "allow(1)" lines are what a rule with a report let through).
#
# --report-calls: the profile's lists of system calls and Mach traps let everything through and report what is not
# on them ("allow(1) syscall-unix <number>"), instead of refusing it. A refused call that a library cannot do
# without can leave the process waiting forever (CoreFoundation's own preferences connection did, macOS 26.7), and
# then nothing after it is seen; this shows every call at once.
#
# --filter: ENABLE_SANDBOX_MESSAGE_FILTER=YES, as WebKit sets it. A message filter needs the entitlement
# com.apple.private.security.message-filter (WebKit's GPU process has it); the program is then a copy signed ad hoc
# with it, which macOS accepts only where AMFI does not check entitlements (the machine's boot arguments). Without
# --filter the parameter is NO: the profile's list of Mach traps and its reports of the accelerator's method numbers
# are then not in force, everything else is.
set -u
FILTER=NO REPORT=no
while [ $# -gt 0 ]; do
    case "$1" in
    --filter) FILTER=YES; shift ;;
    --report-calls) REPORT=yes; shift ;;
    *) break ;;
    esac
done
[ $# -ge 1 ] || { sed -n '2,22p' "$0"; exit 2; }
PROG=$(cd "$(dirname "$1")" && pwd)/$(basename "$1"); shift
WORK=$(cd "$(dirname "$0")" && pwd)
WEBKIT=/System/Volumes/Preboot/Cryptexes/OS/System/Library/Frameworks/WebKit.framework
[ -d "$WEBKIT" ] || WEBKIT=/System/Library/Frameworks/WebKit.framework
SRC=$WEBKIT/Versions/A/Resources/com.apple.WebKit.GPUProcess.sb
[ -r "$SRC" ] || { echo "no profile at $SRC"; exit 1; }
PROFILE=$WORK/gpu-sandbox.sb
ADDED='(allow syscall-unix (syscall-number SYS_write SYS_write_nocancel))'
{
    if [ $REPORT = yes ]; then
        sed -e 's/^    (deny syscall-unix)$/    (allow (with report) syscall-unix)/' \
            -e 's/^    (deny syscall-mach)$/    (allow (with report) syscall-mach)/' "$SRC"
    else
        cat "$SRC"
    fi
    echo ";; --- added for the test program's own output (gpu-sandbox.sh) ---"
    echo "$ADDED"
} > "$PROFILE"
if [ $REPORT = yes ] && ! grep -q "(allow (with report) syscall-unix)" "$PROFILE"; then
    echo "--report-calls: the profile has no line '    (deny syscall-unix)' to change"; exit 1
fi
if [ $FILTER = YES ]; then
    ENT=$WORK/gpu-sandbox-entitlements.plist
    cat > "$ENT" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>com.apple.private.security.message-filter</key><true/></dict></plist>
EOF
    cp "$PROG" "$WORK/arcxe-metal-filter" && codesign -f -s - --entitlements "$ENT" "$WORK/arcxe-metal-filter" 2>/dev/null ||
        { echo "could not sign a copy with the message-filter entitlement"; exit 1; }
    PROG=$WORK/arcxe-metal-filter
fi
# (WebKit passes real paths: /private/var/folders/..., not /var/folders/..., which the profile would not match)
CACHE=$(cd "$(getconf DARWIN_USER_CACHE_DIR)" && pwd -P); TEMP=$(cd "$(getconf DARWIN_USER_TEMP_DIR)" && pwd -P)
echo "profile: $SRC"
echo "added:   $ADDED"
echo "message filter: $FILTER"
[ $REPORT = yes ] && echo "system calls and Mach traps off the profile's lists: let through and reported"
START=$(date "+%Y-%m-%d %H:%M:%S")
"$PROG" --sandbox "$PROFILE" \
    --sandbox-param HOME_DIR="$HOME" \
    --sandbox-param HOME_LIBRARY_PREFERENCES_DIR="$HOME/Library/Preferences" \
    --sandbox-param WEBKIT2_FRAMEWORK_DIR="$WEBKIT" \
    --sandbox-param DARWIN_USER_CACHE_DIR="$CACHE" \
    --sandbox-param DARWIN_USER_TEMP_DIR="$TEMP" \
    --sandbox-param ENABLE_SANDBOX_MESSAGE_FILTER=$FILTER \
    --sandbox-param CPU="$(uname -m)" \
    "$@" &
PID=$!
wait $PID
RC=$?
echo "== exit $RC (pid $PID)"
/bin/sleep 2
echo "== the sandbox's and the driver's lines about pid $PID since $START (count, line)"
LOGCMD=(/usr/bin/log show --start "$START" --style compact --info --debug
        --predicate "processID == $PID OR eventMessage CONTAINS \"($PID)\"")
sudo -n true 2>/dev/null && LOGCMD=(sudo -n "${LOGCMD[@]}")
"${LOGCMD[@]}" 2>/dev/null | grep -E "Sandbox|sandbox|ArcXe|deny|allow\(" | grep -v "^Timestamp" |
    sed -E 's/^[0-9-]+ [0-9:.]+ +[A-Za-z]+ +//; s/\[[0-9]+:[0-9a-f]+\]//' | sort | uniq -c | sort -rn | head -100
exit $RC
