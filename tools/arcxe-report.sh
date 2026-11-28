#!/bin/bash
# Prints what the ArcXe driver found and did on this boot, for a bug report or the next bring-up step.
# Everything comes from the I/O registry, where the kext publishes its state and its complete log, so nothing here
# needs root, a user client, or the system log (which drops and redacts kernel lines).
# Usage: tools/arcxe-report.sh [file]     writes the report to the file as well
set -u
OUT=${1:-}
report() {
    echo "== ArcXe report, $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), $(uname -m), Darwin $(uname -r)"
    echo "boot-args: $(nvram boot-args 2>/dev/null | cut -f2-)"
    echo "level file (/Library/ArcXe/config): $(cat /Library/ArcXe/config 2>/dev/null | tr '\n' ' ' || true)"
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
    log show --last boot --style compact --predicate 'sender == "kernel" AND eventMessage CONTAINS "ArcXe"' 2>/dev/null | tail -80 || true
}
if [ -n "$OUT" ]; then report | tee "$OUT"; echo "written to $OUT"; else report; fi
