// SPDX-License-Identifier: MIT
/*
 * The HuC: the media engines' second firmware. Mesa's video code runs kernels of it on a decoder for H.265 decode
 * (slice headers turned into commands), for VP9's table copies and for an encoder's rate control, and offers
 * those only when the driver says a HuC runs (the firmware-version query, xe_query.c).
 *
 * On a DG2 neither the driver nor the GuC can load it: the image Intel ships for these cards (i915/dg2_huc_gsc.bin)
 * has no header the DMA path could use. The card's GSC loads and verifies it, when it is asked to: the whole file
 * lies in video memory, and a PXP message (version 4.3, command 0x3a) that names where is sent to the GSC's PXP
 * client over HECI (xe_heci.c). The card then says so in HUC_KERNEL_LOAD_INFO. Before the GSC has a PXP client at
 * all it must be given 4 MiB of video memory to work in and be told the memory is ready, upon which it restarts
 * itself; its fifth status register says when it has.
 *
 * Follows i915 of Linux v6.12 (MIT): gt/uc/intel_huc.c and intel_huc_fw.c (intel_huc_fw_load_and_auth_via_gsc,
 * intel_huc_fw_get_binary_info, the status register), pxp/intel_pxp_huc.c (the message), gt/intel_gsc.c (the
 * GSC's memory: 4 MiB, cleared). Linux xe v6.12 does not load a DG2's HuC. The step that tells the GSC its memory
 * is ready is the HECI bus driver's in Linux (drivers/misc/mei/bus-fixup.c, GPL-2.0): what it sends, to which
 * client, was read there, and no code was taken.
 *
 * What is this driver's own: the place. Linux allocates the GSC's memory, the image and the request anew at every
 * start. Here they are one range of video memory kept from the moment the manager is set up, at the top of what
 * the CPU reaches, the same at every bring-up: the GSC goes on using its memory when the driver is taken down or
 * the machine restarts without the card losing power, and what it was told must then still be nobody else's. For
 * the same reason whatever the GSC's registers name when the driver first looks is kept out of use as well.
 */
#include <string.h>

#include "xe_core.h"
#include "xe_uc_fw_abi.h"

#define HUC_FIRMWARE_PATH       "i915/dg2_huc_gsc.bin"

/* the GSC's clients this needs, as the firmware names them (the bytes of the UUIDs in the order they are sent) */
static const u8 uuid_mkhi_fixed[16] = {     /* 46e0c1fb-a546-414f-9170-b7f46d57b4ad: the GSC's own, fixed address */
    0xfb, 0xc1, 0xe0, 0x46, 0x46, 0xa5, 0x4f, 0x41, 0x91, 0x70, 0xb7, 0xf4, 0x6d, 0x57, 0xb4, 0xad,
};
static const u8 uuid_pxp[16] = {            /* fbf6fcf1-96cf-4e2e-a6a6-1bab8cbe36b1: protected content (PXP) */
    0xf1, 0xfc, 0xf6, 0xfb, 0xcf, 0x96, 0x2e, 0x4e, 0xa6, 0xa6, 0x1b, 0xab, 0x8c, 0xbe, 0x36, 0xb1,
};

/* "the graphics memory is ready": group 0x30, command 1; flag 1: the GSC may go into PXP mode without asking */
#define MKHI_GROUP_GFX          0x30
#define MKHI_GFX_MEMORY_READY   0x01
#define MKHI_GFX_PXP_ALLOWED    0x1u

/* the GSC's fifth status register: how it was started */
#define FWSTS5_BOOT_TYPE_MASK   0x3u
#define FWSTS5_BOOT_TYPE_PXP    0x3u

/* the PXP message */
#define PXP_APIVER_4_3          ((4u << 16) | 3u)
#define PXP43_CMDID_START_HUC_AUTH 0x3au
#define PXP_STATUS_SUCCESS      0x0u
#define PXP_STATUS_OP_NOT_PERMITTED 0x4013u /* what the GSC says when the HuC is loaded already */

#define HUC_PXP_MODE_TIMEOUT_MS 10000u      /* i915 gives the GSC this long to come up */
#define HUC_PXP_CLIENT_TIMEOUT_MS 5000u     /* ... and its PXP client this long to be there (i915's for PXP) */
#define HUC_COMMAND_TIMEOUT_MS  5000u
#define HUC_VERIFIED_TIMEOUT_MS 300u

bool xe_huc_wanted(const struct xe_device *xe)
{
    return xe->opt.media && !xe->opt.media_no_huc;
}

/*
 * Is this a HuC image the GSC can be handed? It begins with a directory of named parts; the part "HUCP.man" is the
 * manifest, which has the version. Pure: the host tests run it on the real file.
 */
