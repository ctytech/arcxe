#!/bin/bash
# run_subset.sh: on the machine with the card, run groups of the conformance subset one after another.
#
# usage: tests/cts/run_subset.sh <pack dir> <results dir> [group ...]      (default: every group of the subset)
#
#   <pack dir>     what build/build_deqp.sh pack made, copied here: deqp-vk, vulkan/, lists/, cts/,
#                  libarcxe_vk_shim.dylib, and beside the shim the driver, libvulkan_intel.dylib
#   <results dir>  receives lists/<group>.txt, <group>/ (what run_cts.py writes) and run.log
#
# Before each group the driver is brought up again (CTS_CONFIG, default "level=8 auto=0 client-any-user=1"), so
# a group starts from a device nothing has used, and the driver's limit on log lines per bring-up starts anew.
# When the script ends, the settings that were in /Library/ArcXe/config before are put back (the file is removed
# again if there was none) and the driver is brought up with them once more.
# After each group the old test client runs: its first line says how much memory the driver has in use, and its
# checks say whether the device still serves. deqp-vk runs as the user who calls this script; nothing here runs
# it as root.
#
# Environment: CTS_CONFIG, CTS_JOBS (processes at once, default 1), CTS_CHUNK (cases per process, default 500),
# CTS_CASE_TIMEOUT (seconds, default 120), CTS_CLIENT (the old test client, default out/arcxe-client-0.8.1),
# CTS_RESUME=1 (go on with a group that has results already), CTS_NO_BRINGUP=1, CTS_DRIVER (another build of
# libvulkan_intel.dylib than the one beside the shim, for example the one with assertions), and CTS_ENV:
# variables for deqp-vk and the driver, "NAME=value NAME=value" (for example ANV_QUEUE_OVERRIDE=gc=2, with which
# ANV offers two queues on the render engine, so that the tests that want a pair of queues have one).
set -u
PACK=${1:?pack dir}; RES=${2:?results dir}; shift 2
PACK=$(cd "$PACK" && pwd); mkdir -p "$RES"; RES=$(cd "$RES" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
CONFIG=${CTS_CONFIG:-level=8 auto=0 client-any-user=1}
CLIENT=${CTS_CLIENT:-$HOME/arcxe/out/arcxe-client-0.8.1}
TRACE=/Library/ArcXe/trace.log

# the case lists are made where the suite's lists are (build/build_deqp.sh pack) and kept with the results
[ -d "$PACK/lists" ] || { echo "no case lists in $PACK/lists"; exit 2; }
mkdir -p "$RES/lists"; cp "$PACK"/lists/*.txt "$RES/lists/"; cp "$PACK/lists.log" "$RES/lists.log"
[ $# -gt 0 ] || set -- $(awk '!/^#/ && NF == 4 && !s[$1]++ { print $1 }' "$PACK/cts/subset.txt")

say() { echo "$*" | tee -a "$RES/run.log"; }
ENVARGS=()
for kv in ${CTS_ENV:-}; do ENVARGS+=(--env "$kv"); done
DRIVER=$PACK/libvulkan_intel.dylib
if [ -n "${CTS_DRIVER:-}" ]; then DRIVER=$(cd "$(dirname "$CTS_DRIVER")" && pwd)/$(basename "$CTS_DRIVER"); ENVARGS+=(--env "ARCXE_VK_DRIVER=$DRIVER"); fi

bring_up() {       # $1: the settings, separated by spaces or newlines
    echo "$1" | tr ' ' '\n' | grep . | sudo tee /Library/ArcXe/config > /dev/null
    local n0 n i l
    n0=$(grep -c '== end\|== off' $TRACE)
    sudo sysctl debug.arcxe_run=1 > /dev/null 2>&1
    for i in $(seq 1 600); do
        n=$(grep -c '== end\|== off' $TRACE)
        [ "$n" != "$n0" ] && break
        perl -e 'select(undef,undef,undef,0.25)'
    done
    l=$(grep -n '== begin' $TRACE | tail -1 | cut -d: -f1)
    tail -n +"$l" $TRACE | grep '== end\|== off' | tail -1 | sed 's/^\[ *[0-9]* ms\] //'
}

client() {      # how much the driver has in use, and whether the old client's checks pass
    sudo "$CLIENT" 2>&1 | grep -E 'in use at open|checks' | sed 's/^ *//' | tr '\n' ';'
}

# The settings are left as they were found: when this script ends, however it ends, /Library/ArcXe/config holds the
# same settings again, or is removed again if there was none, and the driver is brought up once more with those
# settings (with none, every setting is at its default). With CTS_NO_BRINGUP=1 the script does not touch the file.
HAD_CONFIG=; OLD_CONFIG=
if [ -z "${CTS_NO_BRINGUP:-}" ] && [ -e /Library/ArcXe/config ]; then
    HAD_CONFIG=1
    OLD_CONFIG=$(sudo cat /Library/ArcXe/config) || { say "cannot read /Library/ArcXe/config"; exit 2; }
fi
restore() {
    [ -z "${CTS_NO_BRINGUP:-}" ] || return
    if [ -n "$HAD_CONFIG" ]; then
        say "   settings put back ($(echo $OLD_CONFIG)): $(bring_up "$OLD_CONFIG")"
    else
        local end
        end=$(bring_up "")
        if sudo rm -f /Library/ArcXe/config; then
            say "   no settings before: brought up with the defaults, settings file removed: $end"
        else
            say "   no settings before: brought up with the defaults ($end), but /Library/ArcXe/config was not removed"
        fi
    fi
}
trap restore EXIT

say "== $(date '+%Y-%m-%d %H:%M:%S') run_subset: $* | config: $CONFIG | $(cat "$PACK/BUILD.txt" 2>/dev/null)"
say "   driver: $(shasum -a 256 "$DRIVER" | cut -c1-16)  jobs: ${CTS_JOBS:-1}  env: ${CTS_ENV:-none}  kext: $(kmutil showloaded --list-only 2>/dev/null | grep -i arcxe | awk '{print $6, $7, $8}')"
for g in "$@"; do
    [ -f "$RES/lists/$g.txt" ] || { say "no group $g in the subset"; continue; }
    if [ -z "${CTS_NO_BRINGUP:-}" ]; then
        end=$(bring_up "$CONFIG")
        case $end in *serving*) ;; *) say "$g: the bring-up did not end serving ($end); stopping"; exit 3 ;; esac
    fi
    before=$(client)
    t0=$(date +%s)
    python3 "$HERE/run_cts.py" --deqp "$PACK/deqp-vk" --lib "$PACK/libarcxe_vk_shim.dylib" --archive "$PACK" \
        --cases "$RES/lists/$g.txt" --out "$RES/$g" --chunk "${CTS_CHUNK:-500}" --jobs "${CTS_JOBS:-1}" \
        --case-timeout "${CTS_CASE_TIMEOUT:-120}" ${CTS_RESUME:+--resume} ${ENVARGS[@]+"${ENVARGS[@]}"} \
        --event-cmd "sudo dmesg | grep 'ArcXe:' | tail -n 8 | cut -c1-600" > "$RES/$g.log" 2>&1
    rc=$?
    after=$(client)
    say "$(printf '%-12s %5d s  rc %d  %s' "$g" $(( $(date +%s) - t0 )) $rc "$(tail -1 "$RES/$g.log")")"
    say "             driver before: $before"
    say "             driver after:  $after"
    pgrep -x deqp-vk > /dev/null && say "             a deqp-vk process is still running: $(pgrep -x deqp-vk | tr '\n' ' ')"
done
say "== $(date '+%Y-%m-%d %H:%M:%S') done"
