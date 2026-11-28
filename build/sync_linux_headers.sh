#!/bin/bash
# Copies the register and firmware-interface headers this driver builds against out of a Linux kernel tree (with
# them the rule-table macros and stepping names the workaround tables are written in), and the
# headers that define the interface to user space (xe_drm.h, and DRM's own drm.h and drm_mode.h, which it includes).
# They are MIT-licensed (Intel's, and for the two DRM headers the X11-style notice at their top) and are kept byte
# for byte (see NOTICE); nothing else from Linux is used.
#
# Usage: build/sync_linux_headers.sh <linux tree at tag v6.12>
set -eu
SRC=${1:?usage: sync_linux_headers.sh <linux tree>}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DST="$ROOT/vendor/linux"
FILES="
drivers/gpu/drm/i915/i915_reg_defs.h
drivers/gpu/drm/xe/compat-i915-headers/i915_reg_defs.h
drivers/gpu/drm/xe/regs/xe_reg_defs.h
drivers/gpu/drm/xe/regs/xe_regs.h
drivers/gpu/drm/xe/regs/xe_gt_regs.h
drivers/gpu/drm/xe/regs/xe_guc_regs.h
drivers/gpu/drm/xe/regs/xe_gtt_defs.h
drivers/gpu/drm/xe/regs/xe_bars.h
drivers/gpu/drm/xe/regs/xe_engine_regs.h
drivers/gpu/drm/xe/regs/xe_lrc_layout.h
drivers/gpu/drm/xe/regs/xe_oa_regs.h
drivers/gpu/drm/xe/instructions/xe_instr_defs.h
drivers/gpu/drm/xe/instructions/xe_mi_commands.h
drivers/gpu/drm/xe/instructions/xe_gpu_commands.h
drivers/gpu/drm/xe/instructions/xe_gfxpipe_commands.h
drivers/gpu/drm/xe/abi/guc_actions_abi.h
drivers/gpu/drm/xe/abi/guc_messages_abi.h
drivers/gpu/drm/xe/abi/guc_communication_mmio_abi.h
drivers/gpu/drm/xe/abi/guc_communication_ctb_abi.h
drivers/gpu/drm/xe/abi/guc_errors_abi.h
drivers/gpu/drm/xe/abi/guc_klvs_abi.h
drivers/gpu/drm/xe/abi/guc_actions_slpc_abi.h
drivers/gpu/drm/xe/xe_guc_fwif.h
drivers/gpu/drm/xe/xe_uc_fw_abi.h
drivers/gpu/drm/xe/xe_pcode_api.h
drivers/gpu/drm/xe/xe_rtp.h
drivers/gpu/drm/xe/xe_rtp_helpers.h
drivers/gpu/drm/xe/xe_rtp_types.h
drivers/gpu/drm/xe/xe_args.h
drivers/gpu/drm/xe/xe_step_types.h
include/uapi/drm/xe_drm.h
include/uapi/drm/drm.h
include/uapi/drm/drm_mode.h
"
rm -rf "$DST"
for f in $FILES; do
    [ -f "$SRC/$f" ] || { echo "missing in the Linux tree: $f" >&2; exit 1; }
    mkdir -p "$DST/$(dirname "$f")"
    cp "$SRC/$f" "$DST/$f"
done
( cd "$SRC" && git describe --tags 2>/dev/null || echo unknown ) > "$DST/LINUX_TAG"
( cd "$DST" && find drivers include -type f | LC_ALL=C sort | xargs shasum -a 256 ) > "$DST/SHA256SUMS"
echo "vendored $(echo $FILES | wc -w | tr -d ' ') headers from $(cat "$DST/LINUX_TAG") into vendor/linux"
