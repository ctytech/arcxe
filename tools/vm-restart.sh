#!/bin/bash
# Restarts the macOS test VM (docs/TEST-VM.md) from the development Mac: shuts macOS down inside the guest, waits
# for the VM to stop, starts it, and waits until SSH answers again.
#
# Why not `shutdown -r`, and why this looks at the serial log: macOS on this VM sometimes panics at the very end of
# its shutdown path, restart or power-off alike, after every volume is unmounted ("NMIPI for unresponsive processor:
# TLB flush timeout" right after "PMRD: PowerOff total" / "Restart total"; seen in 2 of 5 stops on 2026-11-28), and
# with the owner's debug boot arguments it then waits for a debugger for good. The VM is powered off from the host
# (`qm stop`, a power cut) only when the guest's own serial log shows that it had finished unmounting
# ("vfs_unmountall(system) end") and it still has not stopped. If it has not got that far, nothing is forced: the
# script says so and leaves the decision to whoever runs it.
#
# Usage: tools/vm-restart.sh [stop|start|restart]        (default: restart)
#   VM_HOST (root@<pve-host>), VM_GUEST (user@<macos-guest>) and VM_ID (101) come from the environment, or from
#   tools/vm.local beside this script (three shell assignments; it is not in the repository).
set -u
[ -f "$(dirname "$0")/vm.local" ] && . "$(dirname "$0")/vm.local"
HOST=${VM_HOST:?set VM_HOST (root@<pve-host>) or write tools/vm.local}; GUEST=${VM_GUEST:?set VM_GUEST (user@<macos-guest>)}; ID=${VM_ID:-101}
LOG=/var/log/qemu-server/macos$ID-serial.log
SSH="ssh -o BatchMode=yes -o ConnectTimeout=6"
what=${1:-restart}
say() { echo "vm-restart: $*"; }
state() { $SSH "$HOST" "qm status $ID" 2>/dev/null | awk '{print $2}'; }

stop_vm() {
    [ "$(state)" = stopped ] && { say "VM $ID is already stopped"; return 0; }
    local lines; lines=$($SSH "$HOST" "wc -l < $LOG") || { say "the host does not answer"; return 1; }
    say "shutting macOS down in the guest"
    $SSH "$GUEST" 'sudo -n shutdown -h now' > /dev/null 2>&1
    for _ in $(seq 1 36); do                    # 3 minutes: a clean power-off has taken 40 to 70 s
        [ "$(state)" = stopped ] && { say "stopped by itself"; return 0; }
        sleep 5
        # (only what this shutdown wrote)
        if $SSH "$HOST" "tail -n +$((lines + 1)) $LOG | grep -a -q 'TLB flush timeout\|^Panic(CPU\|panic(cpu'"; then
            if $SSH "$HOST" "tail -n +$((lines + 1)) $LOG | grep -a -q 'vfs_unmountall(system) end'"; then
                say "the guest panicked at the end of its shutdown, after unmounting everything: powering the VM off"
                $SSH "$HOST" "qm stop $ID" > /dev/null 2>&1
                sleep 2
                [ "$(state)" = stopped ] && return 0
                say "qm stop did not stop it"; return 1
            fi
            say "the guest panicked BEFORE its volumes were unmounted; not forcing anything. Serial log: $HOST:$LOG"
            return 1
        fi
    done
    say "the guest has not stopped after 3 minutes and its serial log shows no panic; not forcing anything"
    return 1
}

start_vm() {
    [ "$(state)" = running ] && { say "VM $ID is already running"; return 0; }
    $SSH "$HOST" "qm start $ID" 2>&1 | sed 's/^/vm-restart:   /'
    [ "$(state)" = running ] || { say "the VM did not start"; return 1; }
    for _ in $(seq 1 40); do                    # SSH has answered 20 to 60 s after a start
        if up=$($SSH "$GUEST" 'uptime' 2>/dev/null); then say "the guest answers:$up"; return 0; fi
        sleep 5
    done
    say "the VM runs but the guest does not answer SSH after 200 s (serial log: $HOST:$LOG)"
    return 1
}

case $what in
    stop)    stop_vm ;;
    start)   start_vm ;;
    restart) stop_vm && start_vm ;;
    *) echo "usage: $0 [stop|start|restart]" >&2; exit 2 ;;
esac
