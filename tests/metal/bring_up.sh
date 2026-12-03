# shellcheck shell=bash
# bring_up <config line...>: writes the lines into /Library/ArcXe/config, has the driver bring the card up again
# with them (sysctl debug.arcxe_run=1), waits up to 600 x 0.25 s for a new '== end' or '== off' line in
# /Library/ArcXe/trace.log, and prints the newest such line of the log without its time. Needs passwordless sudo.
# Sourced by eight tests/metal scripts: publish_desktop.sh, run_broad.sh, run_compositor.sh, run_metal.sh,
# run_parts.sh, run_pipe.sh, run_server.sh and run_window.sh. tests/metal/run_lifecycle.sh has a bringup() of its
# own, which also waits for the rehearsal's session after the end line.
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
