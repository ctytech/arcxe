#!/bin/bash
# run_lifecycle.sh <arcxe-rehearse> [scenario ...]   on the test PC, as an ordinary user (sudo for the bring-ups and sysctls)
#
# The boot session's lifecycle (kexts/ArcXe/arcxe_boot.h) on the card, without WindowServer: a rehearsal of the
# session (config boot-rehearsal=1 with metal=1 pipe=1, after a bring-up by hand) is bound to the test program
# arcxe-rehearse (tools/arcxe-rehearse.c), which plays WindowServer's part: the grant, reconnects, the pipe's
# client, an empty-plane transaction (no pixel is copied anywhere). Every check counts the real objects in the
# registry (ArcXeAccelerator, ArcXeGraphicsDeviceControl), not only the driver's own properties.
#
# Scenarios (default: all, in this order):
#   early     the session's AGDC object from the boot console's mode, the plane checked, the framebuffer mapped
#   reconnect the grant, a second grant refused, reconnects and the pipe's client: nothing is withdrawn
#   others    another process (the same user, nobody) admitted to nothing
#   kill      the holder killed (SIGKILL): the session over, both objects gone, the next one admitted to nothing
#   metal0    debug.arcxe_metal=0 with the holder's calls in flight: returns, both objects gone, holder still alive
#   agdc0     debug.arcxe_agdc=0 with the pipe open: the AGDC object goes, the accelerator stays, the pipe answers
#   close     the holder closes its connections and lives: nothing is withdrawn; then it exits: nothing either
#   exit      the holder exits without closing anything: the session over, both objects gone
#   term      the holder ends by SIGTERM in a long pipe wait: the session over, both objects gone
#   bringup   a bring-up asked for while the holder has the device open (0.15.2): refused, and nothing of the session
#             is withdrawn by the asking; until 0.15.1 the pipe and the accelerator went before the refusal came
# At the end the config is put back to level=2 auto=0.
set -u
R=${1:?arcxe-rehearse}
shift
SCEN=("$@")
[ ${#SCEN[@]} -eq 0 ] && SCEN=(early reconnect others kill metal0 agdc0 close exit term bringup)
CFG_REH="level=8 auto=0 metal=1 pipe=1 boot-rehearsal=1"
pass=0
fail=0
WS0=$(pgrep -x WindowServer)
REPORTS0=$(ls /Library/Logs/DiagnosticReports | grep -v -E 'arcxe-rehearse' | wc -l | tr -d ' ')

ok() { pass=$((pass + 1)); echo "  ok    $*"; }
bad() { fail=$((fail + 1)); echo "  FAIL  $*"; }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }
count() { ioreg -r -c "$1" -d 1 -w0 | grep -c "<class $1,"; }
prop() { ioreg -r -c ArcXe -d 1 -w0 | grep "\"$1\" = " | head -1 | sed 's/^[^=]*= //'; }
sess() { prop ArcXeBootSession | tr ',' '\n' | grep "\"$1\"=" | sed 's/^.*=//; s/}//'; }
eq() { [ "$1" = "$2" ]; }

bringup() {
    printf '%s\n' $1 | sudo tee /Library/ArcXe/config >/dev/null
    local n0
    n0=$(grep -c '== end\|== off' /Library/ArcXe/trace.log)
    sudo sysctl debug.arcxe_run=1 >/dev/null
    for _ in $(seq 1 600); do
        [ "$(grep -c '== end\|== off' /Library/ArcXe/trace.log)" != "$n0" ] && break
        perl -e 'select(undef,undef,undef,0.25)'
    done
    # (the rehearsal's session is made right after the end line: give it a moment)
    for _ in $(seq 1 40); do
        [ "$(prop ArcXePipeState)" != '"expected"' ] && break
        perl -e 'select(undef,undef,undef,0.1)'
    done
    grep '== end\|== off' /Library/ArcXe/trace.log | tail -1 | sed 's/^\[ *[0-9]* ms\] //'
}

# wait until a condition holds, at most n tenths of a second
until_ok() { local n=$1; shift; for _ in $(seq 1 "$n"); do "$@" && return 0; perl -e 'select(undef,undef,undef,0.1)'; done; "$@"; }
gone() { [ "$(count ArcXeAccelerator)" = 0 ] && [ "$(count ArcXeGraphicsDeviceControl)" = 0 ]; }
both() { [ "$(count ArcXeAccelerator)" = 1 ] && [ "$(count ArcXeGraphicsDeviceControl)" = 1 ]; }

rehearsal() {
    echo "  bring-up: $(bringup "$CFG_REH")"
    check "rehearsal: one accelerator and one AGDC object" both
    check "rehearsal: the pipe is ready" eq "$(prop ArcXePipeState)" '"ready"'
    check "rehearsal: the session is active and not bound" eq "$(sess Active)$(sess Rehearsal)$(sess Bound)$(sess Over)" "YesYesNoNo"
}

# start the holder in the background with its steps; its output goes to $OUT.<n>
holder() {
    local n=$1; shift
    (exec "$R" "$@" > "/tmp/rehearse.$n" 2>&1) &
    HPID=$!
    until_ok 50 grep -q 'hold:\|done:\|exit:' "/tmp/rehearse.$n"
}
hline() { grep "^$2" "/tmp/rehearse.$1" | head -1; }

for s in "${SCEN[@]}"; do
    echo "== $s"
    case $s in
    early)
        rehearsal
        # (three lines where the console is another display adapter's, ArcXeFB with arcxefb=2: "made before the
        # bring-up", "the console is on another display adapter", "pipe ready"; two where it is the card's plane)
        sudo dmesg | grep 'ArcXe: boot display pipe' | tail -3 | sed -n '/made before the bring-up/,$p' > /tmp/rehearse.early
        check "the AGDC object was made from the console's mode, and the plane (or the console's place) agreed: $(tr '\n' ' ' < /tmp/rehearse.early)" \
            bash -c "grep -q 'made before the bring-up' /tmp/rehearse.early && grep -q 'pipe ready' /tmp/rehearse.early"
        w=$(prop ArcXePipe | tr ',' '\n' | grep '"ModeWidth"' | sed 's/^.*=//')
        h=$(prop ArcXePipe | tr ',' '\n' | grep '"ModeHeight"' | sed 's/^.*=//')
        # the console's mode, as the kernel said it when it made the object (2560x1440 on the PC, 2560x1600 in the VM)
        cm=$(sed -n "s/^.*for the console's \([0-9]*x[0-9]*\) .*$/\1/p" /tmp/rehearse.early | head -1)
        check "the object answers the console's mode (${w}x${h}, the console's ${cm:-unknown})" eq "${w}x${h}" "${cm:-none}"
        out=$("$R" agdc 2>&1)
        check "the AGDC client: refused by Apple's entitlement check ($(echo "$out" | head -1))" \
            bash -c "echo '$out' | grep -q 'open type 2 0xe00002e2'"
        check "an AGDC client refused binds nothing" eq "$(sess Bound)" "No"
        sudo sysctl debug.arcxe_metal=0 >/dev/null
        check "withdrawn: both objects gone" until_ok 30 gone
        ;;
    reconnect)
        rehearsal
        holder 1 grant again device device pipe txn hold 0
        check "the grant (pid $HPID)" bash -c "grep -q 'grant: call 0, answer 0' /tmp/rehearse.1"
        check "the grant once only: asked again on the same connection" bash -c "grep -q 'again: call 0, answer 2' /tmp/rehearse.1"
        check "two reconnects" eq "$(grep -c 'device: open 0, close 0' /tmp/rehearse.1)" 2
        check "the pipe's client" bash -c "grep -q 'pipe: notify 0' /tmp/rehearse.1"
        check "an empty-plane transaction answered: $(hline 1 txn)" bash -c "grep -q 'message received: 11 words, token 0x5eed.*type 1' /tmp/rehearse.1"
        st="$(sess Bound) $(sess Over) $(sess Pid)"
        check "after reconnects: both objects still there" both
        check "... the session bound to it and not over (bound, over, pid: $st)" eq "$st" "Yes No $HPID"
        H1=$HPID
        ;;
    others)
        out=$("$R" grant 2>&1 | head -2 | tr '\n' ' ')
        check "another process of the same name (the same user): refused the device or the grant ($out)" \
            bash -c "echo '$out' | grep -q 'grant: open 0xe00002e2\|answer 1 '"
        out=$(sudo "$R" grant 2>&1 | head -2 | tr '\n' ' ')
        check "... and as root (an administrator's device, no grant) ($out)" bash -c "echo '$out' | grep -q 'answer 1 '"
        out=$("$R" pipe 2>&1)
        check "... and no pipe client ($(echo "$out" | head -1))" bash -c "echo '$out' | grep -q 'pipe: open 0xe00002c7'"
        out=$(sudo -u nobody "$R" grant 2>&1)
        check "a process of nobody's: not even the device ($(echo "$out" | head -1))" bash -c "! echo '$out' | grep -q 'grant: open 0$'"
        check "still bound to the first, both objects there" both
        ;;
    kill)
        [ -n "${H1:-}" ] || { rehearsal; holder 1 grant pipe txn hold 0; H1=$HPID; }
        kill -9 "$H1"
        t0=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000')
        check "SIGKILL: both objects gone" until_ok 50 gone
        t1=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000')
        echo "        (withdrawn within $((t1 - t0)) ms of the kill)"
        check "the session is over by the holder's exit" eq "$(sess Over)$(sess HolderExits)" "Yes1"
        check "the trace says so (written by the worker)" bash -c "tail -20 /Library/ArcXe/trace.log | grep -q 'the session.s WindowServer has gone'"
        out=$("$R" grant 2>&1)
        check "the next one finds no accelerator ($(echo "$out" | head -1))" bash -c "! echo '$out' | grep -q 'grant: open 0$'"
        check "debug.arcxe_metal reads 0" eq "$(sysctl -n debug.arcxe_metal)" 0
        H1=
        ;;
    metal0)
        rehearsal
        holder 2 grant pipe txn hold 1 spin 6 hold 0
        perl -e 'select(undef,undef,undef,1.5)'
        t0=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000')
        sudo sysctl debug.arcxe_metal=0 >/dev/null
        t1=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000')
        check "debug.arcxe_metal=0 with calls in flight returned ($((t1 - t0)) ms)" [ $((t1 - t0)) -lt 5000 ]
        check "both objects gone when it returned" gone
        check "the session ended by the withdrawal, not by an exit" eq "$(sess Over)$(sess Ends)$(sess HolderExits)" "Yes10"
        check "the holder lives" kill -0 "$HPID"
        until_ok 80 grep -q '^spin:' /tmp/rehearse.2
        check "its calls failed from the withdrawal on: $(hline 2 spin)" bash -c "grep -q 'spin: .* [1-9][0-9]* failed' /tmp/rehearse.2"
        kill "$HPID"; wait "$HPID" 2>/dev/null
        check "its end changes nothing (still gone, still one end)" eq "$(count ArcXeAccelerator)$(sess Ends)" "01"
        ;;
    agdc0)
        rehearsal
        holder 3 grant pipe txn hold 5 txn hold 0
        sudo sysctl debug.arcxe_agdc=0 >/dev/null
        check "debug.arcxe_agdc=0: the AGDC object gone, the accelerator stays" \
            bash -c "[ \"\$(ioreg -r -c ArcXeGraphicsDeviceControl -d 1 -w0 | grep -c '<class ArcXeGraphicsDeviceControl,')\" = 0 ] && [ \"\$(ioreg -r -c ArcXeAccelerator -d 1 -w0 | grep -c '<class ArcXeAccelerator,')\" = 1 ]"
        check "the pipe is withdrawn and the framebuffer unmapped" eq "$(prop ArcXePipeState)$(sess FramebufferMapped)" '"withdrawn"No'
        until_ok 80 bash -c "[ \$(grep -c '^txn:' /tmp/rehearse.3) = 2 ]"
        check "the pipe's client is still answered after: $(grep '^txn:' /tmp/rehearse.3 | tail -1)" \
            bash -c "grep '^txn:' /tmp/rehearse.3 | tail -1 | grep -q 'message received'"
        kill -9 "$HPID"; wait "$HPID" 2>/dev/null
        check "the holder's death then takes the accelerator" until_ok 50 gone
        ;;
    close)
        rehearsal
        holder 4 grant pipe txn close hold 3 exit
        check "closed while alive: nothing withdrawn" both
        check "... and the session is not over" eq "$(sess Over)" "No"
        wait "$HPID" 2>/dev/null
        check "after its exit (connections closed before): still nothing withdrawn" both
        out=$(sudo "$R" grant 2>&1 | head -2 | tr '\n' ' ')
        check "the session stays its: another (root) gets no grant ($out)" bash -c "echo '$out' | grep -q 'answer 1 '"
        sudo sysctl debug.arcxe_metal=0 >/dev/null
        check "taken away by hand" gone
        ;;
    exit)
        rehearsal
        holder 5 grant pipe txn exit
        wait "$HPID" 2>/dev/null
        check "exit without closing: both objects gone" until_ok 50 gone
        check "... by the holder's exit" eq "$(sess Over)$(sess HolderExits)" "Yes1"
        ;;
    term)
        rehearsal
        holder 6 grant pipe txn waitloop 30
        perl -e 'select(undef,undef,undef,1.0)'
        kill -TERM "$HPID"
        check "SIGTERM in a long pipe wait: both objects gone" until_ok 50 gone
        check "... by the holder's exit" eq "$(sess Over)$(sess HolderExits)" "Yes1"
        ;;
    bringup)
        rehearsal
        holder 7 grant pipe txn hold 0
        check "the holder has the grant and the pipe" bash -c "grep -q 'grant: call 0, answer 0' /tmp/rehearse.7 && grep -q 'pipe: notify 0' /tmp/rehearse.7"
        r0=$(prop ArcXeBringUpRefused); r0=${r0:-0}
        end=$(bringup "$CFG_REH")
        check "a bring-up asked for meanwhile is refused, and says that nothing was withdrawn ($end)" \
            bash -c "echo '$end' | grep -q 'have the device open' && echo '$end' | grep -q 'nothing was withdrawn'"
        check "... counted (ArcXeBringUpRefused $r0 -> $(prop ArcXeBringUpRefused))" eq "$(prop ArcXeBringUpRefused)" "$((r0 + 1))"
        check "... both objects still there" both
        check "... the pipe still ready, the device still serving" eq "$(prop ArcXePipeState) $(prop ArcXeServing)" '"ready" Yes'
        st="$(sess Bound) $(sess Over) $(sess Pid) $(sess FramebufferMapped)"
        check "... the session still the holder's, not over, the framebuffer mapped ($st)" eq "$st" "Yes No $HPID Yes"
        kill -9 "$HPID"
        check "the holder's end then withdraws everything" until_ok 50 gone
        check "... and a bring-up is taken again: $(bringup "level=8 auto=0")" eq "$(prop ArcXeServing)" "Yes"
        ;;
    *) echo "unknown scenario $s"; fail=$((fail + 1)) ;;
    esac
done

[ -n "${H1:-}" ] && kill -9 "$H1" 2>/dev/null
sudo sysctl debug.arcxe_metal=0 >/dev/null 2>&1
printf 'level=2\nauto=0\n' | sudo tee /Library/ArcXe/config >/dev/null
echo "== after"
check "nothing left: no accelerator, no AGDC object" gone
check "WindowServer is the same process ($WS0)" eq "$(pgrep -x WindowServer)" "$WS0"
check "no new crash, hang or panic report" eq "$(ls /Library/Logs/DiagnosticReports | grep -v -E 'arcxe-rehearse' | wc -l | tr -d ' ')" "$REPORTS0"
check "the kernel answers (sysctl)" bash -c "sysctl -n debug.arcxe_metal >/dev/null"
echo "config: $(tr '\n' ' ' < /Library/ArcXe/config)"
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