int xe_huc_image_check(const void *data, size_t size, struct xe_fw_version *version, u16 *build, const char **why)
{
    const struct gsc_cpd_header_v2 *cpd = data;
    const struct gsc_cpd_entry *entry;
    const struct gsc_manifest_header *man;
    u32 i, offset = 0;

    if (size < sizeof(*cpd) || cpd->header_marker != GSC_CPD_HEADER_MARKER) {
        *why = "it does not begin with a code partition directory";
        return -XE_ENOEXEC;
    }
    if (cpd->header_length < sizeof(*cpd) ||
        size < cpd->header_length + (u64)cpd->num_of_entries * sizeof(*entry)) {
        *why = "its directory does not fit the file";
        return -XE_EPROTO;
    }
    entry = (const struct gsc_cpd_entry *)((const u8 *)data + cpd->header_length);
    for (i = 0; i < cpd->num_of_entries; i++)
        if (!memcmp(entry[i].name, "HUCP.man", 9))
            offset = entry[i].offset & GSC_CPD_ENTRY_OFFSET_MASK;
    if (!offset || size < (u64)offset + sizeof(*man)) {
        *why = "it has no HuC manifest";
        return -XE_EPROTO;
    }
    man = (const struct gsc_manifest_header *)((const u8 *)data + offset);
    version->major = man->fw_version.major;
    version->minor = man->fw_version.minor;
    version->patch = man->fw_version.hotfix;
    *build = man->fw_version.build;
    *why = "ok";
    return 0;
}

static bool huc_verified(struct xe_device *xe)
{
    return xe_mmio_read32(xe, HUC_KERNEL_LOAD_INFO) & HUC_LOAD_SUCCESSFUL;
}

static int huc_fail(struct xe_device *xe, const char *what, int ret)
{
    struct xe_huc *huc = &xe->huc;

    huc->failed_at = what;
    huc->error = ret;
    huc->fwsts1 = xe_heci_fwsts(xe, 1);
    huc->fwsts5 = xe_heci_fwsts(xe, 5);
    xe_err(xe, "HuC: %s (error %d); the GSC's status %#x and %#x%s%s; HECI: host %#x, firmware %#x, %u message(s) "
           "sent, %u received", what, -ret, huc->fwsts1, huc->fwsts5, xe->heci.failed_at ? "; " : "",
           xe->heci.failed_at ? xe->heci.failed_at : "", xe->heci.last_hcsr, xe->heci.last_mecsr, xe->heci.sent,
           xe->heci.received);
    return ret;
}

/* Bytes of the place through the CPU's window onto video memory: written from `src`, or cleared when it is NULL. */
static int huc_place_write(struct xe_device *xe, u64 offset, const void *src, size_t size)
{
    const size_t whole = ALIGN(size, (size_t)SZ_4K);        /* a window is whole pages */
    void *cpu = xe_os_vram_map(xe->os, xe->huc.place + offset, whole);

    if (!cpu)
        return -XE_ENOMEM;
    if (src)
        memcpy(cpu, src, size);
    else
        memset(cpu, 0, size);
    xe_os_vram_unmap(xe->os, cpu, whole);
    return 0;
}

/*
 * The GSC with its memory, and in the mode that has a PXP client. A GSC that was started without is given the 4
 * MiB, cleared, and told they are ready; it restarts itself, and says in its status when it is back.
 */
static int huc_gsc_pxp_mode(struct xe_device *xe)
{
    struct xe_huc *huc = &xe->huc;
    const u64 base = xe->vram.tile_offset + huc->place;
    const struct xe_heci_client *mkhi;
    const u8 ready[8] = { MKHI_GROUP_GFX, MKHI_GFX_MEMORY_READY, 0, 0, (u8)MKHI_GFX_PXP_ALLOWED, 0, 0, 0 };
    u64 old_base = 0, old_bytes = 0, start, deadline;
    int ret;

    xe_heci_ext_op_mem_read(xe, &old_base, &old_bytes);
    huc->pxp_was_ready = (xe_heci_fwsts(xe, 5) & FWSTS5_BOOT_TYPE_MASK) == FWSTS5_BOOT_TYPE_PXP;
    if (huc->pxp_was_ready && old_base == base && old_bytes == XE_HUC_OPMEM_BYTES)
        return 0;                           /* it works in this very memory already: nothing of it is touched */

    xe_os_checkpoint(xe->os, "media-huc: the GSC's memory: 4 MiB of video memory, cleared, named to it");
    ret = huc_place_write(xe, 0, NULL, XE_HUC_OPMEM_BYTES);
    if (ret)
        return huc_fail(xe, "the GSC's memory could not be reached through BAR 2", ret);
    xe_heci_ext_op_mem_write(xe, base, XE_HUC_OPMEM_BYTES);
    if (huc->pxp_was_ready)
        return 0;                           /* (as Linux after a driver reload: the next reset takes the registers) */

    xe_os_checkpoint(xe->os, "media-huc: the HECI bus conversation; tell the GSC its memory is ready");
    ret = xe_heci_start(xe);
    if (ret)
        return huc_fail(xe, "the bus conversation with the GSC did not start", ret);
    mkhi = xe_heci_find(xe, uuid_mkhi_fixed);
    if (!mkhi || !mkhi->fixed)
        return huc_fail(xe, "the GSC has no fixed-address client to tell of its memory", -XE_ENOENT);
    ret = xe_heci_send_fixed(xe, mkhi, ready, sizeof(ready));
    if (ret)
        return huc_fail(xe, "the GSC could not be told that its memory is ready", ret);

    xe_os_checkpoint(xe->os, "media-huc: wait for the GSC to restart with its memory");
    start = xe_os_time_us();
    deadline = start + (u64)HUC_PXP_MODE_TIMEOUT_MS * 1000;
    while ((xe_heci_fwsts(xe, 5) & FWSTS5_BOOT_TYPE_MASK) != FWSTS5_BOOT_TYPE_PXP) {
        if (xe_os_time_us() >= deadline)
            return huc_fail(xe, "the GSC did not come back in the mode that has a PXP client", -XE_ETIMEDOUT);
        xe_os_usleep(2000);
    }
    huc->pxp_wait_us = (u32)(xe_os_time_us() - start);
    return 0;
}

