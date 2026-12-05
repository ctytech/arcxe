#!/bin/bash
# Prints what the ArcXe driver found and did on this boot, for a bug report or the next bring-up step.
# Everything comes from the I/O registry, where the kext publishes its state and its complete log, so nothing here
# needs root, a user client, or the system log (which drops and redacts kernel lines).
# Usage: tools/arcxe-report.sh [file]     writes the report to the file as well
set -u
OUT=${1:-}
# What stands between this boot and a desktop composited on the card, one line per thing, each with what to do.
# (README.md, "Install": the accelerated desktop needs desktop=1, ArcXeFB on the screen, the Metal bundle readable and
# loadable by WindowServer, and the first WindowServer of the boot.)
desktop() {
    local args cfg loaded n=0 b=/Library/GPUBundles/ArcXeMTLDriver.bundle f amfi=0 a v sess why bootset lv weg gfx fbarg more
    no() { n=$((n + 1)); echo "  NOT READY: $*"; }
    argnum() { case "$1" in 0[xX]|0[xX]*[!0-9a-fA-F]*) echo 0 ;; 0[xX]*) echo $(( $1 )) ;; ""|*[!0-9]*) echo 0 ;; *) echo $(( 10#$1 )) ;; esac; }
    echo "== desktop acceleration"
    args=$(nvram boot-args 2>/dev/null | cut -f2-)
    cfg=$(tr '\n' ' ' < /Library/ArcXe/config 2>/dev/null)
    loaded=$(kmutil showloaded --list-only 2>/dev/null)
    case " $args " in *" -arcxeoff "*) no "boot argument -arcxeoff keeps both kexts off the card: remove it" ;; esac
    printf '%s\n' "$loaded" | grep -q "com\.arcxe\.driver\.ArcXe " || no "ArcXe.kext is not loaded: sudo package/install.sh --desktop, and allow it in System Settings if macOS asks"
    case " $cfg " in *" desktop=1 "*) ;; *) no "/Library/ArcXe/config has no desktop=1 (it says: ${cfg:-nothing}): sudo package/install.sh --desktop writes it" ;; esac
    [ -f /Library/ArcXe/desktop-guard ] && grep -q . /Library/ArcXe/desktop-guard 2>/dev/null \
        && echo "  note: /Library/ArcXe/desktop-guard says: $(tr '\n' ' ' < /Library/ArcXe/desktop-guard) (after two sessions that ended at once the device is withheld until the file is removed)"
    weg=0; printf '%s\n' "$loaded" | grep -q WhateverGreen && weg=1
    gfx=0; case " $args " in *" gfxrst=4 "*) gfx=1 ;; esac
    fbarg=0; case " $args " in *" arcxefb=1 "*|*" arcxefb=2 "*) fbarg=1 ;; esac
    if ! printf '%s\n' "$loaded" | grep -q "com\.arcxe\.driver\.ArcXeFB "; then
        if [ $fbarg -eq 1 ] && [ $weg -eq 1 ] && [ $gfx -eq 0 ]; then
            no "ArcXeFB.kext is not running: WhateverGreen is loaded and boot argument gfxrst=4 is missing"
        elif [ $fbarg -eq 1 ]; then
            no "ArcXeFB.kext is not running although arcxefb is set: is it in /Library/Extensions and in the kernel collection? The kernel log below says why it declined"
        else
            more=""; [ $weg -eq 1 ] && [ $gfx -eq 0 ] && more=", and gfxrst=4, since WhateverGreen is loaded"
            no "ArcXeFB.kext is not running: boot argument arcxefb=1 is missing (arcxefb=2 in a virtual machine whose console is an emulated adapter)$more. Apple's framebuffer has the screen, and with it WindowServer does not present through the driver"
        fi
    fi
    if [ ! -e "$b" ] && [ ! -L "$b" ]; then
        no "the Metal driver is not installed ($b): sudo package/install.sh --desktop"
    else
        for f in /Library/GPUBundles "$b" "$b/Contents" "$b/Contents/MacOS" "$b/Contents/MacOS/ArcXeMTLDriver" "$b/Contents/Resources" "$b/Contents/Resources/libarcxe_metal.dylib"; do
            v=$(stat -f %Lp "$f" 2>/dev/null) || { [ "$(id -u)" -eq 0 ] && no "$f is missing: sudo package/install.sh --desktop"; break; }
            if [ $(( 0$v & 04 )) -eq 0 ] || { [ -d "$f" ] && [ $(( 0$v & 01 )) -eq 0 ]; }; then
                no "$f has mode $v: WindowServer (not root) cannot read it and logs \"Cannot find executable for CFBundle\". sudo chmod -R go+rX $b"
                break
            fi
        done
    fi
    for a in $args; do
        case "$a" in
            amfi_get_out_of_my_way=*) [ "$(argnum "${a#*=}")" -ne 0 ] && amfi=1 ;;
            amfi=*) [ $(( $(argnum "${a#*=}") & 0x80 )) -ne 0 ] && amfi=1 ;;
        esac
    done
    lv=$(log show --last boot --style compact --predicate 'process == "kernel" AND eventMessage CONTAINS "Library Validation failed" AND eventMessage CONTAINS "ArcXeMTLDriver"' 2>/dev/null | grep -c "Library Validation failed")
    if [ $amfi -eq 0 ]; then
        no "no boot argument amfi_get_out_of_my_way=0x1 (or amfi=0x80): WindowServer is a platform binary and refuses the ad hoc signed Metal driver (\"Library Validation failed\" in the kernel log; $lv such line(s) this boot)"
    elif [ "${lv:-0}" -gt 0 ]; then
        no "the kernel refused the Metal driver $lv time(s) this boot (Library Validation failed) although an AMFI argument is set"
    fi
    sess=$(ioreg -r -c ArcXe -l -w0 2>/dev/null | grep '"ArcXeBootSession" = ' | sed 's/^.*"ArcXeBootSession" = //')
    if [ -n "$sess" ]; then
        echo "  session: $(printf '%s' "$sess" | tr ',{}' '\n\n\n' | grep -E '^"(Bound|Pid|Granted|PipeReady|Ends|Over|GrantsRefused|FramebufferMapped)"=' | tr '\n' ' ')"
        why=$(printf '%s' "$sess" | sed -n 's/.*"PipeWhyNot"="\([^"]*\)".*/\1/p')
        [ -n "$why" ] && no "the display pipe was not made: $why"
        v=$(ioreg -r -c ArcXe -l -w0 2>/dev/null | grep '"ArcXePipe" = ' | tr ',{}' '\n\n\n' | grep -E '^"(Begun|Completed|Failed|Pixels|CopyPasses|CopyMicroseconds|CopyLastMicroseconds|CopyMaxMicroseconds|ScreenMiBReadMicroseconds|ScreenMiBWriteMicroseconds|ScreenMiBWordWriteMicroseconds|SourceMiBReadMicroseconds)"=' | tr '\n' ' ')
        [ -n "$v" ] && echo "  display pipe, frames so far: $v"
        # (display-flip=1: frames shown where they were drawn instead of copied)
        f=$(ioreg -r -c ArcXe -l -w0 2>/dev/null | grep '"ArcXePipe" = ' | tr ',{}' '\n\n\n' | grep -E '^"(FlipConfigured|Flips|FlipsMissed|FlipsLate|FlipsUndoneByACopy|FlipsRefusedByTheCore|ScanoutsNow|ScanoutPins|ScanoutUnpins|ScanoutCallsFailed|ScanoutCallsNotListenedTo|MarksAnsweredFlip|MarksAnsweredCopy|CursorPlaneCalls|CursorPlaneTaken)"=' | tr '\n' ' ')
        case "$f" in *'"FlipConfigured"=Yes'*)
            echo "  frames shown where they were drawn (display-flip=1): $f"
            ioreg -r -c ArcXe -l -w0 2>/dev/null | grep '"ArcXePipe" = ' | grep -o '"Flip[A-Za-z]*Head"="[^"]*"' | sed 's/^/    /'
            fl=$(printf '%s' "$f" | sed -n 's/.*"Flips"=\([0-9]*\).*/\1/p'); cp=$(printf '%s' "$v" | sed -n 's/.*"Completed"=\([0-9]*\).*/\1/p')
            [ "${cp:-0}" -gt 50 ] && [ "${fl:-0}" -eq 0 ] && no "display-flip=1 is set and no frame was shown where it was drawn (every one was copied): the Metal bundle is older than the kext, or the framebuffer driver did not hand the pointer to the cursor plane (the two lines above say which)"
            ;;
        esac
        a=$(printf '%s' "$v" | sed -n 's/.*"CopyLastMicroseconds"=\([0-9]*\).*/\1/p')
        [ "${a:-0}" -gt 100000 ] && no "the last frame took $((a / 1000)) ms to copy to the screen: ScreenMiBWriteMicroseconds and SourceMiBReadMicroseconds above say which side is slow (a MiB of write-combining or ordinary memory takes well under a millisecond). If it is the screen on an AMD processor, see the Fix PAT kernel patch in README.md"
        v=$(ioreg -r -c IOFramebuffer -l -w0 2>/dev/null | sed -n 's/.*"ArcXeFBCursorState" = "\(.*\)"$/\1/p' | head -1)
        [ -n "$v" ] && echo "  pointer: $v"
        case "$sess" in *'"Granted"=Yes'*) ;; *) case "$sess" in *'"Bound"=Yes'*) no "the session's WindowServer never took a Metal device from the driver (Granted=No): it did not load the bundle, or did not ask" ;; esac ;; esac
    fi
    bootset=$(log show --last boot --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "BootSet="' 2>/dev/null | sed -n 's/.*\(BootSet=[A-Za-z]*\).*/\1/p' | tail -1)
    echo "  WindowServer: ${bootset:-no BootSet line found} (BootSet=M: composites with Metal; BootSet=S: in software)"
    # (the Metal driver in WindowServer says once which GPU family its device answers: Metal3 unless the config's
    # desktop-family= names an older answer; a bundle from before 2026-12-05 says nothing and answers Common1)
    v=$(log show --last boot --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "ArcXeMTL: WindowServer" AND eventMessage CONTAINS "GPU family"' 2>/dev/null | sed -n 's/.*ArcXeMTL: \(WindowServer.*\)$/\1/p' | tail -1)
    [ -n "$v" ] && echo "  $v"
    if [ $n -eq 0 ]; then echo "  nothing found in the way"; else echo "  $n thing(s) in the way. Boot arguments are OpenCore's (NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > boot-args, and boot-args listed under NVRAM > Delete of the same GUID, or OpenCore keeps the stored value); restart after changing them"; fi
}
# Programs on the card (README.md, "Programs on the card"): who may open it, who is on the list, who has it open.
programs() {
    local cfg list=/Library/GPUBundles/ArcXeMTLDriver.allow old=/Library/ArcXe/metal-allow names any=0 holders gates now
    echo "== programs on the card"
    cfg=$(tr '\n' ' ' < /Library/ArcXe/config 2>/dev/null)
    case " $cfg " in *" client-any-user=1 "*) any=1 ;; esac
    if [ -f "$list" ]; then
        names=$(grep -v '^#' "$list" | grep . | tr '\n' ';' | sed 's/;$//; s/;/; /g')
        echo "  the list ($list): ${names:-empty}"
        if grep -v '^#' "$list" | tr -d ' \t\r' | grep -qx '\*'; then
            echo "  a star alone is on it: EVERY program gets a Metal device, but WindowServer (its own, from the boot session) and: $(grep '^[[:space:]]*!' "$list" | sed 's/^[[:space:]]*![[:space:]]*//' | tr '\n' ' ' | sed 's/ $//; s/^$/none/')"
        fi
        [ "$(wc -c < "$list")" -lt 16384 ] || echo "  NOT READY: $list is longer than the driver reads (16 KiB): none of it is believed"
        [ "$(stat -f %u "$list" 2>/dev/null)" = 0 ] && [ $(( 0$(stat -f %Lp "$list" 2>/dev/null) & 022 )) -eq 0 ] \
            || echo "  NOT READY: $list must be root's and writable by nobody else, or it is not believed: sudo chown root:wheel $list; sudo chmod 644 $list"
    else
        echo "  the list ($list): none. Only WindowServer and processes with ARCXE_METAL=1 in their environment get a Metal device"
        names=""
    fi
    [ -f "$old" ] && echo "  note: $old is where the list was before; nothing reads it now (sudo package/install_metal.sh moves its names over)"
    if [ -n "$names" ] && [ $any -eq 0 ]; then
        echo "  NOT READY: /Library/ArcXe/config has no client-any-user=1: a listed program gets the driver loaded and then \"no card\", unless it runs as root. Add the line (sudo package/install.sh --desktop --apps writes it) and restart"
    elif [ $any -eq 1 ]; then
        echo "  client-any-user=1: every user's processes may open the card (read at the bring-up: a change needs a restart)"
    fi
    holders=$(ioreg -r -c ArcXe -l -w0 2>/dev/null | sed -n 's/.*"IOUserClientCreator" = "pid \([0-9]*\), \(.*\)"$/\2 (\1)/p' | sort | uniq -c | awk '{ n = $1; $1 = ""; sub(/^ /, ""); printf "%s x%d; ", $0, n }')
    echo "  connections open now: ${holders:-none}"
    # (the kext's own account, brought up to date by the read of debug.arcxe_agdc above)
    now=$(ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | sed -n 's/.*"ArcXeClientsNow" = {\(.*\)}.*/\1/p')
    if [ -n "$now" ]; then
        num() { printf '%s' "$now" | tr ',' '\n' | sed -n "s/^\"$1\"=\([0-9]*\)$/\1/p" | head -1; }
        echo "  the card's clients: $(num Open) open of $(num Limit) (opens refused at the limit: $(num RefusedAtTheLimit)), $(num Contexts) contexts, $(( $(num SystemMemoryBytes) >> 20 )) MiB of system memory held of $(( $(num SystemMemoryLimitBytes) >> 20 )) MiB for all of them (the most at once: $(( $(num SystemMemoryPeakBytes) >> 20 )) MiB; buffers refused at that limit: $(num SystemMemoryRefusals))"
        [ -z "$(num ReachableVideoMemoryBytes)" ] || echo "  video memory the CPU reaches (page tables and mapped buffers): $(( $(num ReachableVideoMemoryFreeBytes) >> 20 )) MiB free of $(( $(num ReachableVideoMemoryBytes) >> 20 )) MiB, $(( $(num ReachableVideoMemoryKeptBytes) >> 20 )) MiB of it kept for page tables; $(num PageTables) page tables; $(num MappedBuffersSentToSystemMemory) mapped buffers were put in system memory instead"
        [ "$(num SystemMemoryRefusals)" = 0 ] || echo "  NOTE: programs were refused buffers because all of them together held the system memory they may (client-sysmem-mb=<MiB> in /Library/ArcXe/config raises it, read at the bring-up; package/install.sh --desktop --apps --all writes a quarter of the machine's memory)"
        [ "$(num RefusedAtTheLimit)" = 0 ] || echo "  NOTE: programs were refused the card because $(num Limit) connections were open (each then runs without a Metal device)"
    fi
    gates=$(log show --last 30m --style compact --predicate 'eventMessage CONTAINS "ArcXeMTL gate:" AND eventMessage CONTAINS ": a device"' 2>/dev/null \
        | sed -n 's/.*ArcXeMTL gate: \(.*\)$/\1/p' | tail -6)
    [ -n "$gates" ] && { echo "  given a device in the last half hour (the newest six):"; printf '%s\n' "$gates" | sed 's/^/    /'; }
    # what programs asked of the driver and did not get, or got with a pipeline state that draws nothing
    gates=$(log show --last 30m --style compact --predicate 'eventMessage CONTAINS "ArcXeMTL:" AND (eventMessage CONTAINS "is not in this driver yet" OR eventMessage CONTAINS "It is answered with a state that")' 2>/dev/null \
        | sed -n 's/^[^(]* \([^ ]*\)\[[0-9]*:[0-9a-f]*\] (libarcxe_metal.dylib) ArcXeMTL: \(.*\)$/\1: \2/p' | cut -c1-200 | sort | uniq -c | sort -rn | head -8)
    [ -n "$gates" ] && { echo "  missing for a program in the last half hour (the commonest eight; a function not translated draws nothing):"; printf '%s\n' "$gates" | sed 's/^/    /'; }
    gates=$(log show --last 30m --style compact --predicate 'eventMessage CONTAINS "ArcXeMTL: no Metal device"' 2>/dev/null | sed -n 's/.*\(ArcXeMTL: no Metal device in .*\)$/\1/p' | sort | uniq -c | tail -4)
    [ -n "$gates" ] && { echo "  refused after the gate said yes:"; printf '%s\n' "$gates" | sed 's/^/    /'; }
}
report() {
    # (the pipe's counters in the registry are those of the end of the bring-up until this is read)
    sysctl -n debug.arcxe_agdc >/dev/null 2>&1
    echo "== ArcXe report, $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), $(uname -m), Darwin $(uname -r)"
    echo "boot-args: $(nvram boot-args 2>/dev/null | cut -f2-)"
    echo "level file (/Library/ArcXe/config): $(cat /Library/ArcXe/config 2>/dev/null | tr '\n' ' ' || true)"
    echo
    desktop
    echo
    programs
    echo
    echo "== kexts loaded"
    kmutil showloaded --list-only 2>/dev/null | grep -i "arcxe" || echo "(none: not installed, not allowed in System Settings, or -arcxeoff)"
    echo
    echo "== Intel display devices (PCI)"
    ioreg -r -c IOPCIDevice -l -w0 2>/dev/null \
        | grep -E '\+-o |"(vendor-id|device-id|revision-id|class-code|model|VRAM,totalMB|assigned-addresses)" = ' \
        | awk '/\+-o /{ if (keep) printf "%s", buf; buf = ""; keep = 0 }
               { buf = buf $0 "\n" }
               /"vendor-id" = <86800000>/ { v = 1 }
               /"class-code" = <0000030/ { if (v) keep = 1 }
               /\+-o /{ v = 0 }
               END { if (keep) printf "%s", buf }' \
        | sed 's/^[ |]*//' || true
    echo
    echo "== ArcXe"
    if [ -n "$(ioreg -r -c ArcXe 2>/dev/null)" ]; then
        ioreg -r -c ArcXe -l -w0 2>/dev/null | grep -E '"ArcXe[A-Za-z]*" = ' | grep -v '"ArcXeLog" = ' | sed 's/^[ |]*//'
    else
        echo "(ArcXe is not running)"
    fi
    echo
    echo "== mode setting (ArcXeDisplay; sysctl debug.arcxe_display: $(sysctl -n debug.arcxe_display 2>/dev/null || echo "not there"))"
    ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep '"ArcXeDisplay"' | sed -e 's/^ *"ArcXeDisplay" = {//' -e 's/}$//' -e 's/,"/\
  "/g' -e 's/^"/  "/'
    echo
    # (a second monitor, on the driver's second head: config display-heads=2)
    if ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep -q '"ArcXeDisplaySecond"'; then
        echo "== mode setting, the second monitor (ArcXeDisplaySecond)"
        ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep '"ArcXeDisplaySecond"' | sed -e 's/^ *"ArcXeDisplaySecond" = {//' -e 's/}$//' -e 's/,"/\
  "/g' -e 's/^"/  "/'
        echo
    fi
    # (a third monitor, on the driver's third head: config display-heads=3, or lit by hand)
    if ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep -q '"ArcXeDisplayThird"'; then
        echo "== mode setting, the third monitor (ArcXeDisplayThird)"
        ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep '"ArcXeDisplayThird"' | sed -e 's/^ *"ArcXeDisplayThird" = {//' -e 's/}$//' -e 's/,"/\
  "/g' -e 's/^"/  "/'
        echo
    fi
    # (a fourth monitor, on the driver's fourth head: config display-heads=4, or lit by hand)
    if ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep -q '"ArcXeDisplayFourth"'; then
        echo "== mode setting, the fourth monitor (ArcXeDisplayFourth)"
        ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep '"ArcXeDisplayFourth"' | sed -e 's/^ *"ArcXeDisplayFourth" = {//' -e 's/}$//' -e 's/,"/\
  "/g' -e 's/^"/  "/'
        echo
    fi
    # (hot-plug: config display-hotplug=1. Reading the sysctl above brought its counts up to date)
    if ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep -q '"ArcXeHotplug"'; then
        echo "== hot-plug (ArcXeHotplug)"
        ioreg -r -c ArcXe -d 1 -w0 2>/dev/null | grep '"ArcXeHotplug"' | sed -e 's/^ *"ArcXeHotplug" = {//' -e 's/}$//' -e 's/,"/\
  "/g' -e 's/^"/  "/'
        echo
    fi
    # (ArcXe 0.27.0, config media=1: the decoders and enhancers. The sysctl is their state now; the registry's
    # account is what the bring-up's media stages did)
    if sysctl -n debug.arcxe_media >/dev/null 2>&1; then
        echo "== video engines (sysctl debug.arcxe_media: $(sysctl -n debug.arcxe_media 2>/dev/null); each engine: user interrupts/clients' contexts)"
        ioreg -r -c ArcXe -d 1 2>/dev/null | grep '"ArcXeMedia"' | sed 's/^ *//' || true
        echo
    fi
    echo "== ArcXe log"
    ioreg -r -c ArcXe -l -w0 2>/dev/null | grep '"ArcXeLog" = ' \
        | sed -e 's/^.*"ArcXeLog" = (//' -e 's/)$//' -e 's/^"//' -e 's/"$//' | awk '{ gsub(/","/, "\n"); print }' || true
    echo
    echo "== bring-up trace (/Library/ArcXe/trace.log, last 80 lines; an attempt with no '== end' froze at its last line)"
    tail -80 /Library/ArcXe/trace.log 2>/dev/null || echo "(no trace)"
    echo
    echo "== framebuffers"
    ioreg -r -c IOFramebuffer -l -w0 2>/dev/null | grep -E '\+-o |"(IOClass|ArcXeFB[A-Za-z]*)" = ' | sed 's/^[ |]*//' || true
    echo
    echo "== kernel log lines of this boot (may be incomplete)"
    log show --last boot --style compact --predicate 'process == "kernel" AND eventMessage CONTAINS "ArcXe"' 2>/dev/null | tail -80 || true
}
if [ -n "$OUT" ]; then report | tee "$OUT"; echo "written to $OUT"; else report; fi