/*
 * Has the GSC load and verify the HuC. Called by the media stages' last stage and after a sleep; the caller holds
 * no power well. 0: the card says a verified HuC runs. 1: there is nothing to load (no firmware file, no place).
 */
int xe_huc_load(struct xe_device *xe)
{
    struct xe_huc *huc = &xe->huc;
    const u64 start = xe_os_time_us();
    const u64 image = xe->vram.tile_offset + huc->place + XE_HUC_IMAGE_OFFSET;
    const u64 cmd = xe->vram.tile_offset + huc->place + XE_HUC_CMD_OFFSET;
    const struct xe_heci_client *pxp;
    u32 msg[6], *reply;
    const char *why = "ok";
    int ret, written;

    huc->running = false;
    huc->failed_at = NULL;
    huc->error = 0;
    huc->pxp_wait_us = huc->client_wait_us = 0;
    if (!huc->have_place)
        return 1;
    if (!huc->data) {
        ret = xe_os_firmware2_get(xe->os, HUC_FIRMWARE_PATH, &huc->data, &huc->size);
        if (ret == -XE_ENOENT)
            return 1;
        if (ret)
            return huc_fail(xe, "the firmware file " HUC_FIRMWARE_PATH " could not be read", ret);
    }
    ret = xe_huc_image_check(huc->data, huc->size, &huc->version, &huc->build, &why);
    if (!ret && huc->size > XE_HUC_IMAGE_MAX) {
        why = "it is larger than the place kept for it";
        ret = -XE_E2BIG;
    }
    if (ret) {
        xe_err(xe, "HuC: " HUC_FIRMWARE_PATH " (%llu bytes) is not an image the GSC can be handed: %s",
               (unsigned long long)huc->size, why);
        return huc_fail(xe, "the firmware file is not a HuC image for this card", ret);
    }

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return huc_fail(xe, "the GT did not wake", ret);
    huc->loads++;
    huc->found_running = huc_verified(xe);
    if (huc->found_running) {
        /* it survived a restart of the machine, or a sleep the card kept its power in */
        ret = 0;
        goto done;
    }

    ret = huc_gsc_pxp_mode(xe);
    if (ret)
        goto out;

    xe_os_checkpoint(xe->os, "media-huc: the image into video memory; the bus conversation; the PXP client");
    ret = huc_place_write(xe, XE_HUC_IMAGE_OFFSET, huc->data, huc->size);
    if (!ret)
        ret = huc_place_write(xe, XE_HUC_CMD_OFFSET, NULL, SZ_4K);
    if (ret) {
        ret = huc_fail(xe, "the image's place could not be reached through BAR 2", ret);
        goto out;
    }
    ret = xe_heci_start(xe);
    if (ret) {
        ret = huc_fail(xe, "the bus conversation with the GSC did not start", ret);
        goto out;
    }
    /* a GSC that has just restarted has its PXP client a little later than it has its bus: it adds it then */
    {
        const u64 t = xe_os_time_us();

        pxp = xe_heci_wait_client(xe, uuid_pxp, HUC_PXP_CLIENT_TIMEOUT_MS);
        huc->client_wait_us = (u32)(xe_os_time_us() - t);
    }
    if (!pxp) {
        xe_err(xe, "HuC: the GSC lists %u client(s), %u of them added after its list, and none is its PXP client",
               xe->heci.nclients, xe->heci.added);
        ret = huc_fail(xe, "the GSC has no PXP client", -XE_ENOENT);
        goto out;
    }
    ret = xe_heci_connect(xe, pxp);
    if (ret) {
        xe_err(xe, "HuC: the GSC's PXP client is at address %u%s", pxp->addr, pxp->fixed ? ", a fixed one" : "");
        ret = huc_fail(xe, "the GSC's PXP client did not take the connection", ret);
        goto out;
    }

    /* the request: API version, command, status, the length of what follows; then the image's address */
    msg[0] = PXP_APIVER_4_3;
    msg[1] = PXP43_CMDID_START_HUC_AUTH;
    msg[2] = 0;
    msg[3] = sizeof(u64);
    msg[4] = lower_32_bits(image);
    msg[5] = upper_32_bits(image);
    ret = huc_place_write(xe, XE_HUC_CMD_OFFSET, msg, sizeof(msg));
    if (ret) {
        ret = huc_fail(xe, "the request could not be written into video memory", ret);
        goto out;
    }
    xe_os_checkpoint(xe->os, "media-huc: ask the GSC to load and verify the HuC");
    written = xe_heci_gsc_command(xe, 0, 0, cmd, sizeof(msg), cmd, SZ_4K, HUC_COMMAND_TIMEOUT_MS);
    if (written < 0) {
        /* what counts is what the card says: a GSC that did it and whose answer was not heard has still done it */
        if (!xe_mmio_wait32(xe, HUC_KERNEL_LOAD_INFO, HUC_LOAD_SUCCESSFUL, HUC_LOAD_SUCCESSFUL,
                            HUC_VERIFIED_TIMEOUT_MS * 1000, &huc->load_info, false)) {
            xe_info(xe, "HuC: the GSC's answer to the request was not heard (error %d: %s), and the card says the "
                    "HuC is verified", -written, xe->heci.failed_at ? xe->heci.failed_at : "?");
            ret = 0;
            goto done;
        }
        ret = huc_fail(xe, "the request to the GSC failed", written);
        goto out;
    }
    reply = xe_os_vram_map(xe->os, huc->place + XE_HUC_CMD_OFFSET, SZ_4K);
    if (!reply) {
        ret = huc_fail(xe, "the GSC's answer could not be read through BAR 2", -XE_ENOMEM);
        goto out;
    }
    huc->pxp_status = ((const volatile u32 *)reply)[2];
    xe_os_vram_unmap(xe->os, reply, SZ_4K);
    if (written < 16 || (huc->pxp_status != PXP_STATUS_SUCCESS && huc->pxp_status != PXP_STATUS_OP_NOT_PERMITTED)) {
        xe_err(xe, "HuC: the GSC answered the request with status %#x (%d bytes)", huc->pxp_status, written);
        ret = huc_fail(xe, "the GSC refused to load the HuC", -XE_EPROTO);
        goto out;
    }

    ret = xe_mmio_wait32(xe, HUC_KERNEL_LOAD_INFO, HUC_LOAD_SUCCESSFUL, HUC_LOAD_SUCCESSFUL,
                         HUC_VERIFIED_TIMEOUT_MS * 1000, &huc->load_info, false);
    if (ret) {
        ret = huc_fail(xe, "the GSC took the request, and the card does not say the HuC is verified", ret);
        goto out;
    }

done:
    huc->running = true;
    huc->load_info = xe_mmio_read32(xe, HUC_KERNEL_LOAD_INFO);
    huc->fwsts1 = xe_heci_fwsts(xe, 1);
    huc->fwsts5 = xe_heci_fwsts(xe, 5);
    huc->load_us = (u32)(xe_os_time_us() - start);
    xe_info(xe, "HuC %u.%u.%u (build %u) runs: %s; %u ms in all (the GSC's restart with its memory %u ms, the wait "
            "for its PXP client %u ms); HUC_KERNEL_LOAD_INFO %#x, the GSC's status %#x and %#x", huc->version.major,
            huc->version.minor, huc->version.patch, huc->build,
            huc->found_running ? "the card had it loaded and verified already" :
            huc->pxp_status == PXP_STATUS_OP_NOT_PERMITTED ? "the GSC says it was loaded already" :
            "the GSC loaded and verified it", huc->load_us / 1000, huc->pxp_wait_us / 1000,
            huc->client_wait_us / 1000, huc->load_info, huc->fwsts1, huc->fwsts5);
out:
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

/* --- stage media-huc ---------------------------------------------------------------------------------------- */

int xe_gt_media_huc(struct xe_device *xe)
{
    if (!xe->media.client_ok)
        return -XE_ENODEV;
    return xe_huc_load(xe);
}

void xe_huc_fini(struct xe_device *xe)
{
    struct xe_huc *huc = &xe->huc;

    if (huc->data)
        xe_os_firmware2_put(xe->os, huc->data, huc->size);
    huc->data = NULL;
    huc->size = 0;
    huc->running = false;
}
