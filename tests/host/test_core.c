// SPDX-License-Identifier: MIT
/*
 * Runs the ArcXe core against the DG2 model in mock_os.c. See tests/run.sh.
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_os.h"
#include "xe_pcode_api.h"
#include "abi/guc_actions_abi.h"
#include "abi/guc_messages_abi.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_gpu_commands.h"
#include "arcxe_bridge.h"
#include "arcxefb_geom.h"
#include "arcxe_guard.h"

static int g_checks, g_failed, g_test_failed;
static int g_verbose;

#define CHECK(cond)                                                             \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            g_failed++;                                                         \
            g_test_failed++;                                                    \
            printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                       \
    } while (0)

static void *g_fw;
static size_t g_fw_size;

/*
 * The model found the driver in a state it must not be let go on from. That is a failed check like any other, and
 * the test it happened in ends there: what it left behind is not looked at, and not given back.
 */
static jmp_buf g_bail;
static int g_bail_armed;

static void test_fatal(struct xe_os *os, const char *why)
{
    (void)os;
    g_checks++;
    g_failed++;
    g_test_failed++;
    printf("    FAILED (the test ends here): %s\n", why);
    if (g_bail_armed)
        longjmp(g_bail, 1);
}

static struct xe_os *fresh(void)
{
    struct xe_os *os = mock_create();

    os->fatal = test_fatal;
    os->verbose = g_verbose;
    mock_set_firmware(os, g_fw, g_fw_size);
    return os;
}

static u32 fb_pte_checksum(struct xe_os *os, u64 base)
{
    u32 sum = 0, i;

    for (i = 0; i < (1920u * 4 * 1080 + 0xfff) >> 12; i++)
        sum = sum * 31 + (u32)mock_peek_pte(os, base + ((u64)i << 12));
    return sum;
}

/* Level 1 must look and not touch: only the force wake and pcode mailbox registers may be written. */
static void test_level1_reads_only(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;
    const struct xe_pipe_state *pipe;
    unsigned int idx = 99;
    u32 i;

    xe_device_init(&xe, os, XE_LEVEL_PROBE);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.reached == XE_STAGE_DISPLAY);
    CHECK(xe.failed == XE_STAGE_NONE);
    CHECK(xe.subplatform == XE_DG2_G10);
    CHECK(!strcmp(xe.name, "Intel Arc A750"));

    CHECK(xe.vram.actual_size == 8ull * SZ_1G);
    CHECK(xe.vram.usable_size == 8ull * SZ_1G - 96ull * SZ_1M);
    CHECK(xe.vram.cpu_visible == xe.vram.usable_size);
    CHECK(xe.vram.stolen_base == 8ull * SZ_1G - 64ull * SZ_1M);
    CHECK(xe.vram.stolen_size == 64ull * SZ_1M);
    CHECK(xe.ggtt.size == GUC_GGTT_TOP);
    CHECK(xe.ggtt.floor == SZ_4M);

    pipe = xe_display_boot_pipe(&xe, &idx);
    CHECK(pipe != NULL && idx == 0);
    if (pipe) {
        CHECK(pipe->hactive == 1920 && pipe->vactive == 1080 && pipe->htotal == 2200 && pipe->vtotal == 1125);
        CHECK(pipe->plane_w == 1920 && pipe->plane_h == 1080 && pipe->stride_bytes == 7680);
        CHECK(pipe->plane_linear && pipe->plane_xrgb8888 && pipe->pte_present && pipe->pte_lmem);
        CHECK(pipe->plane_surf == MOCK_FB_GGTT);
        CHECK(pipe->lmem_offset == 0);
        CHECK(pipe->phys == os->bar_start[2]);
    }
    CHECK(xe.ggtt.nreserved == 1);

    for (i = 0; i < os->nwrites && i < MOCK_MAX_WRITE_LOG; i++) {
        const u32 off = os->write_log[i];

        CHECK(off == FORCEWAKE_GT.addr || off == PCODE_MAILBOX.addr || off == PCODE_DATA0.addr ||
              off == PCODE_DATA1.addr);
    }
    CHECK(os->pte_writes == 0);
    CHECK(os->dma_allocs == 0);
    CHECK(os->checkpoints >= 12);
    CHECK(os->asleep_accesses == 0);
    CHECK(os->guc_boots == 0 && os->guc_resets == 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0);
    CHECK((mock_peek32(os, FORCEWAKE_ACK_GT.addr) & 1) == 0);     /* the GT may sleep again */
    CHECK(os->errors_logged == 0);

    xe_device_remove(&xe);
    CHECK(os->pte_writes == 0);
    mock_destroy(os);
}

/* Level 2: the model's boot ROM must find the firmware behind the GTT, and the GuC's reply must reach host memory. */
static void test_level2_guc_and_hwconfig(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;
    const u32 fb_before = fb_pte_checksum(os, MOCK_FB_GGTT);
    u32 v = 0;

    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.reached == XE_STAGE_HWCONFIG);
    CHECK(os->guc_running);
    if (os->guc_fail_reason)
        printf("    model: %s\n", os->guc_fail_reason);
    if (xe.reached != XE_STAGE_HWCONFIG) {         /* the rest describes a bring-up that did not happen */
        xe_device_remove(&xe);
        mock_destroy(os);
        return;
    }
    CHECK(os->guc_boots == 1);
    CHECK(xe.guc.running);
    CHECK(xe.guc.fw.release.major == 70 && xe.guc.fw.release.minor == 36);
    CHECK(xe.guc.wopcm.guc_base == SZ_16K);
    CHECK(xe.guc.wopcm.guc_size == SZ_4M - (SZ_32K + SZ_4K) - SZ_16K);
    CHECK(!xe.guc.wopcm.locked_by_firmware);

    CHECK(xe.guc.hwconfig_size == 24);
    CHECK(xe.guc.hwconfig.cpu && !memcmp(xe.guc.hwconfig.cpu, os->hwconfig, 24));
    CHECK(xe_guc_hwconfig_lookup_u32(xe.guc.hwconfig.cpu, 24, 70, &v) == 0 && v == 32);
    CHECK(xe_guc_hwconfig_lookup_u32(xe.guc.hwconfig.cpu, 24, 1, &v) == 0 && v == 1);
    CHECK(xe_guc_hwconfig_lookup_u32(xe.guc.hwconfig.cpu, 24, 5, &v) == -XE_ENOENT);

    /* every buffer sits between WOPCM and the top the GuC can address, 64 KiB aligned */
    CHECK(xe.guc.fw.ggtt_addr >= SZ_4M && xe.guc.fw.ggtt_addr < GUC_GGTT_TOP);
    CHECK(xe.guc.ads_ggtt >= SZ_4M && (xe.guc.ads_ggtt & 0xffff) == 0);
    CHECK(xe.guc.log_ggtt >= SZ_4M && (xe.guc.log_ggtt & 0xffff) == 0);
    CHECK(xe.guc.hwconfig_ggtt >= SZ_4M && xe.guc.hwconfig_ggtt < xe.guc.ads_ggtt);

    CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);          /* the firmware's picture is untouched */
    CHECK(os->asleep_accesses == 0);
    CHECK(os->bad_writes == 0);
    CHECK(os->tlb_invalidations >= 4);
    CHECK(xe.fw[XE_FW_GT].ref == 0);
    CHECK(os->errors_logged == 0);
    CHECK(os->dma_live == 4);

    /* removal: the GuC is stopped first, then every mapping and page goes back */
    xe_device_remove(&xe);
    CHECK(os->guc_resets == 2);
    CHECK(!os->guc_running);
    CHECK(os->dma_live == 0);
    CHECK(os->fw_gets == 0);
    CHECK(mock_peek_pte(os, GUC_GGTT_TOP - 0x1000) == 0);
    CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);
    mock_destroy(os);
}

/* The firmware's plane right under the top of the GTT: the allocator must go below it, not through it. */
static void test_ggtt_avoids_firmware_plane(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;
    const u32 surf = GUC_GGTT_TOP - SZ_16M;
    const u32 fb_bytes = 1920u * 4 * 1080;
    u32 i, before;

    for (i = 0; i < (fb_bytes + 0xfff) >> 12; i++) {
        mock_poke_pte(os, MOCK_FB_GGTT + ((u64)i << 12), 0);
        mock_poke_pte(os, surf + ((u64)i << 12), ((u64)i << 12) | XE_GGTT_PTE_DM | XE_PAGE_PRESENT);
    }
    mock_poke32(os, 0x7019c, surf);
    before = fb_pte_checksum(os, surf);

    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.reached == XE_STAGE_HWCONFIG);
    CHECK(fb_pte_checksum(os, surf) == before);
    /* nothing of the driver's overlaps [surf, surf + fb) */
    CHECK(xe.guc.fw.ggtt_addr >= surf + fb_bytes || xe.guc.fw.ggtt_addr + xe.guc.fw.dma.npages * 4096u <= surf);
    CHECK(xe.guc.ads_ggtt + xe.guc.ads.npages * 4096u <= surf || xe.guc.ads_ggtt >= surf + fb_bytes);
    CHECK(xe.guc.log_ggtt + xe.guc.log.npages * 4096u <= surf || xe.guc.log_ggtt >= surf + fb_bytes);
    CHECK(xe.guc.hwconfig_ggtt + 4096u <= surf || xe.guc.hwconfig_ggtt >= surf + fb_bytes);
    xe_device_remove(&xe);
    CHECK(fb_pte_checksum(os, surf) == before);
    mock_destroy(os);
}

static void expect_stop(struct xe_os *os, unsigned int level, enum xe_stage failed, int error)
{
    struct xe_device xe;
    int ret;

    xe_device_init(&xe, os, level);
    ret = xe_device_probe(&xe);
    CHECK(ret == error);
    CHECK(xe.failed == failed);
    CHECK(xe.error == error);
    CHECK(os->errors_logged > 0);
    xe_device_remove(&xe);
    /* whatever went wrong, nothing is left behind and the GT is not held awake */
    CHECK(os->dma_live == 0);
    CHECK(os->fw_gets == 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0);
    CHECK(!os->guc_running);
    CHECK(os->bad_writes == 0);
}

static void test_failures(void)
{
    struct xe_os *os;
    size_t n;
    void *bad;

    os = fresh();                                   /* not a card this driver knows */
    os->devid = 0x4680;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_IDENT, -XE_ENODEV);
    CHECK(os->nwrites == 0);
    mock_destroy(os);

    os = fresh();                                   /* register BAR not decoding */
    os->bar_dead = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_MMIO, -XE_EIO);
    mock_destroy(os);

    os = fresh();                                   /* power controller never finishes */
    os->pcode_not_ready = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_PCODE, -XE_ETIMEDOUT);
    mock_destroy(os);

    os = fresh();                                   /* video memory training failed */
    mock_poke32(os, GU_CNTL.addr, 0);
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_LMEM, -XE_ETIMEDOUT);
    mock_destroy(os);

    os = fresh();                                   /* GT does not wake */
    os->forcewake_dead = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_FORCEWAKE, -XE_ETIMEDOUT);
    CHECK(os->pte_writes == 0);
    mock_destroy(os);

    os = fresh();                                   /* BAR 2 not assigned (Above 4G Decoding off) */
    os->bar_start[2] = 0;
    os->bar_len[2] = 0;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_VRAM, -XE_ENXIO);
    mock_destroy(os);

    os = fresh();                                   /* nonsense memory layout */
    mock_poke32(os, XEHP_FLAT_CCS_BASE_ADDR.__reg.addr, 0);
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_VRAM, -XE_EIO);
    mock_destroy(os);

    os = fresh();                                   /* no GTT */
    os->gmch_ctl = 0;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GGTT, -XE_ENOMEM);
    mock_destroy(os);

    os = fresh();                                   /* firmware not installed */
    os->fw_file = NULL;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GUC_FW, -XE_ENOENT);
    CHECK(os->pte_writes == 0);
    mock_destroy(os);

    os = fresh();                                   /* firmware of another major version */
    bad = mock_make_firmware(SZ_64K, 384, 71, 0, 0, &n);
    mock_set_firmware(os, bad, n);
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GUC_FW, -XE_ENOEXEC);
    mock_destroy(os);
    free(bad);

    os = fresh();                                   /* truncated firmware file */
    os->fw_file_size = 100;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GUC_FW, -XE_ENOEXEC);
    mock_destroy(os);

    os = fresh();                                   /* out of memory for the GuC's buffers */
    os->dma_fail_after = 2;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_WOPCM, -XE_ENOMEM);
    CHECK(mock_peek_pte(os, GUC_GGTT_TOP - 0x1000) == 0);
    mock_destroy(os);

    os = fresh();                                   /* GTT entries do not hold what is written */
    os->ggtt_read_only = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_WOPCM, -XE_EIO);
    mock_destroy(os);

    os = fresh();                                   /* the card cannot read host memory */
    os->bus_master = false;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GUC_LOADED, -XE_ETIMEDOUT);
    mock_destroy(os);

    os = fresh();                                   /* boot ROM rejects the signature */
    os->force_rsa_fail = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_GUC_LOADED, -XE_EIO);
    CHECK(os->guc_resets >= 2);                     /* stopped again after the failed start */
    mock_destroy(os);

    os = fresh();                                   /* GuC claims a copy it did not make */
    os->hwconfig_drop_copy = true;
    expect_stop(os, XE_LEVEL_GUC, XE_STAGE_HWCONFIG, -XE_EIO);
    mock_destroy(os);
}

/* WOPCM registers survive everything short of a card reset, so a second start finds them locked. */
static void test_second_start_finds_wopcm_locked(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;

    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    xe_device_remove(&xe);

    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.reached == XE_STAGE_HWCONFIG);
    CHECK(xe.guc.wopcm.locked_by_firmware);
    CHECK(xe.guc.wopcm.guc_base == SZ_16K);
    CHECK(os->guc_boots == 2);
    xe_device_remove(&xe);
    CHECK(os->dma_live == 0);
    mock_destroy(os);
}

/* Small BAR (Resizable BAR off): 256 MiB of 8 GiB reachable; the firmware's picture is still inside it. */
static void test_small_bar(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;

    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(&xe, os, XE_LEVEL_PROBE);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.vram.cpu_visible == 256ull * SZ_1M);
    CHECK(xe.vram.usable_size == 8ull * SZ_1G - 96ull * SZ_1M);
    CHECK(xe.pipe[0].phys == os->bar_start[2]);
    mock_destroy(os);
}

static void test_pure_functions(void)
{
    struct xe_uc_fw fw;
    const char *why = NULL;
    u32 base = 0, size = 0, priv = 0;
    size_t n;
    void *img;
    enum xe_subplatform sub;
    const char *name;

    memset(&fw, 0, sizeof(fw));
    CHECK(xe_uc_fw_parse_css(g_fw, g_fw_size, &fw, &why) == 0);
    CHECK(fw.ucode_size == SZ_64K * 4 && fw.rsa_size == 384 && fw.private_data_size == 0x23000);
    CHECK(xe_uc_fw_upload_size(&fw) == 128 + SZ_64K * 4);
    CHECK(xe_uc_fw_rsa_offset(&fw) == 128 + SZ_64K * 4);
    CHECK(xe_guc_fw_check_version(&fw, &why) == 0);
    CHECK(xe_uc_fw_parse_css(g_fw, 127, &fw, &why) == -XE_ENOEXEC);
    CHECK(xe_uc_fw_parse_css(g_fw, g_fw_size - 388, &fw, &why) == 0);       /* modulus and exponent may be cut */
    CHECK(xe_uc_fw_parse_css(g_fw, 128 + SZ_64K * 4 + 383, &fw, &why) == -XE_ENOEXEC);

    img = mock_make_firmware(SZ_64K, 256, 70, 29, 1, &n);                   /* one patch too old */
    CHECK(xe_uc_fw_parse_css(img, n, &fw, &why) == 0);
    CHECK(xe_guc_fw_check_version(&fw, &why) == -XE_EINVAL);
    ((u32 *)img)[1] = 5;                                                     /* header size fields disagree */
    CHECK(xe_uc_fw_parse_css(img, n, &fw, &why) == -XE_EPROTO);
    free(img);

    CHECK(xe_wopcm_layout(SZ_4M, 128 + 300 * 1024, 0, &base, &size, &why) == 0);
    CHECK(base == SZ_16K && size == SZ_4M - 36 * 1024 - SZ_16K);
    CHECK(xe_wopcm_layout(SZ_4M, SZ_4M, 0, &base, &size, &why) == -XE_E2BIG);
    CHECK(xe_wopcm_layout(SZ_4M, SZ_4M - SZ_64K, 0, &base, &size, &why) == -XE_E2BIG);

    n = xe_guc_ads_layout(0x23000, &priv);
    CHECK((priv & 0xfff) == 0 && n == priv + 0x23000);
    CHECK(priv >= sizeof(struct guc_ads) + 2 * 4096);

    CHECK(xe_device_identify(0x56A1, &sub, &name) == 0 && sub == XE_DG2_G10);
    CHECK(xe_device_identify(0x56A5, &sub, &name) == 0 && sub == XE_DG2_G11);
    CHECK(xe_device_identify(0x9A49, &sub, &name) == -XE_ENODEV);             /* Tiger Lake iGPU */
    CHECK(xe_device_identify(0xE20B, &sub, &name) == -XE_ENODEV);             /* Battlemage */
}

/* With a real dg2_guc_70.bin (package/fw_fetch.sh), the same bring-up with Intel's actual image. */
static void test_real_firmware(const char *path)
{
    FILE *f = fopen(path, "rb");
    struct xe_os *os;
    struct xe_device xe;
    struct xe_uc_fw fw;
    const char *why = "";
    void *data;
    long len;

    if (!f) {
        printf("    (skipped: %s not present)\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)len);
    CHECK(fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);

    memset(&fw, 0, sizeof(fw));
    CHECK(xe_uc_fw_parse_css(data, (size_t)len, &fw, &why) == 0);
    CHECK(xe_guc_fw_check_version(&fw, &why) == 0);
    printf("    %s: GuC %u.%u.%u, interface %u.%u.%u, code %u bytes, signature %u bytes, private data %u bytes (%s)\n",
           path, fw.release.major, fw.release.minor, fw.release.patch, fw.compat.major, fw.compat.minor,
           fw.compat.patch, fw.ucode_size, fw.rsa_size, fw.private_data_size, why);

    os = mock_create();
    os->verbose = g_verbose;
    mock_set_firmware(os, data, (size_t)len);
    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(xe.reached == XE_STAGE_HWCONFIG);
    xe_device_remove(&xe);
    CHECK(os->dma_live == 0);
    mock_destroy(os);
    free(data);
}

/* ArcXeFB's two decisions, fed from the core's readout of the model through the same bridge the kexts use. */
static void test_framebuffer_decisions(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe;
    struct ArcXeBootDisplay bd = { .version = ARCXE_BOOT_DISPLAY_VERSION };
    struct arcxefb_bar bars[2] = { { os->bar_start[0], os->bar_len[0] }, { os->bar_start[2], os->bar_len[2] } };
    struct arcxefb_geom g;
    const uint64_t base = os->bar_start[2];

    xe_device_init(&xe, os, XE_LEVEL_PROBE);
    CHECK(arcxe_core_boot_display(&xe, &bd) == 0 && bd.state == kArcXeBootDisplayNotReady);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(arcxe_core_boot_display(&xe, &bd) == 0 && bd.state == kArcXeBootDisplayValid && bd.pipe == 0);

    /* the console as XNU reports it when physical: the address with bit 0 set, inside BAR 2 */
    CHECK(arcxefb_check_console(base | 1, 1920, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_OK);
    CHECK(g.phys == base && g.bar == 1 && g.resolved && g.bytes == 7680ull * 1080 && g.width == 1920 &&
          g.height == 1080 && g.rowBytes == 7680);
    /* ArcXe read the plane at BAR 2's base (model: lmem offset 0): the engine confirms the console */
    CHECK(bd.info.phys == base);
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_OK);

    /* a base that is not marked physical (a virtual mapping) is refused: ArcXeFB does not guess */
    CHECK(arcxefb_check_console(0xffffffee86000000ull, 1920, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_CONSOLE_VIRTUAL);
    CHECK(!g.resolved && g.phys == 0 && g.width == 1920);       /* geometry still filled */

    /* geometry faults, before the address is looked at */
    CHECK(arcxefb_check_console(base | 1, 0, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_NO_CONSOLE);
    CHECK(arcxefb_check_console(base | 1, 1920, 0, 7680, 32, bars, 2, &g) == ARCXEFB_NO_CONSOLE);
    CHECK(arcxefb_check_console(base | 1, 1920, 1080, 7680, 30, bars, 2, &g) == ARCXEFB_NOT_32BPP);
    CHECK(arcxefb_check_console(base | 1, 1920, 1080, 7676, 32, bars, 2, &g) == ARCXEFB_BAD_PITCH);
    CHECK(arcxefb_check_console(base | 1, 1920, 1080, 7682, 32, bars, 2, &g) == ARCXEFB_BAD_PITCH);
    CHECK(arcxefb_check_console(base | 1, 20000, 1080, 80000, 32, bars, 2, &g) == ARCXEFB_BAD_SIZE);
    CHECK(arcxefb_check_console(base | 1, 16384, 16384, 1ull << 20, 32, bars, 2, &g) == ARCXEFB_BAD_SIZE);

    /* a physical address that is not this card, one byte past the end of the BAR, flush with the end, and a wrap */
    CHECK(arcxefb_check_console(0xC0000000 | 1, 1920, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_OUTSIDE_BARS && !g.resolved);
    CHECK(arcxefb_check_console((base + os->bar_len[2] - 7680ull * 1080 + 4) | 1, 1920, 1080, 7680, 32, bars, 2, &g) ==
          ARCXEFB_OUTSIDE_BARS);
    CHECK(arcxefb_check_console((base + os->bar_len[2] - 7680ull * 1080) | 1, 1920, 1080, 7680, 32, bars, 2, &g) ==
          ARCXEFB_OK && g.resolved);
    CHECK(arcxefb_check_console((~0ull & ~0xfffull) | 1, 1920, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_OUTSIDE_BARS);

    /* a console on another display adapter (ArcXeFB 0.3.0, arcxefb=2: the card in a virtual machine). The numbers
     * are the test VM's: QEMU's VMware SVGA adapter, an I/O range, 16 MiB of video memory at 0x80000000 holding a
     * 2560 x 1600 console, and a 64 KiB FIFO; the card's own BARs are elsewhere. */
    {
        const struct arcxefb_bar vm[3] = { { 0x7120, 16 }, { 0x80000000ull, 16ull << 20 }, { 0x83240000ull, 0x10000 } };
        const uint64_t rows = 10240ull * 1600;

        /* not asked for (arcxefb=1), or no other adapter: the card's own verdict stands */
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 32, bars, 2, vm, 3, 0, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(!g.resolved && !g.foreign);
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 32, bars, 2, NULL, 0, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 32, bars, 2, vm, 0, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        /* asked for: found in the adapter's video memory, marked foreign, the index is into the adapter's ranges */
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OK);
        CHECK(g.resolved && g.foreign == 1 && g.bar == 1 && g.phys == 0x80000000ull && g.bytes == rows &&
              g.width == 2560 && g.height == 1600 && g.rowBytes == 10240);
        /* no card BARs at all (as ArcXeFB asks once the card's own check has said "outside") */
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 32, NULL, 0, vm, 3, 1, &g) == ARCXEFB_OK && g.foreign);
        /* a console on the card stays the card's, never foreign, whatever else is allowed */
        CHECK(arcxefb_check_console_on(base | 1, 1920, 1080, 7680, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OK);
        CHECK(g.resolved && !g.foreign && g.bar == 1 && g.phys == base);
        /* a console that is unsound or not marked physical is no better on another adapter */
        CHECK(arcxefb_check_console_on(0x80000000ull, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_CONSOLE_VIRTUAL);
        CHECK(!g.foreign && !g.resolved);
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10240, 24, bars, 2, vm, 3, 1, &g) == ARCXEFB_NOT_32BPP);
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1600, 10236, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_BAD_PITCH);
        /* too large for the adapter's video memory (2560 x 1640 rows are 16,793,600 bytes: 16,384 over), flush
         * with its end, one row from its end, in the I/O range, in the FIFO, and nowhere */
        CHECK(arcxefb_check_console_on(0x80000001ull, 2560, 1640, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(!g.foreign && !g.resolved);
        CHECK(arcxefb_check_console_on((0x80000000ull + (16ull << 20) - rows) | 1, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1,
                                       &g) == ARCXEFB_OK && g.foreign);
        CHECK(arcxefb_check_console_on((0x80000000ull + (16ull << 20) - rows + 4096) | 1, 2560, 1600, 10240, 32, bars, 2,
                                       vm, 3, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(arcxefb_check_console_on(0x7121, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(arcxefb_check_console_on(0x83240001ull, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OUTSIDE_BARS);
        CHECK(arcxefb_check_console_on(0xC0000001ull, 2560, 1600, 10240, 32, bars, 2, vm, 3, 1, &g) == ARCXEFB_OUTSIDE_BARS);

        /* what ArcXe asks before it maps the console ArcXeFB reported: the whole pages inside one range */
        CHECK(arcxefb_range_in_bars(0x80000000ull, rows, vm, 3) == 1);
        CHECK(arcxefb_range_in_bars(0x80000000ull, 16ull << 20, vm, 3) == 1);
        CHECK(arcxefb_range_in_bars(0x80000000ull, (16ull << 20) + 1, vm, 3) == -1);
        CHECK(arcxefb_range_in_bars(0x7fffffffull, 2, vm, 3) == -1);            /* begins before the range */
        CHECK(arcxefb_range_in_bars(0x80ffffffull, 1, vm, 3) == 1);             /* its last byte */
        CHECK(arcxefb_range_in_bars(0x81000000ull, 1, vm, 3) == -1);            /* one past it */
        CHECK(arcxefb_range_in_bars(0x80000000ull, 0, vm, 3) == -1);            /* nothing is inside nothing */
        CHECK(arcxefb_range_in_bars(0x80000000ull, ~0ull, vm, 3) == -1);        /* a length that would wrap */
        CHECK(arcxefb_range_in_bars(~0ull, 2, vm, 3) == -1);
        CHECK(arcxefb_range_in_bars(0x83240000ull, 0x10000, vm, 3) == 2);
        CHECK(arcxefb_range_in_bars(0x80000000ull, rows, vm, 0) == -1);
        /* the card's own console is not on the other adapter */
        CHECK(arcxefb_range_in_bars(base, 7680ull * 1080, vm, 3) == -1);
    }

    /* the engine confirmation disagreeing with the console in each way it can */
    CHECK(arcxefb_check_console(base | 1, 1920, 1080, 7680, 32, bars, 2, &g) == ARCXEFB_OK);
    bd.info.linear = 0;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_FORMAT);
    bd.info.linear = 1;
    bd.info.xrgb8888 = 0;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_FORMAT);
    bd.info.xrgb8888 = 1;
    bd.info.strideBytes = 8192;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_SIZE);
    bd.info.strideBytes = 7680;
    bd.info.planeWidth = 1921;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_SIZE);
    bd.info.planeWidth = 1920;
    bd.info.phys = base + 4096;                      /* the plane scans out of a different address */
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_ADDRESS);
    bd.info.phys = 0;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_ENGINE_ADDRESS);
    bd.info.phys = base;
    CHECK(arcxefb_check_engine(&g, &bd.info) == ARCXEFB_OK);

    /* no pipe running: the card is not the one showing the boot screen */
    mock_poke32(os, 0x70008, 0);
    xe_device_init(&xe, os, XE_LEVEL_PROBE);
    CHECK(xe_device_probe(&xe) == 0);
    CHECK(arcxe_core_boot_display(&xe, &bd) == 0 && bd.state == kArcXeBootDisplayNone);
    bd.version = 99;
    CHECK(arcxe_core_boot_display(&xe, &bd) == -XE_EINVAL);
    mock_destroy(os);
}

/* desktop=1's brake (0.16.0): the count of sessions in a row whose WindowServer ended at once, and its file. */
static void test_desktop_guard(void)
{
#define E(text) arcxe_desktop_early_ends(text, sizeof(text) - 1)
    char line[32];
    unsigned int n;

    CHECK(E("") == 0 && arcxe_desktop_early_ends(NULL, 5) == 0);
    CHECK(E("early-ends=0\n") == 0 && E("early-ends=1\n") == 1 && E("early-ends=2\n") == 2 && E("early-ends=37\n") == 37);
    CHECK(E("early-ends=\n") == 0 && E("early-ends=x\n") == 0 && E("early-ends=-3\n") == 0 && E("late-ends=4\n") == 0);
    CHECK(E("something else\nearly-ends=3\n") == 3);
    /* open until two in a row */
    CHECK(arcxe_desktop_guard_open(0) && arcxe_desktop_guard_open(1) && !arcxe_desktop_guard_open(2) && !arcxe_desktop_guard_open(9));
    /* an end is early below 20 s: what ended WindowServer on the driver did so 1.4 s after the grant; the
     * session that was killed by Mission Control had lived two minutes and is not one */
    CHECK(arcxe_desktop_after_end(0, 1426) == 1 && arcxe_desktop_after_end(1, 1426) == 2 && arcxe_desktop_after_end(2, 0) == 3);
    CHECK(arcxe_desktop_after_end(0, 19999) == 1 && arcxe_desktop_after_end(1, 20000) == 0);
    CHECK(arcxe_desktop_after_end(1, 120000) == 0 && arcxe_desktop_after_end(5, 933000) == 0 && arcxe_desktop_after_end(0, 86400000ull) == 0);
    CHECK(arcxe_desktop_after_end(1000000, 5) == 1000000);         /* the config reader's cap: no further */
    /* two early ends shut it, a session that lives opens it again */
    n = arcxe_desktop_after_end(arcxe_desktop_after_end(0, 900), 1500);
    CHECK(n == 2 && !arcxe_desktop_guard_open(n));
    n = arcxe_desktop_after_end(arcxe_desktop_after_end(0, 900), 60000);
    CHECK(n == 0 && arcxe_desktop_guard_open(n));
    /* the line the kext writes is the line it reads */
    for (n = 0; n < 1200; n = n < 12 ? n + 1 : n * 7) {
        const size_t len = arcxe_desktop_guard_line(line, n);
        CHECK(len == strlen(line) && len < sizeof(line) && line[len - 1] == '\n' && arcxe_desktop_early_ends(line, len) == n);
    }
    CHECK(arcxe_desktop_guard_line(line, 2) == 13 && !strcmp(line, "early-ends=2\n"));
#undef E
}

/* The boot guard reads the trace the kext writes; the level can come from the config file. */
static void test_trace_guard(void)
{
#define U(text) arcxe_guard_unfinished(text, sizeof(text) - 1)
    CHECK(U("") == 0);
    CHECK(U("[ 1 ms] boot: loaded\n") == 0);
    CHECK(U("== begin level=1\n  pci: map BAR 0\n== end reached=display-readout\n") == 0);
    /* froze in the first attempt */
    CHECK(U("== begin level=1\n  pci: map BAR 0\n") == 1);
    /* exactly as the kext writes it, time stamps included: two boots that froze, in different steps */
    CHECK(U("[ 12900 ms] boot: ArcXe 0.1.1 loaded, card 8086:56a1\n"
            "[ 12910 ms] == begin level=1 version=0.1.1 unfinished-before=0\n"
            "[ 12915 ms]   pci: enable memory decode\n"
            "[ 12921 ms]   pci: map BAR 0\n"
            "[ 13102 ms] boot: ArcXe 0.1.1 loaded, card 8086:56a1\n"
            "[ 13110 ms] == begin level=1 version=0.1.1 unfinished-before=1\n"
            "[ 13140 ms]   forcewake: wake the GT\n") == 2);
    /* a step or log line that merely contains a marker is not one */
    CHECK(U("[ 5 ms]   log: == begin is not a marker here\n") == 0);
    CHECK(U("[ 5 ms] == begin a\n[ 9 ms] == end reached=display-readout\n[ 11 ms]   == begin\n") == 0);
    /* stayed off on the boots after that: those are not attempts, the count stands */
    CHECK(U("== begin a\n== begin b\n== off (boot guard)\n== off (boot guard)\n") == 2);
    /* a finished attempt clears everything before it, and install.sh's closing line does the same */
    CHECK(U("== begin a\n== begin b\n== end (reset by install)\n") == 0);
    CHECK(U("== begin a\n== begin b\n== end x\n== begin c\n") == 1);
    /* a tail that starts in the middle of an attempt */
    CHECK(U("  vram: read DSMBASE\n== end reached=x\n== begin\n") == 1);
    CHECK(U("cut line == begin\n== end\n") == 0);
    CHECK(U("[") == 0);
    CHECK(U("[ 7 ms]") == 0);
    CHECK(U("[ 7 ms] == begin") == 1);
#undef U
#define L(text) arcxe_config_level(text, sizeof(text) - 1)
    CHECK(L("") == -1);
    CHECK(L("level=0\n") == 0);
    CHECK(L("# comment\nlevel=2\n") == 2);
    CHECK(L("level=1") == 1);
    CHECK(L("level=\n") == -1);
    CHECK(L("xlevel=2\n") == -1);
    CHECK(L("level=x\n") == -1);
#undef L
#define K(text, key, dflt) arcxe_config_int(text, sizeof(text) - 1, key, dflt)
    CHECK(K("level=1\nauto=0\nsettle-ms=250\n", "auto=", 1) == 0);
    CHECK(K("level=1\nauto=0\nsettle-ms=250\n", "settle-ms=", 0) == 250);
    CHECK(K("level=1\n", "auto=", 1) == 1);                       /* absent: the default */
    CHECK(K("settle-ms=12abc\n", "settle-ms=", 7) == 7);          /* not a number: the default */
    CHECK(K("settle-ms=99999999999\n", "settle-ms=", 0) == 1000000);
    CHECK(K("busmaster=1\r\n", "busmaster=", 0) == 1);
    CHECK(K("[ 5 ms] level=2\n", "level=", -1) == -1);            /* a trace line is not a config line */
#undef K
}

/* ---------------------------------------------------------------------------------------------------------------
 * Level 3: the GuC reloaded for submission, its buffer channel, the render engine, one context, one batch.
 * ------------------------------------------------------------------------------------------------------------- */

/* The start of the hwconfig table an Arc A750 reports: 8 slices at most, and no entry for subslices (key 70). */
static const u32 a750_hwconfig[] = { 1, 1, 8, 2, 1, 32, 3, 1, 16, 4, 1, 2 };

static void expect_stop3(struct xe_os *os, const struct xe_options *opt, enum xe_stage failed, int error);

static struct xe_os *fresh3(void)
{
    struct xe_os *os = fresh();

    mock_set_hwconfig(os, a750_hwconfig, ARRAY_SIZE(a750_hwconfig));
    return os;
}

/*
 * Did the bring-up get as far as the rest of a test assumes? If not, the test has failed here: undo what there is
 * and tell the caller to stop, so that a broken driver gives failed checks and not a crash further down.
 */
static bool brought_up(struct xe_os *os, struct xe_device *xe, enum xe_stage stage)
{
    CHECK(xe->reached == stage);
    CHECK(xe->failed == XE_STAGE_NONE);
    if (xe->reached == stage && xe->failed == XE_STAGE_NONE)
        return true;
    printf("    reached %s, stopped at %s (error %d)%s%s%s%s%s%s\n", xe_stage_name(xe->reached),
           xe_stage_name(xe->failed), -xe->error, os->guc_fail_reason ? "; model GuC: " : "",
           os->guc_fail_reason ? os->guc_fail_reason : "", os->ct_fail_reason ? "; model channel: " : "",
           os->ct_fail_reason ? os->ct_fail_reason : "", os->exec_fail_reason ? "; model engine: " : "",
           os->exec_fail_reason ? os->exec_fail_reason : "");
    xe_device_remove(xe);
    mock_destroy(os);
    return false;
}

/* What must hold after a level 3 bring-up is undone, however far it got. */
static void check_clean(struct xe_os *os, struct xe_device *xe)
{
    CHECK(os->dma_live == 0 && os->dma_bad_frees == 0 && os->user_bad_pins == 0);
    CHECK(os->fw_gets == 0);
    CHECK(os->vram_maps_live == 0);
    CHECK(os->vram_bad_unmaps == 0);
    CHECK(os->vram_fb_maps == 0 && os->fb_gpu_writes == 0);     /* the firmware's framebuffer was left alone */
    CHECK(os->heap_live == 0 && os->heap_bytes == 0 && os->heap_bad_frees == 0);
    CHECK(os->stale_tlb_uses == 0);
    CHECK(!xe->vram_mgr.ready && xe->bos_live == 0 && xe->pt_pool.tables == 0 && xe->pt_pool.nchunks == 0);
    CHECK(!os->guc_running);
    CHECK(mock_registered_contexts(os) == 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    CHECK((mock_peek32(os, FORCEWAKE_ACK_GT.addr) & 1) == 0);
    CHECK((mock_peek32(os, FORCEWAKE_ACK_RENDER.addr) & 1) == 0);
    CHECK(os->bad_writes == 0);
    CHECK(os->asleep_accesses == 0);
    CHECK(os->mcr_terminated_reads == 0);
    CHECK(os->mcr_unicast_writes == 0);
    CHECK(mock_peek32(os, 0x2080) == 0);                /* no engine points at a freed status page */
    CHECK(mock_peek32(os, 0x22080) == 0);
    CHECK(!xe->q && !xe->vm && !xe->migrate && xe->guc.submission_state.queues == 0);
    CHECK(xe->guc.submission_state.idm.bitmap == NULL && xe->guc.submission_state.idm.used == 0);
    CHECK(os->ccs_unflushed == 0 && os->blt_mocs_bad == 0);
    CHECK(mock_peek_pte(os, GUC_GGTT_TOP - 0x1000) == 0);
}

static void test_level3_first_batch(void)
{
    struct xe_os *os = fresh3();
    struct xe_device xe;
    const u32 fb_before = fb_pte_checksum(os, MOCK_FB_GGTT);
    const u32 wa = GUC_WA_HOLD_CCS_SWITCHOUT | GUC_WA_DUAL_QUEUE | GUC_WA_PRE_PARSER | GUC_WA_ENABLE_TSC_CHECK_ON_RC6;

    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    CHECK(xe_device_probe(&xe) == 0);
    if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
        return;

    /* the batch: the model's engine walked the driver's page tables and wrote where the CPU then looked */
    CHECK(xe.selftest.passed);
    CHECK(xe.selftest.result == xe.selftest.value && (xe.selftest.value >> 20) == 0xa7c);
    CHECK(os->batches_executed == 1 && os->contexts_run == 1);
    CHECK(os->last_store_value == xe.selftest.value);
    CHECK(os->last_store_addr == XE_VM_SELFTEST_BASE + 5 * 4096);
    CHECK(os->user_interrupts == 1);
    CHECK(os->exec_fail_reason == NULL);

    /* the engines, from the model's fuses: rcs0 bcs0 vcs0 vcs2 vecs0 vecs1 ccs0-3 */
    CHECK(xe.gt.engine_mask == (BIT_ULL(XE_HW_ENGINE_RCS0) | BIT_ULL(XE_HW_ENGINE_BCS0) | BIT_ULL(XE_HW_ENGINE_VCS0) |
                                BIT_ULL(XE_HW_ENGINE_VCS2) | BIT_ULL(XE_HW_ENGINE_VECS0) |
                                BIT_ULL(XE_HW_ENGINE_VECS1) | XE_HW_ENGINE_CCS_MASK));
    CHECK(xe.gt.hw_engines[XE_HW_ENGINE_VCS2].logical_instance == 1);
    CHECK(xe.gt.hw_engines[XE_HW_ENGINE_VCS2].instance == 2);
    CHECK(xe_gt_ccs_mode_enabled(&xe));

    /* steering: the first DSS present is number 4, in the second group of four; memory slice 0 */
    CHECK(xe.gt.g_dss_mask == 0xfffffff0 && xe.gt.dss_per_grp == 4);
    CHECK(xe.gt.steering[XE_STEER_DSS].group == 1 && xe.gt.steering[XE_STEER_DSS].instance == 0);
    CHECK(xe.gt.steering[XE_STEER_MSLICE].group == 0 && xe.gt.steering[XE_STEER_LNCF].group == 0);
    CHECK(os->mcr_terminated_reads == 0);
    CHECK(os->mcr_unicast_writes == 0);
    CHECK(mock_peek32(os, 0xfdc) & (1u << 31));         /* left in multicast mode */
    CHECK(mock_peek32(os, 0xfd0) == (2u << 24) && mock_peek32(os, 0xfd8) == (2u << 24));

    /* PAT: write-back, write-combining, write-through, uncached */
    CHECK(mock_peek32(os, 0x4800) == 3 && mock_peek32(os, 0x4804) == 1 && mock_peek32(os, 0x4808) == 2 &&
          mock_peek32(os, 0x480c) == 0);

    /* the GuC was started a second time, with the platform's flags and an ADS it accepted */
    CHECK(os->guc_boots == 2 && os->guc_full && os->guc_running);
    CHECK(os->guc_params[GUC_CTL_WA] == wa);
    CHECK(os->guc_params[GUC_CTL_FEATURE] == GUC_CTL_ENABLE_SLPC);
    CHECK(xe.guc.full_load && xe.guc.submission_enabled);
    CHECK(xe.guc.ads_layout.golden_lrc_size == (14 + 2 + 2 + 2 + 14) * 4096u);
    CHECK(xe.guc.ads_layout.total <= xe.guc.ads.npages * 4096u);

    /* the buffer channel: everything the GuC sent was consumed, nothing was refused */
    CHECK(xe_guc_ct_enabled(&xe));
    CHECK(!os->ct_broken && os->ct_fail_reason == NULL && os->ct_refusals == 0);
    CHECK(xe.guc.ct.fast_req_failures == 0);
    CHECK(xe.guc.ct.g2h.desc->head == xe.guc.ct.g2h.desc->tail);
    CHECK(xe.guc.ct.h2g.desc->head == xe.guc.ct.h2g.desc->tail);
    CHECK(xe.guc.ct.g2h_outstanding == 0);
    CHECK(xe.guc.ct.g2h.info.space == 32768 - 1 - 16384);
    CHECK((u32)os->ct_g2h_msgs == xe.guc.ct.g2h_received && (u32)os->ct_h2g_msgs == xe.guc.ct.h2g_sent);
    CHECK(os->ct_tlb_invalidations >= 1);
    CHECK(xe.guc.tlb_seqno_recv + 1 == xe.guc.tlb_seqno);

    /* the context was registered, run, and given back; its memory is gone, the video memory window closed */
    CHECK(os->contexts_registered == 1 && os->contexts_deregistered == 1);
    CHECK(mock_registered_contexts(os) == 0);
    CHECK(!xe.q && !xe.vm && xe.guc.submission_state.queues == 0 && xe.guc.submission_state.idm.used == 0);
    CHECK(os->vram_maps_total == 1 && os->vram_maps_live == 0 && os->vram_bad_unmaps == 0);
    CHECK(xe.bos_live == 0 && xe.pt_pool.tables == 0 && xe.pt_pool.tables_total == 4);
    CHECK(xe.vram_mgr.ready && xe.vram_mgr.live == 0 && xe_ttm_vram_mgr_check(&xe));
    CHECK(os->gt_resets == 0);
    CHECK(os->dma_live == 6);                           /* firmware, log, ADS, hwconfig, channel, status page */

    /* the render engine: execlist mode, running, a status page, and its register list applied */
    CHECK(mock_peek32(os, 0x229c) & GFX_DISABLE_LEGACY_MODE);
    CHECK(!(mock_peek32(os, 0x209c) & STOP_RING));
    CHECK(mock_peek32(os, 0x2080) == xe.gt.hw_engines[XE_HW_ENGINE_RCS0].hwsp_ggtt);
    CHECK(mock_peek32(os, 0x2098) == ~0u);
    CHECK(mock_peek32(os, 0xe18c) == (BIT(9) | BIT(0)));             /* SAMPLER_MODE: workaround and tuning */
    CHECK(mock_peek32(os, 0xe7c8) == (0x100u | BIT(30)));           /* LSC_CHICKEN_BIT_0: its own bit kept */
    CHECK(mock_peek32(os, 0xe7cc) == (0x1u | BIT(4) | BIT(26) | BIT(23)));
    CHECK(mock_peek32(os, 0xe5f0) == BIT(3));
    CHECK(mock_peek32(os, 0x20c4) == ((1u << 8) | (1u << 1)));       /* command streamer's default MOCS */
    CHECK(xe.gt.hw_engines[XE_HW_ENGINE_RCS0].reg_sr.count == 9 && xe.gt.hw_engines[XE_HW_ENGINE_RCS0].reg_sr.errors == 0);
    CHECK(xe.gt.hw_engines[XE_HW_ENGINE_BCS0].reg_sr.count == 1);

    CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);
    CHECK(os->asleep_accesses == 0 && os->bad_writes == 0 && os->errors_logged == 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);

    xe_device_remove(&xe);
    check_clean(os, &xe);
    CHECK(os->gt_resets == 0);
    CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);
    mock_destroy(os);
}

/* The same through the global GTT, in a context without page tables: how Linux runs its own first jobs. */
static void test_level3_ggtt_batch(void)
{
    struct xe_os *os = fresh3();
    struct xe_options opt = { .ggtt_batch = 1 };
    struct xe_device xe;

    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    xe_device_set_options(&xe, &opt);
    CHECK(xe_device_probe(&xe) == 0);
    if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
        return;
    CHECK(xe.selftest.passed);
    CHECK(os->batches_executed == 1);
    CHECK(os->last_store_value == xe.selftest.value && os->last_store_addr < GUC_GGTT_TOP);
    CHECK(os->vram_maps_total == 0);                    /* no page tables, so no video memory */
    CHECK(os->errors_logged == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* The experiment switches for a card that does not do what the model does: each still ends in an executed batch. */
static void test_level3_experiments(void)
{
    static const struct xe_options variants[] = {
        { .simple_ring = 1 },
        { .simple_ring = 1, .ggtt_batch = 1 },
        { .skip_reg_sr = 1 },
        { .no_slpc = 1 },
        { .skip_ct_probe = 1 },
        { .only_rcs = 1 },
        { .keep_context = 1 },
        { .guc_log_level = 4, .batch_timeout_ms = 10 },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(variants); i++) {
        struct xe_os *os = fresh3();
        struct xe_device xe;

        os->guc_accepts_fewer_engines = variants[i].only_rcs != 0;
        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(&xe, &variants[i]);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
            return;
        CHECK(xe.selftest.passed && os->batches_executed == 1 && os->errors_logged == 0);
        if (variants[i].skip_reg_sr)
            CHECK(mock_peek32(os, 0xe18c) == 0 && mock_peek32(os, 0xe7c8) == 0x100);
        if (variants[i].no_slpc)
            CHECK(os->guc_params[GUC_CTL_FEATURE] == 0);
        if (variants[i].skip_ct_probe)
            CHECK(xe.guc.tlb_seqno_recv == 1);              /* only the invalidation after the context was freed */
        if (variants[i].only_rcs)
            CHECK(xe.gt.engine_mask == XE_HW_ENGINE_RCS_MASK && xe.guc.ads_layout.golden_lrc_size == 14 * 4096u);
        if (variants[i].keep_context)
            CHECK(xe.q && mock_registered_contexts(os) == 1 && os->vram_maps_live == 1);
        if (variants[i].guc_log_level)
            CHECK((os->guc_params[GUC_CTL_DEBUG] & GUC_LOG_DISABLED) == 0);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0);
        mock_destroy(os);
    }

    /* without the experiment, a GuC that wants every engine described refuses an ADS with only one */
    {
        struct xe_os *os = fresh3();
        const struct xe_options opt = { .only_rcs = 1 };

        expect_stop3(os, &opt, XE_STAGE_GUC_SUBMISSION, -XE_EIO);
        mock_destroy(os);
    }
}

/* Levels 1 and 2 write none of what level 3 programs, and a level 3 run can be repeated. */
static void test_level3_leaves_lower_levels_alone(void)
{
    struct xe_os *os = fresh3();
    struct xe_device xe;
    int run;

    xe_device_init(&xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(&xe) == 0);
    if (!brought_up(os, &xe, XE_STAGE_HWCONFIG))
        return;
    CHECK(mock_peek32(os, 0x4800) == 0 && mock_peek32(os, 0x480c) == 0);     /* PAT */
    CHECK(mock_peek32(os, 0xfdc) == (1u << 31) && mock_peek32(os, 0xfd0) == 0);
    CHECK(mock_peek32(os, 0x229c) == 0 && mock_peek32(os, 0x2080) == 0);     /* the engine */
    CHECK((mock_peek32(os, FORCEWAKE_ACK_RENDER.addr) & 1) == 0);
    CHECK(xe.guc.ct.state == XE_GUC_CT_STATE_NOT_INITIALIZED && !os->ct_enabled && !os->guc_full);
    CHECK(os->vram_maps_total == 0);
    CHECK(os->guc_params[GUC_CTL_WA] == 0 && os->guc_params[GUC_CTL_FEATURE] == 0);
    xe_device_remove(&xe);
    CHECK(os->dma_live == 0);

    for (run = 0; run < 3; run++) {
        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
            return;
        CHECK(xe.selftest.passed);
        CHECK(os->batches_executed == run + 1);
        xe_device_remove(&xe);
        check_clean(os, &xe);
    }
    CHECK(os->gt_resets == 0);
    mock_destroy(os);
}

/* Stopping after each new stage leaves a state that can be undone. */
static void test_level3_stop_after_each_stage(void)
{
    enum xe_stage stage;

    for (stage = XE_STAGE_GT_INIT; stage <= XE_STAGE_CONTEXT; stage++) {
        struct xe_os *os = fresh3();
        struct xe_options opt = { .stop_after = stage };
        struct xe_device xe;

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(&xe, &opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, stage))
            return;
        CHECK(os->batches_executed == 0);
        CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);
        if (stage == XE_STAGE_CONTEXT) {
            CHECK(xe.q && xe.vm && os->vram_maps_live == 1);
            CHECK(mock_registered_contexts(os) == 0);       /* built, not yet handed to the GuC */
        }
        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0);
        mock_destroy(os);
    }
}

/*
 * Many messages: both rings wrap, the small one dozens of times. A whole level 3 run goes first, so messages of
 * several lengths have been through and the ones sent here do not tile the ring: each lap ends with one that would
 * straddle its end, which the sender must pad over and start again from the beginning.
 */
static void test_ct_wraps(void)
{
    struct xe_os *os = fresh3();
    struct xe_device xe;
    u32 i, failures = 0, sent, wraps;

    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    CHECK(xe_device_probe(&xe) == 0);
    if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
        return;
    CHECK(xe.guc.ct.h2g.info.tail % 4 != 0);            /* or the point above is lost */
    sent = (u32)os->ct_tlb_invalidations;
    wraps = (u32)os->ct_h2g_wraps;
    CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);
    for (i = 0; i < 12000; i++)
        failures += xe_gt_tlb_invalidation_guc(&xe) != 0;
    CHECK(failures == 0);
    CHECK((u32)os->ct_tlb_invalidations == sent + 12000);
    CHECK((u32)os->ct_h2g_wraps > wraps + 40 && os->ct_g2h_wraps >= 1);
    CHECK(!os->ct_broken && os->ct_fail_reason == NULL && os->ct_refusals == 0);
    CHECK(xe.guc.ct.g2h_outstanding == 0);
    CHECK(xe.guc.ct.g2h.info.space == 32768 - 1 - 16384);
    CHECK(xe.guc.ct.g2h.desc->head == xe.guc.ct.g2h.desc->tail);
    CHECK(xe.guc.ct.h2g.desc->head == xe.guc.ct.h2g.desc->tail);
    CHECK(xe.guc.ct.h2g.desc->status == 0 && xe.guc.ct.g2h.desc->status == 0);
    CHECK(xe.guc.tlb_seqno == sent + 12001 && xe.guc.tlb_seqno_recv == sent + 12000);
    CHECK(os->errors_logged == 0);
    CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* Requests with replies, and what the GuC refuses. */
static void test_ct_requests(void)
{
    struct xe_os *os = fresh3();
    struct xe_options opt = { .stop_after = XE_STAGE_GUC_CT };
    struct xe_device xe;
    u32 tlb[3] = { XE_GUC_ACTION_TLB_INVALIDATION, 77, 3 | (1u << 31) };
    const u32 unknown[2] = { 0x7777, 1 };
    const u32 enable_unregistered[3] = { XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET, 2, GUC_CONTEXT_ENABLE };
    const u32 submit_unregistered[2] = { XE_GUC_ACTION_SCHED_CONTEXT, 2 };
    const u32 dereg_unregistered[2] = { XE_GUC_ACTION_DEREGISTER_CONTEXT, 2 };
    u32 response[GUC_CTB_MAX_DWORDS];
    u32 before;

    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    xe_device_set_options(&xe, &opt);
    CHECK(xe_device_probe(&xe) == 0);
    if (!brought_up(os, &xe, XE_STAGE_GUC_CT))
        return;
    CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);

    /* a request the GuC answers: the reply's data, then the reply itself, then after being told to retry */
    CHECK(xe_guc_ct_send_recv(&xe, tlb, 3, NULL) == 0);
    CHECK(xe_guc_ct_send_recv(&xe, tlb, 3, response) == 1);
    CHECK(FIELD_GET(GUC_HXG_MSG_0_TYPE, response[0]) == GUC_HXG_TYPE_RESPONSE_SUCCESS);
    os->ct_retry_once = true;
    CHECK(xe_guc_ct_send_recv(&xe, tlb, 3, NULL) == 0);
    CHECK(!os->ct_retry_once);
    CHECK(xe.guc.ct.fence == NULL && xe.guc.ct.g2h_outstanding == 0);
    CHECK(xe_guc_ct_receive(&xe) == 0);

    /* one it does not know: the failure comes back to the caller, the channel stays up */
    CHECK(xe_guc_ct_send_recv(&xe, unknown, 2, NULL) == -XE_EIO);
    CHECK(xe.guc.ct.last_error == 0x10);
    CHECK(xe_guc_ct_enabled(&xe) && !xe.guc.ct.g2h.info.broken && xe.guc.ct.fast_req_failures == 0);
    CHECK(xe.guc.ct.g2h.info.space == 32768 - 1 - 16384);

    /* a context the GuC was never told about: enabling it, submitting it and deregistering it are all refused */
    before = (u32)os->ct_refusals;
    CHECK(xe_guc_ct_send(&xe, enable_unregistered, 3, 0, 0) == 0);
    CHECK(xe_guc_ct_receive(&xe) == -XE_EPROTO);
    CHECK(xe.guc.ct.fast_req_failures == 1 && xe.guc.ct.last_error == 0x50);
    CHECK(xe_guc_ct_send(&xe, submit_unregistered, 2, 0, 0) == 0);
    CHECK(xe_guc_ct_receive(&xe) == -XE_EPROTO);
    CHECK(xe.guc.ct.fast_req_failures == 2 && xe.guc.ct.last_error == 0x60);
    CHECK(xe_guc_ct_send(&xe, dereg_unregistered, 2, 0, 0) == 0);
    CHECK(xe_guc_ct_receive(&xe) == -XE_EPROTO);
    CHECK(xe.guc.ct.fast_req_failures == 3 && xe.guc.ct.last_error == 0x70);
    CHECK((u32)os->ct_refusals == before + 3);
    CHECK(os->contexts_run == 0 && os->batches_executed == 0);

    /* the driver's own guard: a queue is not submitted before it is registered, and nothing is sent for it */
    before = xe.guc.ct.h2g_sent;
    CHECK(xe_exec_queue_create(&xe, &xe.gt.hw_engines[XE_HW_ENGINE_RCS0], NULL, EXEC_QUEUE_FLAG_KERNEL, &xe.q) == 0);
    if (xe.q) {
        CHECK(xe_guc_submit_exec_queue(&xe, xe.q) == -XE_EINVAL);
        CHECK(xe.guc.ct.h2g_sent == before && xe.guc.ct.fast_req_failures == 3);
        xe_exec_queue_destroy(&xe, xe.q);
        xe.q = NULL;
    }

    /* bad arguments never reach the ring */
    before = xe.guc.ct.h2g_sent;
    CHECK(xe_guc_ct_send(&xe, tlb, 0, 0, 0) == -XE_EINVAL);
    CHECK(xe_guc_ct_send(&xe, tlb, 3, 3, 0) == -XE_EINVAL);
    CHECK(xe_guc_ct_send(&xe, tlb, 3, 0, 1) == -XE_EINVAL);
    CHECK(xe.guc.ct.h2g_sent == before);

    CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);
    os->errors_logged = 0;
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

static void expect_stop3(struct xe_os *os, const struct xe_options *opt, enum xe_stage failed, int error)
{
    struct xe_device xe;
    int ret;

    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    if (opt)
        xe_device_set_options(&xe, opt);
    ret = xe_device_probe(&xe);
    CHECK(ret == error);
    CHECK(xe.failed == failed);
    CHECK(xe.error == error);
    CHECK(os->errors_logged > 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);
    if (ret != error || xe.failed != failed)
        printf("    stopped at %s with %d, expected %s with %d%s%s\n", xe_stage_name(xe.failed), ret,
               xe_stage_name(failed), error, os->guc_fail_reason ? "; model GuC: " : "",
               os->guc_fail_reason ? os->guc_fail_reason : "");
    xe_device_remove(&xe);
    check_clean(os, &xe);
}

static void test_level3_failures(void)
{
    struct xe_os *os;
    int n;

    os = fresh3();                                  /* the firmware rejects the full ADS */
    os->fail_full_load = true;
    expect_stop3(os, NULL, XE_STAGE_GUC_SUBMISSION, -XE_EIO);
    CHECK(os->guc_boots == 2 && !os->ct_enabled);
    mock_destroy(os);

    os = fresh3();                                  /* a fuse the driver must not ignore: no enhancer at all */
    mock_poke32(os, 0x9140, 0x00000005);
    {
        struct xe_device xe;

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        CHECK(xe_device_probe(&xe) == 0);           /* the ADS matches whatever the fuses say */
        CHECK(xe_hw_engine_mask_per_class(&xe, XE_ENGINE_CLASS_VIDEO_ENHANCE) == 0);
        CHECK(xe.guc.ads_layout.golden_lrc_size == (14 + 2 + 2 + 14) * 4096u);
        xe_device_remove(&xe);
        check_clean(os, &xe);
    }
    mock_destroy(os);

    os = fresh3();                                  /* the GuC refuses to enable the buffer channel */
    os->ct_reject_control = true;
    expect_stop3(os, NULL, XE_STAGE_GUC_CT, -XE_ENXIO);
    mock_destroy(os);

    os = fresh3();                                  /* the channel is enabled but nothing ever comes back */
    os->ct_drop_replies = true;
    expect_stop3(os, NULL, XE_STAGE_GUC_CT, -XE_ETIMEDOUT);
    mock_destroy(os);

    os = fresh3();                                  /* a message in the G2H ring that is not the GuC's */
    os->ct_corrupt_g2h = true;
    expect_stop3(os, NULL, XE_STAGE_GUC_CT, -XE_EPROTO);
    mock_destroy(os);

    os = fresh3();                                  /* the render well does not wake */
    os->render_forcewake_dead = true;
    expect_stop3(os, NULL, XE_STAGE_ENGINE, -XE_ETIMEDOUT);
    CHECK(mock_peek32(os, 0x229c) == 0);            /* and the engine was not touched */
    mock_destroy(os);

    for (n = 3; n <= 8; n++) {                      /* out of memory at each allocation from level 3's first on */
        static const enum xe_stage where[] = { XE_STAGE_WOPCM, XE_STAGE_HWCONFIG, XE_STAGE_ENGINE, XE_STAGE_CONTEXT,
                                               XE_STAGE_CONTEXT, XE_STAGE_CONTEXT };

        os = fresh3();
        os->dma_fail_after = n;     /* 3: channel, 4: hwconfig, 5: status page, 6: batch, 7: target, 8: context */
        expect_stop3(os, NULL, where[n - 3], -XE_ENOMEM);
        CHECK(os->batches_executed == 0);
        mock_destroy(os);
    }

    os = fresh3();                                  /* BAR 2 cannot be mapped */
    os->vram_map_fail = true;
    expect_stop3(os, NULL, XE_STAGE_CONTEXT, -XE_ENOMEM);
    mock_destroy(os);

    os = fresh3();                                  /* the GuC refuses the context */
    os->guc_refuse_register = true;
    expect_stop3(os, NULL, XE_STAGE_FIRST_BATCH, -XE_EPROTO);
    CHECK(os->batches_executed == 0);
    CHECK(os->gt_resets == 1);                      /* it would not confirm a clean release either */
    mock_destroy(os);

    os = fresh3();                                  /* the engine never runs the context; the GuC still answers */
    os->engine_hang = true;
    expect_stop3(os, NULL, XE_STAGE_FIRST_BATCH, -XE_ETIMEDOUT);
    CHECK(os->contexts_registered == 1 && os->contexts_deregistered == 1 && os->batches_executed == 0);
    CHECK(os->gt_resets == 0);                      /* scheduling off and deregister were confirmed */
    mock_destroy(os);
}

/* The entry for addr in the table at `level` of an address space, to break it behind the driver's back. */
static u64 *pte_ptr(struct xe_vm *vm, u64 addr, unsigned int level)
{
    struct xe_pt *pt = vm->root;

    while (pt->level > level)
        pt = pt->children[xe_pt_index(addr, pt->level)];
    return &pt->cpu[xe_pt_index(addr, level)];
}

/* Faults that need the bring-up paused between building the context and running it. */
static struct xe_os *up_to_context(struct xe_device *xe, unsigned int ggtt_batch)
{
    struct xe_os *os = fresh3();
    struct xe_options opt = { .stop_after = XE_STAGE_CONTEXT, .ggtt_batch = ggtt_batch };

    xe_device_init(xe, os, XE_LEVEL_BATCH);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    return brought_up(os, xe, XE_STAGE_CONTEXT) ? os : NULL;
}

static void finish_broken(struct xe_os *os, struct xe_device *xe, int error, int gt_resets)
{
    CHECK(xe_gt_first_batch(xe) == error);
    CHECK(!xe->selftest.passed);
    CHECK(os->errors_logged > 0);
    CHECK(!xe->q);                                  /* a failed batch's context is not left on the card */
    CHECK(os->gt_resets == gt_resets);
    xe_device_remove(xe);
    check_clean(os, xe);
    mock_destroy(os);
}

static void test_level3_broken_contexts(void)
{
    struct xe_device xe;
    struct xe_os *os;
    u64 *pt, saved;

    os = up_to_context(&xe, 0);                     /* sanity: paused and resumed, it works */
    if (!os)
        return;
    CHECK(xe_gt_first_batch(&xe) == 0 && xe.selftest.passed);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    os = up_to_context(&xe, 0);                     /* the target's page-table entry is not present */
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.selftest.target_addr, 0) = 0;
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 0);                     /* it points at the wrong page: the batch's own */
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.selftest.target_addr, 0) = *pte_ptr(xe.vm, xe.selftest.batch_addr, 0);
    finish_broken(os, &xe, -XE_ETIMEDOUT, 0);

    os = up_to_context(&xe, 0);                     /* the batch's entry is read-only: fine, it is only read */
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.selftest.batch_addr, 0) &= ~XE_PAGE_RW;
    CHECK(xe_gt_first_batch(&xe) == 0 && xe.selftest.passed);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    os = up_to_context(&xe, 0);                     /* the target's is read-only: a fault */
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.selftest.target_addr, 0) &= ~XE_PAGE_RW;
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 0);                     /* a directory entry that names system memory, not video memory */
    if (!os)
        return;
    pt = pte_ptr(xe.vm, xe.selftest.batch_addr, 2);
    saved = *pt;
    *pt = xe.selftest.batch->dma.pages[0] | (saved & 0xfff);
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 0);                     /* the root is not in the context image */
    if (!os)
        return;
    xe_lrc_write_ctx_reg(&xe.q->lrc, CTX_PDP0_LDW, 0);
    xe_lrc_write_ctx_reg(&xe.q->lrc, CTX_PDP0_UDW, 0);
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 0);                     /* the image would have the engine restore state it lacks */
    if (!os)
        return;
    xe_lrc_write_ctx_reg(&xe.q->lrc, CTX_CONTEXT_CONTROL, 0);
    finish_broken(os, &xe, -XE_ETIMEDOUT, 0);

    os = up_to_context(&xe, 0);                     /* the ring registers describe no ring */
    if (!os)
        return;
    xe_lrc_write_ctx_reg(&xe.q->lrc, CTX_RING_CTL, 0);
    finish_broken(os, &xe, -XE_ETIMEDOUT, 0);

    os = up_to_context(&xe, 0);                     /* the engine was taken out of execlist mode meanwhile */
    if (!os)
        return;
    mock_poke32(os, 0x229c, 0);
    finish_broken(os, &xe, -XE_ETIMEDOUT, 0);

    os = up_to_context(&xe, 0);                     /* the batch holds a command the engine does not have */
    if (!os)
        return;
    ((u32 *)xe.selftest.batch->vaddr)[0] = 0x7fffffff;
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 1);                     /* global GTT mode: the target's GTT entry is gone */
    if (!os)
        return;
    mock_poke_pte(os, xe.selftest.target->ggtt, 0);
    finish_broken(os, &xe, -XE_EIO, 0);

    os = up_to_context(&xe, 0);                     /* the GuC dies right after taking the context */
    if (!os)
        return;
    os->engine_hang = true;
    xe.opt.batch_timeout_ms = 50;
    CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);
    CHECK(xe_guc_submit_register(&xe, xe.q) == 0);
    CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);
    os->ct_drop_replies = true;
    xe_device_remove(&xe);                          /* nothing confirms the release: the GT is reset instead */
    CHECK(os->errors_logged > 0);
    CHECK(os->gt_resets == 1);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* The pieces that can be checked without a card at all. */
static void test_level3_pure_functions(void)
{
    struct xe_os *os = fresh3();
    struct xe_guc_ads_layout l;
    struct xe_device xe;
    struct xe_reg_sr sr;
    struct xe_reg_sr_entry e;
    struct xe_lrc lrc;
    u32 priv = 0, i;
    const u32 *regs;

    /* page-table indices and entries */
    CHECK(xe_pt_index(XE_VM_SELFTEST_BASE, 3) == 1 && xe_pt_index(XE_VM_SELFTEST_BASE, 2) == 2 &&
          xe_pt_index(XE_VM_SELFTEST_BASE, 1) == 3 && xe_pt_index(XE_VM_SELFTEST_BASE, 0) == 0);
    CHECK(xe_pt_index(XE_VM_SELFTEST_BASE + 5 * 4096, 0) == 5);
    CHECK(xe_pt_index(0x0000ffffffffffffull, 3) == 511 && xe_pt_index(0x0000ffffffffffffull, 0) == 511);
    CHECK(xe_pte_encode_addr(0x234567000ull, 0, 0, false, 0) == (0x234567000ull | 3));
    CHECK(xe_pte_encode_addr(0x234567000ull, 0, 0, true, 0) == (0x234567000ull | 3 | BIT_ULL(11)));
    CHECK(xe_pte_encode_addr(0x40000000ull, 3, 0, false, 0) == (0x40000000ull | 3 | BIT_ULL(3) | BIT_ULL(4)));
    CHECK(xe_pte_encode_addr(0x200000ull, 0, 1, true, 0) == (0x200000ull | 3 | BIT_ULL(7) | BIT_ULL(11)));
    CHECK(xe_pte_encode_addr(0x40000000ull, 0, 2, true, 0) == (0x40000000ull | 3 | BIT_ULL(7) | BIT_ULL(11)));
    CHECK(xe_pte_encode_addr(0x10000ull, 0, 0, true, XE_PTE_PS64) == (0x10000ull | 3 | BIT_ULL(8) | BIT_ULL(11)));
    CHECK(xe_pte_encode_addr(0x10000ull, 0, 0, true, ~0ull) == (0x10000ull | 3 | BIT_ULL(8) | BIT_ULL(11)));
    CHECK(xe_pde_encode_addr(0xfe00000ull, 0) == (0xfe00000ull | 3));

    /* ADS layout: the minimal one, and that the lists push the private data down */
    CHECK(xe_guc_ads_layout(0x23000, &priv) == priv + 0x23000);
    xe_guc_ads_layout_for(40 * 16, 34 * 4096, 0x23000, &l);
    CHECK(l.golden_lrc_offset % 4096 == 0 && l.golden_lrc_size == 34 * 4096);
    CHECK(l.waklv_offset == l.golden_lrc_offset + 34 * 4096 && l.capture_offset == l.waklv_offset + 4096);
    CHECK(l.private_data_offset == l.capture_offset + 4096 && l.total == l.private_data_offset + 0x23000);
    CHECK(l.total <= xe_guc_ads_layout(0x23000, NULL) + XE_GUC_ADS_MAX_GOLDEN_LRC_SIZE);
    CHECK(xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER) == 14 * 4096 && xe_gt_lrc_size(XE_ENGINE_CLASS_COPY) == 2 * 4096);
    CHECK(xe_lrc_skip_size() == 4096 + 96 * 4);

    /* save/restore lists: sorted by address, merged per register, conflicts refused */
    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    memset(&sr, 0, sizeof(sr));
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x3000), .clr_bits = 1, .set_bits = 1, .read_mask = 1 };
    CHECK(xe_reg_sr_add(&xe, &sr, &e) == 0);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x2000), .clr_bits = 2, .set_bits = 2, .read_mask = 2 };
    CHECK(xe_reg_sr_add(&xe, &sr, &e) == 0);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x3000), .clr_bits = 4, .set_bits = 0, .read_mask = 4 };
    CHECK(xe_reg_sr_add(&xe, &sr, &e) == 0);
    CHECK(sr.count == 2 && sr.entry[0].reg.addr == 0x2000 && sr.entry[1].reg.addr == 0x3000);
    CHECK(sr.entry[1].clr_bits == 5 && sr.entry[1].set_bits == 1 && sr.entry[1].read_mask == 5);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x3000), .clr_bits = 1, .set_bits = 0, .read_mask = 1 };
    CHECK(xe_reg_sr_add(&xe, &sr, &e) == -XE_EINVAL && sr.errors == 1 && sr.count == 2);
    for (i = 0; i < XE_REG_SR_MAX - 2; i++) {
        e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x4000 + 4 * i), .clr_bits = 1, .set_bits = 1 };
        CHECK(xe_reg_sr_add(&xe, &sr, &e) == 0);
    }
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x9000), .clr_bits = 1, .set_bits = 1 };
    CHECK(xe_reg_sr_add(&xe, &sr, &e) == -XE_ENOMEM && sr.count == XE_REG_SR_MAX);
    os->errors_logged = 0;

    /* the context image: the registers the hardware loads are where the layout header says they are */
    {
        struct xe_options opt = { .stop_after = XE_STAGE_ENGINE };

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(&xe, &opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_ENGINE))
            return;
    }
    {
        struct xe_hw_engine other = { .name = "other", .class = XE_ENGINE_CLASS_OTHER };

        CHECK(xe_lrc_init(&xe, &lrc, &other, NULL, SZ_16K) == -XE_EINVAL);
    }
    CHECK(xe_lrc_init(&xe, &lrc, &xe.gt.hw_engines[XE_HW_ENGINE_RCS0], NULL, 3000) == -XE_EINVAL);
    CHECK(xe_lrc_init(&xe, &lrc, &xe.gt.hw_engines[XE_HW_ENGINE_RCS0], NULL, SZ_16K) == 0);
    if (!lrc.bo.cpu) {
        xe_device_remove(&xe);
        mock_destroy(os);
        return;
    }
    regs = (const u32 *)((const u8 *)lrc.bo.cpu + xe_lrc_regs_offset(&lrc));
    CHECK(lrc.size == SZ_16K + 14 * 4096 && lrc.bo.npages == 18);
    CHECK(regs[0] == 0 && regs[1] == (0x11000000u | BIT(19) | BIT(12) | 29));     /* 15 registers, posted */
    CHECK(regs[CTX_CONTEXT_CONTROL - 1] == 0x2244 && regs[CTX_CONTEXT_CONTROL] == 0x00090009);
    CHECK(regs[CTX_RING_HEAD - 1] == 0x2034 && regs[CTX_RING_HEAD] == 0);
    CHECK(regs[CTX_RING_TAIL - 1] == 0x2030 && regs[CTX_RING_TAIL] == 0);
    CHECK(regs[CTX_RING_START - 1] == 0x2038 && regs[CTX_RING_START] == lrc.ggtt);
    CHECK(regs[CTX_RING_CTL - 1] == 0x203c && regs[CTX_RING_CTL] == (0x3000 | 1));
    CHECK(regs[CTX_TIMESTAMP - 1] == 0x23a8);
    CHECK(regs[CTX_PDP0_UDW - 1] == 0x2274 && regs[CTX_PDP0_LDW - 1] == 0x2270);
    CHECK(regs[CTX_PDP0_UDW] == 0 && regs[CTX_PDP0_LDW] == 0);                      /* no VM */
    CHECK(regs[0x34] == (0x11000000u | BIT(19) | BIT(12) | 5) && regs[0x35] == 0x21b0);
    CHECK(regs[0x41] == (0x11000000u | BIT(19) | 1) && regs[0x42] == 0x20c8);
    CHECK(regs[0x44] == (0x05000000u | 1));                                         /* end of the list */
    CHECK(regs[0x71] == (0x100u << 16));                                            /* ring not stopped */
    CHECK(xe_lrc_descriptor(&lrc) == (1 | (3 << 3) | (u64)(lrc.ggtt + SZ_16K)));
    CHECK(lrc.ring.tail == 8 && ((const u32 *)lrc.bo.cpu)[0] == (0x04000000u | 1) && ((const u32 *)lrc.bo.cpu)[1] == 0);

    /* the ring wraps, and pads to 8 bytes */
    {
        u32 words[5] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444, 0x55555555 };
        const u32 *ring = lrc.bo.cpu;

        lrc.ring.tail = SZ_16K - 8;
        xe_lrc_write_ring(&lrc, words, sizeof(words));
        CHECK(ring[SZ_16K / 4 - 2] == 0x11111111 && ring[SZ_16K / 4 - 1] == 0x22222222);
        CHECK(ring[0] == 0x33333333 && ring[1] == 0x44444444 && ring[2] == 0x55555555 && ring[3] == 0);
        CHECK(lrc.ring.tail == 16);
        xe_lrc_set_ring_tail(&lrc, lrc.ring.tail);
        CHECK(xe_lrc_read_ctx_reg(&lrc, CTX_RING_TAIL) == 16);
    }
    xe_lrc_finish(&xe, &lrc);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* steering follows the fuses: memory slices 2 and 3 only, the first DSS in the last quarter */
    os = fresh3();
    mock_poke32(os, MIRROR_FUSE3.addr, 0xc);
    mock_poke32(os, 0x913c, 0x0f000000);
    mock_poke32(os, 0x9144, 0xff000000);
    {
        struct xe_options opt = { .stop_after = XE_STAGE_ENGINE };

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(&xe, &opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_ENGINE))
            return;
    }
    CHECK(xe.gt.steering[XE_STEER_MSLICE].group == 2 && xe.gt.steering[XE_STEER_LNCF].group == 4);
    CHECK(xe.gt.steering[XE_STEER_L3BANK].group == 4 && xe.gt.steering[XE_STEER_L3BANK].instance == 0);
    CHECK(xe.gt.steering[XE_STEER_DSS].group == 6 && xe.gt.steering[XE_STEER_DSS].instance == 0);
    CHECK(xe_hw_engine_mask_per_class(&xe, XE_ENGINE_CLASS_COMPUTE) == 0x8);        /* only ccs3 has a DSS */
    CHECK(xe.gt.hw_engines[XE_HW_ENGINE_CCS3].logical_instance == 0);
    CHECK(!xe_gt_ccs_mode_enabled(&xe));
    CHECK(mock_peek32(os, 0xe7c8) == (0x100u | BIT(30)));       /* read and written through the right copy */
    CHECK(os->mcr_terminated_reads == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* a hwconfig table that does give both counts decides the group size */
    os = fresh();                                               /* the model's default: 1 slice, 32 subslices */
    mock_poke32(os, 0x913c, 0xffffffff);
    {
        struct xe_options opt = { .stop_after = XE_STAGE_GT_INIT };

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(&xe, &opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_GT_INIT))
            return;
    }
    CHECK(xe.gt.dss_per_grp == 32);
    xe_device_remove(&xe);
    mock_destroy(os);
}

/* Level 3 with Intel's actual image: its private data size decides where everything in the full ADS lands. */
static void test_real_firmware_level3(const char *path)
{
    FILE *f = fopen(path, "rb");
    struct xe_os *os;
    struct xe_device xe;
    void *data;
    long len;

    if (!f) {
        printf("    (skipped: %s not present)\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)len);
    CHECK(fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);

    os = mock_create();
    os->verbose = g_verbose;
    mock_set_hwconfig(os, a750_hwconfig, ARRAY_SIZE(a750_hwconfig));
    mock_set_firmware(os, data, (size_t)len);
    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    CHECK(xe_device_probe(&xe) == 0);
    if (brought_up(os, &xe, XE_STAGE_FIRST_BATCH)) {
        CHECK(xe.selftest.passed);
        printf("    full ADS with this image: %u bytes of %u allocated, private data at +%u\n", xe.guc.ads_layout.total,
               xe.guc.ads.npages * 4096u, xe.guc.ads_layout.private_data_offset);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        mock_destroy(os);
    }
    free(data);
}

/* --- level 4: memory ---------------------------------------------------------------------------------------- */

/* A device brought up far enough for the memory code (the display is read out), with nothing of level 3 running. */
static struct xe_os *up_for_memory(struct xe_device *xe, u64 bar2)
{
    struct xe_os *os = fresh3();

    if (bar2)
        os->bar_len[2] = bar2;
    xe_device_init(xe, os, XE_LEVEL_GUC);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_HWCONFIG))
        return NULL;
    CHECK(xe_ttm_vram_mgr_init(xe) == 0);
    return os;
}

static u32 lcg(u32 *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static void test_vram_manager(void)
{
    struct xe_device xe;
    struct xe_os *os = up_for_memory(&xe, 256ull * SZ_1M);
    struct xe_vram_mgr *m = &xe.vram_mgr;
    const u64 usable = 8ull * SZ_1G - 96ull * SZ_1M, visible = 256ull * SZ_1M;
    const u64 fb_reserved = 32ull * SZ_1M;      /* 7.9 MiB of plane rounded to 8, and 16 MiB of margin: 24, and so
                                                 * the 32 every screen has at least (arcxe_display_boot_fb_keep) */
    struct { u64 at, size; bool vis; } live[160];
    u64 a, b, c, avail0, vis0;
    u32 nlive = 0, rng = 12345, i, j, nfree0;
    int errors;

    if (!os)
        return;

    /* as set up: everything but the firmware's framebuffer, which sits at the bottom of the reachable part */
    CHECK(m->ready && xe_ttm_vram_mgr_check(&xe));
    CHECK(m->size == usable && m->visible_size == visible);
    CHECK(m->reserved == fb_reserved && m->avail == usable - fb_reserved);
    CHECK(m->visible_avail == visible - fb_reserved);
    CHECK(m->nfree == 1 && m->free[0].start == fb_reserved);
    CHECK(xe_ttm_vram_mgr_init(&xe) == 0 && m->nfree == 1);     /* a second init changes nothing */
    avail0 = m->avail;
    vis0 = m->visible_avail;
    nfree0 = m->nfree;

    /* placement: top down; what the CPU must reach, below the end of BAR 2 */
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K, SZ_64K, 0, &a) == 0 && a == usable - SZ_64K);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &b) == 0 && b == visible - SZ_64K);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_2M, SZ_2M, 0, &c) == 0 && c == usable - SZ_2M - SZ_2M);
    CHECK(m->live == 3 && m->avail == avail0 - 2 * SZ_64K - SZ_2M && m->visible_avail == vis0 - SZ_64K);
    CHECK(xe_ttm_vram_mgr_check(&xe));

    /* bad requests change nothing */
    CHECK(xe_ttm_vram_mgr_alloc(&xe, 0, SZ_64K, 0, &a) == -XE_EINVAL);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K + 1, SZ_64K, 0, &a) == -XE_EINVAL);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K, 3 * SZ_4K, 0, &a) == -XE_EINVAL);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K, SZ_1K, 0, &a) == -XE_EINVAL);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, 16ull * SZ_1G, SZ_64K, 0, &a) == -XE_ENOSPC);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, visible, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &a) == -XE_ENOSPC);
    CHECK(m->live == 3 && xe_ttm_vram_mgr_check(&xe));

    /* freeing: in the middle first, then its neighbours; the list is one range again */
    xe_ttm_vram_mgr_free(&xe, usable - SZ_64K, SZ_64K);
    xe_ttm_vram_mgr_free(&xe, b, SZ_64K);
    xe_ttm_vram_mgr_free(&xe, c, SZ_2M);
    CHECK(m->live == 0 && m->avail == avail0 && m->visible_avail == vis0 && m->nfree == nfree0);
    CHECK(xe_ttm_vram_mgr_check(&xe));

    /* freeing twice, or what was never handed out, is refused and reported */
    errors = os->errors_logged;
    xe_ttm_vram_mgr_free(&xe, c, SZ_2M);
    CHECK(os->errors_logged == errors + 1 && m->avail == avail0);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_2M, SZ_2M, 0, &c) == 0);
    xe_ttm_vram_mgr_free(&xe, 0, SZ_64K);                           /* the firmware's framebuffer */
    xe_ttm_vram_mgr_free(&xe, fb_reserved - SZ_64K, 2 * SZ_64K);    /* its last piece and what follows */
    xe_ttm_vram_mgr_free(&xe, usable, SZ_64K);                      /* beyond the end */
    xe_ttm_vram_mgr_free(&xe, c - SZ_64K, SZ_2M);                   /* starting in what is free */
    CHECK(os->errors_logged == errors + 5 && m->live == 1 && xe_ttm_vram_mgr_check(&xe));
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_64K, SZ_64K, 0, &a) == 0 && a == c - SZ_64K);
    xe_ttm_vram_mgr_free(&xe, c, SZ_2M);
    xe_ttm_vram_mgr_free(&xe, a, 2 * SZ_64K);                       /* ending in what is free */
    CHECK(os->errors_logged == errors + 6 && m->live == 1 && xe_ttm_vram_mgr_check(&xe));
    xe_ttm_vram_mgr_free(&xe, a, SZ_64K);
    CHECK(m->live == 0 && m->avail == avail0 && m->nfree == nfree0 && xe_ttm_vram_mgr_check(&xe));
    os->errors_logged = errors;

    /* the reachable part fills up; what need not be reached still fits, and takes the reachable part last */
    for (i = 0; i < 28; i++)
        CHECK(xe_ttm_vram_mgr_alloc(&xe, 8 * SZ_1M, SZ_2M, XE_VRAM_ALLOC_VISIBLE, &live[i].at) == 0);
    CHECK(m->visible_avail == 0);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_4K, SZ_4K, XE_VRAM_ALLOC_VISIBLE, &a) == -XE_ENOSPC);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_4K, SZ_4K, 0, &a) == 0 && a >= visible);
    xe_ttm_vram_mgr_free(&xe, a, SZ_4K);
    for (i = 0; i < 28; i++)
        xe_ttm_vram_mgr_free(&xe, live[i].at, 8 * SZ_1M);
    for (i = 0; i < 6; i++)
        CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_1G, SZ_1G, 0, &live[i].at) == 0 && live[i].at == (6ull - i) * SZ_1G);
    /* what is left is two pieces, both under 1 GiB */
    CHECK(xe_ttm_vram_mgr_alloc(&xe, SZ_1G, SZ_64K, 0, &a) == -XE_ENOSPC);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, 928ull * SZ_1M, SZ_64K, 0, &a) == 0 && a == 7ull * SZ_1G);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, 768ull * SZ_1M, SZ_64K, 0, &b) == 0 && b == visible);
    /* nothing is left beyond BAR 2: what need not be reachable is now placed where it is */
    CHECK(m->avail == m->visible_avail);
    CHECK(xe_ttm_vram_mgr_alloc(&xe, 64 * SZ_1M, SZ_64K, 0, &c) == 0 && c == visible - 64 * SZ_1M);
    xe_ttm_vram_mgr_free(&xe, a, 928ull * SZ_1M);
    xe_ttm_vram_mgr_free(&xe, b, 768ull * SZ_1M);
    xe_ttm_vram_mgr_free(&xe, c, 64 * SZ_1M);
    for (i = 0; i < 6; i++)
        xe_ttm_vram_mgr_free(&xe, live[i].at, SZ_1G);
    CHECK(m->live == 0 && m->avail == avail0 && m->visible_avail == vis0 && m->nfree == nfree0);

    /* many allocations and frees in no order: never two in the same place, never in the framebuffer */
    for (i = 0; i < 6000; i++) {
        const u32 r = lcg(&rng);

        if (nlive < ARRAY_SIZE(live) && (r & 3)) {
            static const u64 sizes[] = { SZ_4K, SZ_64K, SZ_64K, 3 * SZ_64K, SZ_1M, SZ_2M, 5 * SZ_1M, 32 * SZ_1M };
            static const u64 aligns[] = { SZ_4K, SZ_64K, SZ_2M };
            const u64 size = sizes[(r >> 2) % ARRAY_SIZE(sizes)], align = aligns[(r >> 6) % ARRAY_SIZE(aligns)];
            const bool vis = (r >> 9) & 1;
            u64 at = 0;
            const int ret = xe_ttm_vram_mgr_alloc(&xe, size, align, vis ? XE_VRAM_ALLOC_VISIBLE : 0, &at);

            if (ret) {
                CHECK(ret == -XE_ENOSPC && vis);        /* only the reachable part can run out here */
                continue;
            }
            if ((at & (align - 1)) || at < fb_reserved || at + size > usable || (vis && at + size > visible))
                CHECK(!"an allocation is misplaced");
            for (j = 0; j < nlive; j++)
                if (at < live[j].at + live[j].size && live[j].at < at + size)
                    CHECK(!"two allocations overlap");
            live[nlive].at = at;
            live[nlive].size = size;
            live[nlive].vis = vis;
            nlive++;
        } else if (nlive) {
            j = (r >> 2) % nlive;
            xe_ttm_vram_mgr_free(&xe, live[j].at, live[j].size);
            live[j] = live[--nlive];
        }
        if (!xe_ttm_vram_mgr_check(&xe)) {
            CHECK(!"the free list is inconsistent");
            break;
        }
    }
    CHECK(m->live == nlive);
    while (nlive) {
        nlive--;
        xe_ttm_vram_mgr_free(&xe, live[nlive].at, live[nlive].size);
    }
    CHECK(m->live == 0 && m->avail == avail0 && m->visible_avail == vis0 && m->nfree == nfree0);
    CHECK(xe_ttm_vram_mgr_check(&xe) && os->errors_logged == errors);

    /* no bookkeeping memory: the request fails and nothing is disturbed */
    {
        static u64 many[2000];
        const u32 failed_before = xe.heap_fail;

        os->heap_fail_after = os->heap_allocs;
        for (i = 0; i < ARRAY_SIZE(many); i++)
            if (xe_ttm_vram_mgr_alloc(&xe, SZ_64K, SZ_64K, 0, &many[i]))
                break;
        CHECK(i > 100 && i < ARRAY_SIZE(many) && xe.heap_fail == failed_before + 1);
        CHECK(m->live == i && xe_ttm_vram_mgr_check(&xe));
        os->heap_fail_after = -1;
        /* given back out of order: no free can need memory, since room for it was made with the allocation */
        os->heap_fail_after = os->heap_allocs;
        for (j = 0; j < i; j += 2)
            xe_ttm_vram_mgr_free(&xe, many[j], SZ_64K);
        for (j = 1; j < i; j += 2)
            xe_ttm_vram_mgr_free(&xe, many[j], SZ_64K);
        os->heap_fail_after = -1;
        CHECK(m->live == 0 && m->avail == avail0 && m->nfree == nfree0 && xe_ttm_vram_mgr_check(&xe));
        CHECK(xe.heap_fail == failed_before + 1 && os->errors_logged == errors);
        xe.heap_fail = 0;
    }

    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

static void test_buffer_objects(void)
{
    struct xe_device xe;
    struct xe_os *os = up_for_memory(&xe, 256ull * SZ_1M);
    struct xe_bo *sys, *vis, *hid, *g, *bo;
    void *cpu = NULL, *cpu2 = NULL;
    u64 avail0;
    u32 ggtt_addr;
    int errors;

    if (!os)
        return;
    avail0 = xe.vram_mgr.avail;

    /* what is refused */
    CHECK(xe_bo_create(&xe, 0, XE_BO_FLAG_SYSTEM, &bo) == -XE_EINVAL && !bo);
    CHECK(xe_bo_create(&xe, SZ_4K, 0, &bo) == -XE_EINVAL);
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_VRAM, &bo) == -XE_EINVAL);
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_VRAM | XE_BO_FLAG_GGTT, &bo) == -XE_EINVAL);
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_SYSTEM | BIT(9), &bo) == -XE_EINVAL);
    CHECK(xe_bo_create(&xe, 512ull * SZ_1M, XE_BO_FLAG_SYSTEM, &bo) == -XE_E2BIG);
    CHECK(xe_bo_create(&xe, 9ull * SZ_1G, XE_BO_FLAG_VRAM, &bo) == -XE_ENOSPC);
    CHECK(xe.bos_live == 0 && os->heap_live == 1);      /* the manager's list is all there is */

    /* sizes: whole pages of system memory, whole 64 KiB of video memory */
    CHECK(xe_bo_create(&xe, 5000, XE_BO_FLAG_SYSTEM, &sys) == 0 && sys->size == 2 * SZ_4K && sys->vaddr);
    CHECK(xe_bo_create(&xe, 5000, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &vis) == 0 && vis->size == SZ_64K);
    CHECK(xe_bo_create(&xe, SZ_2M + 1, XE_BO_FLAG_VRAM, &hid) == 0 && hid->size == SZ_2M + SZ_64K);
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &g) == 0 && g->ggtt);
    if (!sys || !vis || !hid || !g)
        return;
    CHECK(xe.bos_live == 4);
    CHECK(vis->vram_offset + vis->size <= xe.vram.cpu_visible && !(vis->vram_offset & (SZ_64K - 1)));
    CHECK(hid->vram_offset >= xe.vram.cpu_visible && !(hid->vram_offset & (SZ_2M - 1)));
    CHECK(xe_bo_cpu_visible(&xe, vis) && !xe_bo_cpu_visible(&xe, hid) && xe_bo_cpu_visible(&xe, sys));
    CHECK(mock_peek_pte(os, g->ggtt) == (g->dma.pages[0] | XE_PAGE_PRESENT));

    /* the address the card uses, and how far memory is one piece */
    CHECK(xe_bo_addr(&xe, vis, 0x3008) == vis->vram_offset + 0x3008);
    CHECK(xe_bo_addr(&xe, sys, 0x1010) == sys->dma.pages[1] + 0x10);
    CHECK(xe_bo_contig(hid, SZ_64K) == hid->size - SZ_64K && xe_bo_contig(hid, hid->size) == 0);
    CHECK(xe_bo_contig(sys, 0) == SZ_4K && xe_bo_contig(sys, 0x1800) == 0x800);     /* the model scatters pages */

    /* a CPU view: of system memory always; of video memory only where BAR 2 reaches, and one window however often */
    CHECK(xe_bo_vmap(&xe, sys, &cpu) == 0 && cpu == sys->vaddr);
    CHECK(xe_bo_vmap(&xe, hid, &cpu) == -XE_ENXIO && !cpu);
    CHECK(xe_bo_vmap(&xe, vis, &cpu) == 0 && cpu && os->vram_maps_live == 1);
    CHECK(xe_bo_vmap(&xe, vis, &cpu2) == 0 && cpu2 == cpu && os->vram_maps_live == 1);
    CHECK(*(u8 *)cpu == MOCK_VRAM_FILL);                /* video memory is not handed out zeroed */
    *(u32 *)cpu = 0x12345678;
    xe_bo_vunmap(&xe, vis);
    CHECK(os->vram_maps_live == 1);
    xe_bo_vunmap(&xe, vis);
    CHECK(os->vram_maps_live == 0 && !vis->vaddr);
    xe_bo_vunmap(&xe, vis);                             /* once too often: nothing happens */
    CHECK(xe_bo_vmap(&xe, vis, &cpu) == 0 && *(u32 *)cpu == 0x12345678);     /* what was written stays */
    xe_bo_vunmap(&xe, sys);

    /* references: the memory goes with the last one, a window still open with it */
    xe_bo_get(vis);
    xe_bo_put(&xe, vis);
    CHECK(xe.bos_live == 4 && os->vram_maps_live == 1);
    xe_bo_put(&xe, vis);
    CHECK(xe.bos_live == 3 && os->vram_maps_live == 0);
    xe_bo_put(&xe, hid);
    xe_bo_put(&xe, sys);
    ggtt_addr = g->ggtt;
    xe_bo_put(&xe, g);
    CHECK(mock_peek_pte(os, ggtt_addr) == 0);           /* the global GTT no longer points at freed memory */
    xe_bo_put(&xe, NULL);
    CHECK(xe.bos_live == 0 && xe.vram_mgr.live == 0 && xe.vram_mgr.avail == avail0 && os->dma_live == 4);

    /* no memory for the buffer's record, for its pages, or in video memory: nothing is left half made */
    os->heap_fail_after = os->heap_allocs;
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_SYSTEM, &bo) == -XE_ENOMEM && !bo);
    os->heap_fail_after = -1;
    os->dma_fail_after = os->dma_allocs;
    CHECK(xe_bo_create(&xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &bo) == -XE_ENOMEM && !bo);
    os->dma_fail_after = -1;
    errors = os->errors_logged;
    CHECK(xe.bos_live == 0 && os->heap_live == 1 && errors == 0);

    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* The entry the driver's tables hold for addr, and the level it is at. */
static u64 entry_at(struct xe_vm *vm, u64 addr, unsigned int *level)
{
    return xe_pt_lookup(vm, addr, level);
}

static void test_address_space(void)
{
    struct xe_device xe;
    struct xe_os *os = up_for_memory(&xe, 256ull * SZ_1M);
    struct xe_vm *vm = NULL;
    struct xe_bo *sys, *v64, *v2m, *vmix, *v1g;
    const u64 base = (2ull << 39) | (7ull << 30) | (3ull << 21);
    const u64 dm = XE_PPGTT_PTE_DM, ps64 = XE_PTE_PS64, null = XE_PTE_NULL;
    unsigned int level = 9, n;
    u64 e, inv_start, inv_len, root_dpa;
    u32 scratch;
    int errors;

    if (!os)
        return;
    CHECK(xe_bo_create(&xe, 3 * SZ_4K, XE_BO_FLAG_SYSTEM, &sys) == 0);
    CHECK(xe_bo_create(&xe, 2 * SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &v64) == 0);
    CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_VRAM, &v2m) == 0);
    CHECK(xe_bo_create(&xe, SZ_2M + 3 * SZ_64K, XE_BO_FLAG_VRAM, &vmix) == 0);
    CHECK(xe_bo_create(&xe, SZ_1G + SZ_2M, XE_BO_FLAG_VRAM, &v1g) == 0);
    if (!sys || !v64 || !v2m || !vmix || !v1g)
        return;

    for (scratch = 0; scratch <= 1; scratch++) {
        const u64 empty0 = scratch ? (XE_PAGE_PRESENT | XE_PAGE_RW | dm | null) : 0;
        const u32 base_tables = scratch ? 2 : 1;

        CHECK(xe_vm_create(&xe, scratch ? XE_VM_FLAG_SCRATCH_PAGE : 0, &vm) == 0 && vm);
        if (!vm)
            return;
        CHECK(vm->tables == base_tables && xe.pt_pool.tables == base_tables && xe.pt_pool.nchunks == 1);
        CHECK(xe_vm_pdp4_descriptor(vm) == (vm->root->dpa | 3));
        CHECK(vm->root->dpa + SZ_4K <= xe.vram.cpu_visible);            /* tables are where the CPU can write them */

        /* nothing mapped: an empty root entry, or one that leads to a table of null 1 GiB entries */
        e = entry_at(vm, base, &level);
        CHECK(level == 3 && e == (scratch ? (vm->scratch_pt->dpa | 3) : 0));
        if (scratch)
            CHECK(vm->scratch_pt->cpu[5] == (XE_PAGE_PRESENT | XE_PAGE_RW | dm | null | XE_PDPE_PS_1G));

        /* what is refused, without a trace */
        CHECK(xe_vm_bind(&xe, vm, base + 1, sys, 0, SZ_4K, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, SZ_4K + 1, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, 0, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, sys, 2 * SZ_4K, 2 * SZ_4K, 0) == -XE_EINVAL);       /* past the buffer's end */
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, SZ_4K, BIT(7)) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, SZ_4K, XE_VMA_NULL) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, NULL, 0, SZ_4K, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, 1ull << 48, sys, 0, SZ_4K, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, (1ull << 48) - SZ_4K, sys, 0, 2 * SZ_4K, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base + SZ_4K, v64, 0, SZ_64K, 0) == -XE_EINVAL);          /* video memory: 64 KiB */
        CHECK(xe_vm_bind(&xe, vm, base, v64, SZ_4K, SZ_64K, 0) == -XE_EINVAL);
        CHECK(xe_vm_bind(&xe, vm, base, v64, 0, SZ_4K, 0) == -XE_EINVAL);
        CHECK(xe_vm_unbind(&xe, vm, base, SZ_4K) == -XE_ENOENT);
        CHECK(vm->tables == base_tables && vm->nvmas == 0 && sys->refs == 1 && v64->refs == 1);

        /* system memory: 4 KiB entries holding the pages' bus addresses; read-only when asked */
        CHECK(xe_vm_bind(&xe, vm, base, sys, SZ_4K, 2 * SZ_4K, 0) == 0);
        CHECK(vm->tables == base_tables + 3 && vm->nvmas == 1 && sys->refs == 2 && sys->vmas == 1);
        CHECK(entry_at(vm, base, &level) == (sys->dma.pages[1] | 3) && level == 0);
        CHECK(entry_at(vm, base + SZ_4K, &level) == (sys->dma.pages[2] | 3) && level == 0);
        CHECK(entry_at(vm, base + 2 * SZ_4K, &level) == empty0 && level == 0);
        CHECK(xe_vm_bind(&xe, vm, base + SZ_64K, sys, 0, SZ_4K, XE_VMA_READ_ONLY) == 0);
        CHECK(entry_at(vm, base + SZ_64K, &level) == (sys->dma.pages[0] | XE_PAGE_PRESENT));
        CHECK(xe_vm_find_vma(vm, base + SZ_4K + 5) && xe_vm_find_vma(vm, base + SZ_4K + 5)->bo == sys);
        CHECK(!xe_vm_find_vma(vm, base + 2 * SZ_4K) && !xe_vm_find_vma(vm, base - 1));

        /* what is mapped cannot be mapped over, in whole or in part; next to it is fine */
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, SZ_4K, 0) == -XE_EBUSY);
        CHECK(xe_vm_bind(&xe, vm, base + SZ_4K, sys, 0, 2 * SZ_4K, 0) == -XE_EBUSY);
        CHECK(xe_vm_bind(&xe, vm, base - SZ_2M, v2m, 0, SZ_2M, 0) == 0);
        CHECK(xe_vm_bind(&xe, vm, base - SZ_4K, sys, 0, 2 * SZ_4K, 0) == -XE_EBUSY);
        CHECK(xe_vm_bind(&xe, vm, base - SZ_2M - SZ_4K, sys, 0, 3 * SZ_4K, 0) == -XE_EBUSY);
        CHECK(xe_vm_unbind(&xe, vm, base, SZ_4K) == -XE_ENOENT);           /* a mapping goes whole or not at all */
        CHECK(xe_vm_unbind(&xe, vm, base + SZ_4K, SZ_4K) == -XE_ENOENT);
        CHECK(vm->nvmas == 3 && sys->refs == 3 && v2m->refs == 2);
        /* and what was there is as it was */
        CHECK(entry_at(vm, base, &level) == (sys->dma.pages[1] | 3) && level == 0);
        CHECK(entry_at(vm, base + SZ_4K, &level) == (sys->dma.pages[2] | 3) && level == 0);
        CHECK(entry_at(vm, base - SZ_4K, &level) == (v2m->vram_offset | 3 | XE_PDE_PS_2M | dm) && level == 1);
        /* the tables refuse on their own account too, should the list of mappings ever be wrong */
        {
            struct xe_vma over = { .start = base, .end = base + SZ_4K, .bo = sys };
            struct xe_vma under = { .start = base - SZ_2M + SZ_4K, .end = base - SZ_2M + 2 * SZ_4K, .bo = sys };

            CHECK(xe_pt_bind(&xe, vm, &over) == -XE_EBUSY);
            CHECK(xe_pt_bind(&xe, vm, &under) == -XE_EBUSY);
            CHECK(entry_at(vm, base, &level) == (sys->dma.pages[1] | 3) && level == 0);
            CHECK(entry_at(vm, base - SZ_2M + SZ_4K, &level) == (v2m->vram_offset | 3 | XE_PDE_PS_2M | dm));
        }

        /* 2 MiB of video memory at a multiple of 2 MiB: one entry a level up, no table under it */
        e = entry_at(vm, base - SZ_2M + 0x123000, &level);
        CHECK(level == 1 && e == (v2m->vram_offset | 3 | XE_PDE_PS_2M | dm));

        /* 64 KiB units: sixteen entries each, all carrying the hint, addresses counting up */
        CHECK(xe_vm_bind(&xe, vm, base + 4 * SZ_64K, v64, 0, 2 * SZ_64K, 0) == 0);
        for (n = 0; n < 32; n++)
            if (entry_at(vm, base + 4 * SZ_64K + n * SZ_4K, &level) != (v64->vram_offset + n * SZ_4K + (3 | ps64 | dm)) ||
                level)
                break;
        CHECK(n == 32);
        CHECK(entry_at(vm, base + 6 * SZ_64K, &level) == empty0);

        /* the same 2 MiB at an address that is not a multiple of 2 MiB: 64 KiB units throughout, in two tables */
        CHECK(xe_vm_bind(&xe, vm, base + 8 * SZ_2M + SZ_64K, v2m, 0, SZ_2M, 0) == 0);
        e = entry_at(vm, base + 8 * SZ_2M + SZ_64K, &level);
        CHECK(level == 0 && e == (v2m->vram_offset | 3 | ps64 | dm));
        e = entry_at(vm, base + 9 * SZ_2M, &level);
        CHECK(level == 0 && e == ((v2m->vram_offset + SZ_2M - SZ_64K) | 3 | ps64 | dm));

        /* a buffer of 2 MiB and a bit: the 2 MiB entry, then units; and from the middle: units only */
        CHECK(xe_vm_bind(&xe, vm, base + 16 * SZ_2M, vmix, 0, vmix->size, 0) == 0);
        e = entry_at(vm, base + 16 * SZ_2M, &level);
        CHECK(level == 1 && e == (vmix->vram_offset | 3 | XE_PDE_PS_2M | dm));
        e = entry_at(vm, base + 17 * SZ_2M + 2 * SZ_64K + 0xf000, &level);
        CHECK(level == 0 && e == ((vmix->vram_offset + SZ_2M + 2 * SZ_64K + 0xf000) | 3 | ps64 | dm));
        CHECK(entry_at(vm, base + 17 * SZ_2M + 3 * SZ_64K, &level) == empty0);
        CHECK(xe_vm_bind(&xe, vm, base + 24 * SZ_2M, vmix, SZ_64K, SZ_2M, 0) == 0);
        e = entry_at(vm, base + 24 * SZ_2M, &level);
        CHECK(level == 0 && e == ((vmix->vram_offset + SZ_64K) | 3 | ps64 | dm));

        /* 1 GiB at a multiple of 1 GiB: one entry two levels up; the 2 MiB after it, one entry one level up */
        CHECK(xe_vm_bind(&xe, vm, 9ull << 30, v1g, 0, v1g->size, 0) == 0);
        e = entry_at(vm, (9ull << 30) + 0x12345000, &level);
        CHECK(level == 2 && e == (v1g->vram_offset | 3 | XE_PDPE_PS_1G | dm));
        e = entry_at(vm, 10ull << 30, &level);
        CHECK(level == 1 && e == ((v1g->vram_offset + SZ_1G) | 3 | XE_PDE_PS_2M | dm));

        /* a mapping of nothing: null entries, as large as the range allows */
        CHECK(xe_vm_bind(&xe, vm, 20ull << 30, NULL, 0, SZ_1G + SZ_2M + SZ_64K, XE_VMA_NULL) == 0);
        CHECK(entry_at(vm, 20ull << 30, &level) == (3 | null | XE_PDPE_PS_1G) && level == 2);
        CHECK(entry_at(vm, 21ull << 30, &level) == (3 | null | XE_PDE_PS_2M) && level == 1);
        CHECK(entry_at(vm, (21ull << 30) + SZ_2M + 0xf000, &level) == (3 | null | ps64) && level == 0);
        CHECK(xe_vm_bind(&xe, vm, 20ull << 30, NULL, SZ_4K, SZ_4K, XE_VMA_NULL) == -XE_EINVAL);

        CHECK(vm->ptes_2m == 4 && vm->ptes_1g == 2 && vm->ptes_4k == 3);
        CHECK(vm->ptes_64k == 2 + 32 + 3 + 32 + 1);
        /* in a space with scratch every new mapping is announced to the card; nothing is running, so nothing sent */
        CHECK(vm->invalidations == 0 && os->ct_range_invalidations == 0);

        /* unmapping: the entries are empty again, the tables that held nothing else are gone */
        CHECK(xe_vm_unbind(&xe, vm, base + 4 * SZ_64K, 2 * SZ_64K) == 0 && v64->refs == 1 && v64->vmas == 0);
        CHECK(entry_at(vm, base + 4 * SZ_64K, &level) == empty0 && level == 0);     /* the table still maps sys */
        CHECK(xe_vm_unbind(&xe, vm, base + 4 * SZ_64K, 2 * SZ_64K) == -XE_ENOENT);
        CHECK(xe_vm_unbind(&xe, vm, base, 2 * SZ_4K) == 0);
        CHECK(xe_vm_unbind(&xe, vm, base + SZ_64K, SZ_4K) == 0 && sys->refs == 1);
        e = entry_at(vm, base, &level);
        CHECK(level == 1 && e == (scratch ? (3 | dm | null | XE_PDE_PS_2M) : 0));       /* its table is gone */
        CHECK(xe_vm_unbind(&xe, vm, base - SZ_2M, SZ_2M) == 0);
        CHECK(xe_vm_unbind(&xe, vm, base + 8 * SZ_2M + SZ_64K, SZ_2M) == 0 && v2m->refs == 1);
        CHECK(xe_vm_unbind(&xe, vm, base + 16 * SZ_2M, vmix->size) == 0);
        CHECK(xe_vm_unbind(&xe, vm, base + 24 * SZ_2M, SZ_2M) == 0 && vmix->refs == 1);
        e = entry_at(vm, base, &level);
        CHECK(level == 3 && e == (scratch ? (vm->scratch_pt->dpa | 3) : 0));            /* nothing left under the root */
        CHECK(xe_vm_unbind(&xe, vm, 9ull << 30, v1g->size) == 0);
        CHECK(xe_vm_unbind(&xe, vm, 20ull << 30, SZ_1G + SZ_2M + SZ_64K) == 0);
        CHECK(vm->nvmas == 0 && vm->tables == base_tables && xe.pt_pool.tables == base_tables);

        /* the same address again, for something else */
        CHECK(xe_vm_bind(&xe, vm, base, v64, SZ_64K, SZ_64K, 0) == 0);
        CHECK(entry_at(vm, base, &level) == ((v64->vram_offset + SZ_64K) | 3 | ps64 | dm));

        /* no memory for a table, at each of the allocations a mapping needs: nothing of it stays */
        for (n = 0; n < 16; n++) {
            const u32 tables = vm->tables;
            int ret;

            os->heap_fail_after = os->heap_allocs + (int)n;
            ret = xe_vm_bind(&xe, vm, (40ull << 39) + SZ_2M - SZ_4K, sys, 0, 2 * SZ_4K, 0);
            os->heap_fail_after = -1;
            if (!ret)
                break;
            CHECK(ret == -XE_ENOMEM && vm->tables == tables && vm->nvmas == 1 && sys->refs == 1);
            e = entry_at(vm, (40ull << 39) + SZ_2M - SZ_4K, &level);
            CHECK(level == 3 && e == (scratch ? (vm->scratch_pt->dpa | 3) : 0));
        }
        if (n != 11)
            printf("    a mapping across two tables took %u allocations\n", n);
        /* the mapping's record; two tables with a list of children, two without; each table's copy of its entries */
        CHECK(n == 11);
        CHECK(vm->tables == base_tables + 3 + 4 && sys->refs == 2);     /* it straddles two lowest-level tables */

        /* system memory that happens to be one piece at the right place is mapped like video memory would be */
        {
            struct xe_bo *contig, *scattered;

            os->dma_contiguous = true;
            CHECK(xe_bo_create(&xe, SZ_2M + SZ_64K + SZ_4K, XE_BO_FLAG_SYSTEM, &contig) == 0);
            os->dma_contiguous = false;
            CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_SYSTEM, &scattered) == 0);
            if (!contig || !scattered)
                return;
            CHECK(xe_bo_contig(contig, SZ_4K) == contig->size - SZ_4K && !(contig->dma.pages[0] & (SZ_2M - 1)));
            CHECK(xe_vm_bind(&xe, vm, 50ull << 30, contig, 0, contig->size, 0) == 0);
            e = entry_at(vm, (50ull << 30) + 0x55000, &level);
            CHECK(level == 1 && e == (contig->dma.pages[0] | 3 | XE_PDE_PS_2M));            /* 2 MiB, no DM */
            e = entry_at(vm, (50ull << 30) + SZ_2M + 0x3000, &level);
            CHECK(level == 0 && e == (contig->dma.pages[512 + 3] | 3 | ps64));               /* a 64 KiB unit */
            e = entry_at(vm, (50ull << 30) + SZ_2M + SZ_64K, &level);
            CHECK(level == 0 && e == (contig->dma.pages[512 + 16] | 3));                     /* a lone page */
            CHECK(xe_vm_bind(&xe, vm, 51ull << 30, scattered, 0, scattered->size, 0) == 0);
            for (n = 0; n < 512; n++)
                if (entry_at(vm, (51ull << 30) + n * SZ_4K, &level) != (scattered->dma.pages[n] | 3) || level)
                    break;
            CHECK(n == 512);                    /* 2 MiB at a 2 MiB address, but not one piece: 4 KiB entries */
            /* the same one piece at an address that is not a multiple of 64 KiB: lone pages only */
            CHECK(xe_vm_bind(&xe, vm, (52ull << 30) + SZ_4K, contig, 0, SZ_2M, 0) == 0);
            e = entry_at(vm, (52ull << 30) + SZ_4K, &level);
            CHECK(level == 0 && e == (contig->dma.pages[0] | 3));
            /* part of it: 64 KiB and a page. The page is not a unit, however much follows it in the buffer */
            CHECK(xe_vm_bind(&xe, vm, 53ull << 30, contig, 0, SZ_64K + SZ_4K, 0) == 0);
            CHECK(entry_at(vm, 53ull << 30, &level) == (contig->dma.pages[0] | 3 | ps64));
            CHECK(entry_at(vm, (53ull << 30) + SZ_64K, &level) == (contig->dma.pages[16] | 3) && level == 0);
            CHECK(xe_vm_unbind(&xe, vm, 50ull << 30, contig->size) == 0);
            CHECK(xe_vm_unbind(&xe, vm, 51ull << 30, scattered->size) == 0);
            CHECK(xe_vm_unbind(&xe, vm, (52ull << 30) + SZ_4K, SZ_2M) == 0);
            CHECK(xe_vm_unbind(&xe, vm, 53ull << 30, SZ_64K + SZ_4K) == 0);
            xe_bo_put(&xe, contig);
            xe_bo_put(&xe, scattered);

            /* 2 MiB that starts at a multiple of 2 MiB but is one piece only for its first 64 KiB */
            os->dma_contiguous = true;
            os->dma_contig_break = 16;
            CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_SYSTEM, &contig) == 0);
            os->dma_contiguous = false;
            os->dma_contig_break = 0;
            if (!contig)
                return;
            CHECK(!(contig->dma.pages[0] & (SZ_2M - 1)) && xe_bo_contig(contig, 0) == SZ_64K);
            CHECK(xe_vm_bind(&xe, vm, 54ull << 30, contig, 0, SZ_2M, 0) == 0);
            CHECK(entry_at(vm, 54ull << 30, &level) == (contig->dma.pages[0] | 3 | ps64) && level == 0);
            CHECK(entry_at(vm, (54ull << 30) + SZ_64K, &level) == (contig->dma.pages[16] | 3) && level == 0);
            CHECK(xe_vm_unbind(&xe, vm, 54ull << 30, SZ_2M) == 0);
            xe_bo_put(&xe, contig);
        }

        /* an address space in use by a context does not go; freed, it lets go of everything still mapped */
        root_dpa = vm->root->dpa;
        vm->queues = 1;
        errors = os->errors_logged;
        CHECK(xe_vm_destroy(&xe, vm) == -XE_EBUSY && vm->root && os->errors_logged == errors + 1);
        os->errors_logged = errors;
        vm->queues = 0;
        n = (unsigned int)os->heap_live;
        CHECK(xe_vm_destroy(&xe, vm) == 0 && (unsigned int)os->heap_live < n);
        vm = NULL;
        CHECK(xe_vm_destroy(&xe, vm) == 0);
        for (n = 0; n < 512; n++)
            if (((const u64 *)(const void *)(os->vram_base + root_dpa))[n])
                break;
        CHECK(n == 512);                        /* no table is left behind in video memory */
        CHECK(sys->refs == 1 && v64->refs == 1 && v64->vmas == 0);
        CHECK(xe.pt_pool.tables == 0 && xe.pt_pool.nchunks == 0 && os->vram_maps_live == 0);
        CHECK(xe_vm_bind(&xe, vm, base, sys, 0, SZ_4K, 0) == -XE_ENODEV);
    }
    CHECK(xe.heap_fail == 2 * 11);

    /* what a range invalidation must name: a power of two, a start that is a multiple of it, never 2 to 8 MiB */
    xe_gt_tlb_invalidation_range_args(0x1000, 0x2000, &inv_start, &inv_len);
    CHECK(inv_start == 0x1000 && inv_len == SZ_4K);
    xe_gt_tlb_invalidation_range_args(0x1000, 0x3000, &inv_start, &inv_len);
    CHECK(inv_start == 0 && inv_len == SZ_16K);
    xe_gt_tlb_invalidation_range_args(0x7000, 0x9000, &inv_start, &inv_len);
    CHECK(inv_start == 0 && inv_len == SZ_64K);
    xe_gt_tlb_invalidation_range_args(base + SZ_64K, base + 2 * SZ_64K, &inv_start, &inv_len);
    CHECK(inv_start == base + SZ_64K && inv_len == SZ_64K);
    xe_gt_tlb_invalidation_range_args(base, base + SZ_2M, &inv_start, &inv_len);
    CHECK(inv_start == (base & ~((u64)SZ_16M - 1)) && inv_len == SZ_16M);
    xe_gt_tlb_invalidation_range_args(base + SZ_1M, base + 5 * SZ_1M, &inv_start, &inv_len);
    CHECK(inv_start == (base & ~((u64)SZ_16M - 1)) && inv_len == SZ_16M);
    xe_gt_tlb_invalidation_range_args(9ull << 30, (10ull << 30) + SZ_2M, &inv_start, &inv_len);
    CHECK(inv_start == (8ull << 30) && inv_len == 4ull * SZ_1G);
    {
        u32 rng = 99;

        for (n = 0; n < 4000; n++) {
            const u64 start = ((u64)lcg(&rng) << 20 | lcg(&rng)) << 12 & ((1ull << 47) - 1);
            const u64 end = start + (((u64)lcg(&rng) % (lcg(&rng) % 20000 + 1)) + 1) * SZ_4K;

            xe_gt_tlb_invalidation_range_args(start, end, &inv_start, &inv_len);
            if (inv_start > start || inv_start + inv_len < end || (inv_len & (inv_len - 1)) ||
                (inv_start & (inv_len - 1)) || inv_len < SZ_4K || (inv_len >= SZ_2M && inv_len < SZ_16M)) {
                CHECK(!"a range invalidation does not cover its range, or names what the hardware cannot take");
                break;
            }
        }
    }

    xe_bo_put(&xe, sys);
    xe_bo_put(&xe, v64);
    xe_bo_put(&xe, v2m);
    xe_bo_put(&xe, vmix);
    xe_bo_put(&xe, v1g);
    CHECK(os->errors_logged == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* The whole of level 4 on the model, as it will run on a card. */
static void check_memory_run(struct xe_os *os, struct xe_device *xe, const struct xe_options *opt)
{
    const struct xe_memtest *m = &xe->memtest;
    const bool scratch = !opt->mem_no_scratch, big = opt->mem_big_mb != 0;
    const u32 values = 10 + (big ? 2 : 0) + (scratch ? 3 : 0) + 3 + (scratch ? 1 : 0);
    const int ring_stores = opt->simple_ring ? 2 : 1, ring_copies = opt->simple_ring ? 0 : 1;

    CHECK(m->objects_ok && m->bind_ok && m->batch_ok && m->rebind_ok && m->scratch_ok == scratch);
    CHECK(m->mismatches == 0 && m->checks == values && m->jobs == (scratch ? 3u : 2u));
    CHECK(m->bar_checks == 12);
    CHECK(m->invalidations == (scratch ? 6u + (big ? 1 : 0) + 3 : 1u));
    CHECK(xe->selftest.passed);                         /* level 3 ran first, in an address space of its own */

    /* what the model's engine did: three (or two) batches, each store and copy, through every size of entry */
    CHECK(os->batches_executed == 1 + (int)m->jobs && os->contexts_run == 1 + (int)m->jobs);
    /* in the batches, and what each job's ring adds around its batch */
    CHECK(os->stores == 1 + 9 + (big ? 2 : 0) + (scratch ? 3 + 1 : 0) + 3 + ring_stores * (1 + (int)m->jobs));
    CHECK(os->copies == 6 + (big ? 2 : 0) + (scratch ? 2 + 1 : 0) + ring_copies * (1 + (int)m->jobs));
    CHECK(os->walks_sys[0] > 0 && os->walks_vram[0] > 0 && os->walks_vram[1] > 0);
    CHECK((os->walks_vram[2] > 0) == (opt->mem_big_mb >= 1024));
    CHECK(os->null_writes == (scratch ? 2 : 0) && os->null_reads == (scratch ? 3 : 0));
    CHECK(os->sema_waits == 1 && os->sema_resumes == 1 && os->submits_while_running == 0);
    CHECK(os->tlb_hits > 0 && os->stale_tlb_uses == 0);
    CHECK(os->exec_fail_reason == NULL && os->ct_refusals == 0 && os->errors_logged == 0);

    /* the mapping that was replaced: the card was told, with a range it can take, and waited for */
    CHECK(os->last_inval_length == SZ_64K);
    CHECK(os->ct_range_invalidations == (scratch ? 6 + (big ? 1 : 0) + 3 : 1));
    CHECK(os->tlb_range_flushes == os->ct_range_invalidations);
    CHECK(xe->guc.tlb_seqno_recv + 1 == xe->guc.tlb_seqno);
    CHECK(xe->guc.ct.g2h_outstanding == 0 && xe->guc.ct.fast_req_failures == 0);

    /* nothing reached the firmware's framebuffer, by BAR 2 or by the GPU */
    CHECK(os->vram_fb_maps == 0 && os->fb_gpu_writes == 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
}

static void test_level4_memory(void)
{
    static const struct { u64 bar2; struct xe_options opt; } variants[] = {
        { 0, { 0 } },                                   /* BAR 2 covers all of video memory */
        { 256ull * SZ_1M, { 0 } },                      /* the test PC: 256 MiB of BAR for 8 GiB */
        { 256ull * SZ_1M, { .mem_no_scratch = 1 } },
        { 256ull * SZ_1M, { .mem_big_mb = 1024 } },     /* 1 GiB entries */
        { 256ull * SZ_1M, { .mem_big_mb = 100 } },
        { 0, { .mem_big_mb = 3072, .mem_no_scratch = 1 } },
        { 256ull * SZ_1M, { .simple_ring = 1 } },
        { 256ull * SZ_1M, { .keep_context = 1 } },      /* level 3's context is put away first */
        { 256ull * SZ_1M, { .mem_ro_batch = 1 } },      /* the batch mapped read-only: it is only read */
    };
    unsigned int i;
    int run;

    for (i = 0; i < ARRAY_SIZE(variants); i++) {
        struct xe_os *os = fresh3();
        struct xe_device xe;
        const u32 fb_before = fb_pte_checksum(os, MOCK_FB_GGTT);

        if (variants[i].bar2)
            os->bar_len[2] = variants[i].bar2;
        xe_device_init(&xe, os, XE_LEVEL_MEMORY);
        xe_device_set_options(&xe, &variants[i].opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_MEM_REBIND))
            return;
        check_memory_run(os, &xe, &variants[i].opt);
        CHECK(xe.memtest.hidden_beyond_bar == (variants[i].bar2 != 0));

        /* afterwards: the context given back, every buffer and table freed, the manager as it started */
        CHECK(!xe.q && !xe.vm && xe.guc.submission_state.queues == 0 && mock_registered_contexts(os) == 0);
        CHECK(os->contexts_registered == 2 && os->contexts_deregistered == 2 && os->gt_resets == 0);
        CHECK(xe.bos_live == 0 && xe.pt_pool.tables == 0 && xe.pt_pool.nchunks == 0 && os->vram_maps_live == 0);
        CHECK(xe.vram_mgr.live == 0 && xe.vram_mgr.nfree == 1 && xe_ttm_vram_mgr_check(&xe));
        CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);

        xe_device_remove(&xe);
        check_clean(os, &xe);
        mock_destroy(os);
    }

    /* kept: the test's buffers, address space and context stay until the device goes; and runs can be repeated */
    {
        struct xe_os *os = fresh3();
        const struct xe_options opt = { .mem_keep = 1 };
        struct xe_device xe;

        os->bar_len[2] = 256ull * SZ_1M;
        for (run = 0; run < 3; run++) {
            xe_device_init(&xe, os, XE_LEVEL_MEMORY);
            xe_device_set_options(&xe, &opt);
            CHECK(xe_device_probe(&xe) == 0);
            if (!brought_up(os, &xe, XE_STAGE_MEM_REBIND))
                return;
            CHECK(xe.memtest.rebind_ok && xe.q && xe.vm && xe.bos_live == 7 && xe.vm->nvmas == 7);
            CHECK(mock_registered_contexts(os) == 1);
            CHECK(xe.vm->tables == 2 + 3 + 1 && xe.vm->ptes_2m == 2 && xe.vm->ptes_4k == 5);
            CHECK(xe.vm->ptes_64k == 1 + 1 + 2 + 1 + 1);     /* batch, 64 KiB buffer (twice), hidden tail, spare */
            CHECK(os->batches_executed == 4 * (run + 1));
            xe_device_remove(&xe);
            check_clean(os, &xe);
        }
        CHECK(os->gt_resets == 0 && os->errors_logged == 0);
        mock_destroy(os);
    }

    /* stopping after each stage leaves a state that can be undone */
    {
        enum xe_stage stage;

        for (stage = XE_STAGE_MEM_OBJECTS; stage < XE_STAGE_MEM_REBIND; stage++) {
            struct xe_os *os = fresh3();
            struct xe_options opt = { .stop_after = stage };
            struct xe_device xe;

            os->bar_len[2] = 256ull * SZ_1M;
            xe_device_init(&xe, os, XE_LEVEL_MEMORY);
            xe_device_set_options(&xe, &opt);
            CHECK(xe_device_probe(&xe) == 0);
            if (!brought_up(os, &xe, stage))
                return;
            CHECK(xe.memtest.objects_ok && xe.bos_live == 7 && os->vram_maps_live >= 4);
            CHECK(xe.memtest.bind_ok == (stage >= XE_STAGE_MEM_BIND) && !!xe.q == (stage >= XE_STAGE_MEM_BIND));
            CHECK(xe.memtest.batch_ok == (stage >= XE_STAGE_MEM_BATCH) && !xe.memtest.rebind_ok);
            CHECK(os->errors_logged == 0);
            xe_device_remove(&xe);
            check_clean(os, &xe);
            CHECK(os->gt_resets == 0);
            mock_destroy(os);
        }
    }

    /* levels below 4 do none of it */
    {
        struct xe_os *os = fresh3();
        struct xe_device xe;

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_FIRST_BATCH))
            return;
        CHECK(!xe.memtest.objects_ok && os->ct_range_invalidations == 0 && os->sema_waits == 0);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        mock_destroy(os);
    }
}

static void expect_stop4(struct xe_os *os, const struct xe_options *opt, enum xe_stage failed, int error)
{
    struct xe_device xe;
    int ret;

    xe_device_init(&xe, os, XE_LEVEL_MEMORY);
    if (opt)
        xe_device_set_options(&xe, opt);
    ret = xe_device_probe(&xe);
    CHECK(ret == error);
    CHECK(xe.failed == failed);
    CHECK(os->errors_logged > 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);
    CHECK(!xe.q && !xe.vm && xe.bos_live == 0);                 /* a failed test leaves nothing on the card */
    if (ret != error || xe.failed != failed)
        printf("    stopped at %s with %d, expected %s with %d%s%s\n", xe_stage_name(xe.failed), ret,
               xe_stage_name(failed), error, os->exec_fail_reason ? "; model engine: " : "",
               os->exec_fail_reason ? os->exec_fail_reason : "");
    xe_device_remove(&xe);
    check_clean(os, &xe);
}

/* Level 4 paused before a stage, to break something behind the driver's back. */
static struct xe_os *up_to_mem_stage(struct xe_device *xe, enum xe_stage stage, unsigned int no_scratch)
{
    struct xe_os *os = fresh3();
    struct xe_options opt = { .stop_after = stage, .mem_no_scratch = no_scratch };

    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(xe, os, XE_LEVEL_MEMORY);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, stage))
        return NULL;
    xe->opt.stop_after = 0;
    return os;
}

static void finish_broken4(struct xe_os *os, struct xe_device *xe, int (*stage)(struct xe_device *), int error)
{
    CHECK(stage(xe) == error);
    CHECK(os->errors_logged > 0);
    CHECK(!xe->q && !xe->vm && xe->bos_live == 0);
    CHECK(os->gt_resets == 0);
    xe_device_remove(xe);
    check_clean(os, xe);
    mock_destroy(os);
}

static void test_level4_failures(void)
{
    struct xe_device xe;
    struct xe_os *os;
    int n, first_dma, first_heap;

    /* the GuC says it invalidated and did not: the batch writes through the old mapping, and the test sees it */
    os = fresh3();
    os->guc_ignore_range_inval = true;
    expect_stop4(os, NULL, XE_STAGE_MEM_REBIND, -XE_EIO);
    CHECK(os->tlb_range_flushes == 0 && os->ct_range_invalidations > 0);
    mock_destroy(os);

    /* the driver does not ask (the experiment switch): the same */
    os = fresh3();
    {
        const struct xe_options opt = { .mem_no_inval = 1 };

        expect_stop4(os, &opt, XE_STAGE_MEM_REBIND, -XE_EIO);
        CHECK(os->ct_range_invalidations == 0);
    }
    mock_destroy(os);

    /* the GuC never confirms an invalidation: a new mapping stands, but a removed one's memory is not reused */
    os = fresh3();
    os->guc_drop_range_inval = true;
    {
        const struct xe_options opt = { .stop_after = XE_STAGE_MEM_BATCH };

        xe_device_init(&xe, os, XE_LEVEL_MEMORY);
        xe_device_set_options(&xe, &opt);
        CHECK(xe_device_probe(&xe) == 0 && xe.reached == XE_STAGE_MEM_BATCH && xe.memtest.batch_ok);
        if (xe.reached != XE_STAGE_MEM_BATCH || !xe.memtest.batch_ok) {
            xe_device_remove(&xe);
            mock_destroy(os);
            return;
        }
        CHECK(os->errors_logged == 2 * 6);              /* each of the six new mappings: the wait, and what it means */
        os->errors_logged = 0;
        xe.opt.stop_after = 0;
        CHECK(xe_gt_mem_scratch(&xe) == 0);
        CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);
        CHECK(xe_vm_unbind(&xe, xe.vm, xe.memtest.huge_addr, xe.memtest.huge->size) == -XE_ETIMEDOUT);
        CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);
        CHECK(xe.vm->leaked == 1 && xe.vm->zombie_vmas && xe.memtest.huge->refs == 2 && xe.vm->nvmas == 5);
        CHECK(xe_vm_unbind(&xe, xe.vm, xe.memtest.hidden_addr, xe.memtest.hidden->size) == -XE_ETIMEDOUT);
        CHECK(xe.vm->leaked == 3 && xe.vm->zombie_pts);   /* the mapping, and the table its tail was in */
        CHECK(os->errors_logged == 4);
        xe_device_remove(&xe);
        check_clean(os, &xe);
    }
    mock_destroy(os);

    /* in the full run, the replacement under the waiting batch fails; the batch is let go all the same */
    os = fresh3();
    os->guc_drop_range_inval = true;
    {
        const struct xe_options opt = { .batch_timeout_ms = 3000 };

        expect_stop4(os, &opt, XE_STAGE_MEM_REBIND, -XE_ETIMEDOUT);
        CHECK(os->sema_waits == 1 && os->sema_resumes == 1 && os->gt_resets == 0);
        CHECK(os->contexts_registered == 2 && os->contexts_deregistered == 2);
    }
    mock_destroy(os);

    /* an address space nobody freed: its tables' video memory is taken back when the device goes, and it is said */
    os = fresh3();
    {
        struct xe_vm *lost = NULL;

        xe_device_init(&xe, os, XE_LEVEL_BATCH);
        CHECK(xe_device_probe(&xe) == 0);
        CHECK(xe_vm_create(&xe, XE_VM_FLAG_SCRATCH_PAGE, &lost) == 0 && lost);
        CHECK(xe.pt_pool.tables == 2 && os->vram_maps_live == 1 && os->errors_logged == 0);
        xe_device_remove(&xe);
        CHECK(os->errors_logged == 1);
        CHECK(xe.pt_pool.tables == 0 && xe.pt_pool.nchunks == 0 && os->vram_maps_live == 0 && !xe.vram_mgr.ready);
        /* it, its two tables' records and their copies of their entries are lost */
        CHECK(os->heap_live == 7 && os->heap_bad_frees == 0);
    }
    mock_destroy(os);

    /* a window onto video memory that is not connected to it: the tables never reach the card, the batch faults */
    os = fresh3();
    os->vram_writes_lost = true;
    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    CHECK(xe_device_probe(&xe) == -XE_EIO && xe.failed == XE_STAGE_FIRST_BATCH && xe.error == -XE_EIO);
    /* it was the GuC's report of the fault that ended the wait, not the clock; nothing was reset for it */
    CHECK(xe.guc.cat_errors_seen == 1 && xe.guc.resets_seen == 0 && os->gt_resets == 0 && os->errors_logged > 0);
    CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* BAR 2 cannot be mapped once level 3 is through */
    os = up_to_mem_stage(&xe, XE_STAGE_FIRST_BATCH, 0);
    if (!os)
        return;
    os->vram_map_fail = true;
    finish_broken4(os, &xe, xe_gt_mem_objects, -XE_ENOMEM);

    /* a buffer larger than video memory */
    os = fresh3();
    {
        const struct xe_options opt = { .mem_big_mb = 9000 };

        expect_stop4(os, &opt, XE_STAGE_MEM_OBJECTS, -XE_ENOSPC);
    }
    mock_destroy(os);

    /* out of system memory at each allocation of level 4, and out of bookkeeping memory at each of the whole run */
    os = fresh3();
    xe_device_init(&xe, os, XE_LEVEL_BATCH);
    CHECK(xe_device_probe(&xe) == 0);
    first_dma = os->dma_allocs;
    first_heap = os->heap_allocs;
    xe_device_remove(&xe);
    mock_destroy(os);
    for (n = first_dma; n < first_dma + 3; n++) {
        static const enum xe_stage where[] = { XE_STAGE_MEM_OBJECTS, XE_STAGE_MEM_OBJECTS, XE_STAGE_MEM_BIND };

        os = fresh3();
        os->dma_fail_after = n;                         /* the results buffer, the sync page, the context */
        expect_stop4(os, NULL, where[n - first_dma], -XE_ENOMEM);
        mock_destroy(os);
    }
    for (n = 0; ; n++) {
        int ret;

        os = fresh3();
        os->heap_fail_after = n;
        xe_device_init(&xe, os, XE_LEVEL_MEMORY);
        ret = xe_device_probe(&xe);
        if (!ret) {
            CHECK(xe.reached == XE_STAGE_MEM_REBIND && xe.heap_fail == 0);
            xe_device_remove(&xe);
            check_clean(os, &xe);
            mock_destroy(os);
            break;
        }
        CHECK(ret == -XE_ENOMEM && xe.heap_fail == 1);
        CHECK(xe.failed == XE_STAGE_GUC_SUBMISSION || xe.failed == XE_STAGE_CONTEXT ||
              (xe.failed >= XE_STAGE_MEM_OBJECTS && xe.failed <= XE_STAGE_MEM_REBIND));
        CHECK(!xe.q && !xe.vm && xe.bos_live == 0);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0);
        mock_destroy(os);
        if (n > 400) {
            CHECK(!"the run never completes however much memory there is");
            break;
        }
    }
    CHECK(n > first_heap + 20);                         /* level 4 allocates a good deal more than level 3 */

    /* video memory behind 4 KiB entries without the hint: the engine faults, the GuC reports it */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BIND, 0);
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.memtest.vis_addr + 5 * SZ_4K, 0) &= ~XE_PTE_PS64;
    finish_broken4(os, &xe, xe_gt_mem_batch, -XE_EIO);
    CHECK(xe.guc.cat_errors_seen == 1);

    /* a 2 MiB entry that maps the wrong 2 MiB: the batch completes, the values are not where they should be */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BIND, 0);
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.memtest.huge_addr, 1) += SZ_2M;
    finish_broken4(os, &xe, xe_gt_mem_batch, -XE_EIO);
    CHECK(xe.memtest.mismatches == 2 && xe.guc.cat_errors_seen == 0);

    /* the hidden buffer's tail mapped one unit off: only the GPU's copies can show it, and they do */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BIND, 0);
    if (!os)
        return;
    {
        u64 *p = pte_ptr(xe.vm, xe.memtest.hidden_addr + SZ_2M, 0);
        unsigned int k;

        for (k = 0; k < 16; k++)
            p[k] += SZ_64K;                 /* the first unit now maps what the second does */
    }
    finish_broken4(os, &xe, xe_gt_mem_batch, -XE_EIO);
    CHECK(xe.memtest.mismatches == 1);

    /* the batch's own mapping is read-only, which is fine; a buffer's is not */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BIND, 0);
    if (!os)
        return;
    *pte_ptr(xe.vm, xe.memtest.hidden_addr, 1) &= ~XE_PAGE_RW;
    finish_broken4(os, &xe, xe_gt_mem_batch, -XE_EIO);

    /* without scratch, a store to an unmapped address is a fault */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BATCH, 1);
    if (!os)
        return;
    xe.memtest.scratch = true;              /* make the scratch stage run its batch all the same */
    finish_broken4(os, &xe, xe_gt_mem_scratch, -XE_EIO);
    CHECK(xe.guc.cat_errors_seen == 1 && os->null_writes == 0);

    /* the engine stops running contexts once the memory batch is through */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_BATCH, 0);
    if (!os)
        return;
    os->engine_hang = true;
    xe.opt.batch_timeout_ms = 50;
    finish_broken4(os, &xe, xe_gt_mem_scratch, -XE_ETIMEDOUT);

    /* the batch never reaches its wait: the mapping is not touched, the context is taken back */
    os = up_to_mem_stage(&xe, XE_STAGE_MEM_SCRATCH, 0);
    if (!os)
        return;
    os->engine_hang = true;
    xe.opt.batch_timeout_ms = 50;
    finish_broken4(os, &xe, xe_gt_mem_rebind, -XE_ETIMEDOUT);
    CHECK(os->sema_waits == 0);
}

/* --- level 5: the copy engine ------------------------------------------------------------------------------- */

/* The GuC's context IDs: lowest first, runs, giving back, running out. */
static void test_guc_id_mgr(void)
{
    struct xe_os *os = fresh3();
    struct xe_device xe;
    struct xe_guc_id_mgr idm;
    int id, n;

    xe_device_init(&xe, os, XE_LEVEL_PROBE);
    memset(&idm, 0, sizeof(idm));

    /* before it is set up, and what it cannot be set up with */
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == -XE_ENOENT);
    CHECK(xe_guc_id_mgr_init(&xe, &idm, 0) == -XE_EINVAL);
    CHECK(xe_guc_id_mgr_init(&xe, &idm, GUC_ID_MAX + 1) == -XE_E2BIG);
    CHECK(os->heap_live == 0);
    os->heap_fail_after = os->heap_allocs;
    CHECK(xe_guc_id_mgr_init(&xe, &idm, ~0u) == -XE_ENOMEM && xe.heap_fail == 1 && !idm.total);
    os->heap_fail_after = -1;

    CHECK(xe_guc_id_mgr_init(&xe, &idm, 200) == 0 && idm.total == 200 && idm.used == 0 && os->heap_live == 1);
    CHECK(xe_guc_id_mgr_init(&xe, &idm, 200) == -XE_EBUSY);
    CHECK(xe_guc_id_mgr_reserve(&idm, 0) == -XE_EINVAL);
    for (n = 0; n < 200; n++)
        CHECK(xe_guc_id_mgr_reserve(&idm, 1) == n);             /* lowest first */
    CHECK(idm.used == 200 && xe_guc_id_mgr_reserve(&idm, 1) == -XE_ENOSPC);

    /* what is given back is handed out again, lowest first; a run needs that many in a row */
    xe_guc_id_mgr_release(&idm, 70, 1);
    xe_guc_id_mgr_release(&idm, 5, 1);
    xe_guc_id_mgr_release(&idm, 130, 3);
    CHECK(idm.used == 195);
    CHECK(xe_guc_id_mgr_reserve(&idm, 4) == -XE_ENOSPC && idm.used == 195);
    CHECK(xe_guc_id_mgr_reserve(&idm, 2) == 130 && idm.used == 197);
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == 5);
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == 70);
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == 132 && idm.used == 200);

    /* what was never handed out is not taken back, nor is anything beyond the end */
    xe_guc_id_mgr_release(&idm, 64, 1);
    xe_guc_id_mgr_release(&idm, 64, 1);
    CHECK(idm.used == 199);
    xe_guc_id_mgr_release(&idm, 63, 2);                         /* 64 is free: neither goes */
    xe_guc_id_mgr_release(&idm, 199, 2);
    xe_guc_id_mgr_release(&idm, 200, 1);
    xe_guc_id_mgr_release(&idm, 10, 0);
    CHECK(idm.used == 199 && xe_guc_id_mgr_reserve(&idm, 1) == 64);
    xe_guc_id_mgr_release(&idm, 0, 200);
    CHECK(idm.used == 0 && xe_guc_id_mgr_reserve(&idm, 200) == 0 && xe_guc_id_mgr_reserve(&idm, 1) == -XE_ENOSPC);

    /* shut down with IDs out: said, and the memory still goes back */
    CHECK(os->errors_logged == 0);
    xe_guc_id_mgr_fini(&xe, &idm);
    CHECK(os->errors_logged == 1 && os->heap_live == 0 && !idm.bitmap && !idm.total && !idm.used);
    os->errors_logged = 0;
    xe_guc_id_mgr_fini(&xe, &idm);

    /* every ID the firmware takes */
    CHECK(xe_guc_id_mgr_init(&xe, &idm, ~0u) == 0 && idm.total == GUC_ID_MAX);
    for (n = 0; n < GUC_ID_MAX; n++) {
        id = xe_guc_id_mgr_reserve(&idm, 1);
        if (id != n)
            break;
    }
    CHECK(n == GUC_ID_MAX && idm.used == GUC_ID_MAX);
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == -XE_ENOSPC);
    xe_guc_id_mgr_release(&idm, GUC_ID_MAX - 1, 1);
    xe_guc_id_mgr_release(&idm, 4096, 1);
    CHECK(xe_guc_id_mgr_reserve(&idm, 1) == 4096 && xe_guc_id_mgr_reserve(&idm, 1) == GUC_ID_MAX - 1);
    xe_guc_id_mgr_release(&idm, 0, GUC_ID_MAX);
    CHECK(idm.used == 0);
    xe_guc_id_mgr_fini(&xe, &idm);
    CHECK(os->errors_logged == 0 && os->heap_live == 0 && os->heap_bad_frees == 0);
    mock_destroy(os);
}

/* A device with the GuC scheduling and both engines set up, and nothing else of level 5. */
static struct xe_os *up_to_stage(struct xe_device *xe, enum xe_stage stage, const struct xe_options *extra)
{
    struct xe_os *os = fresh3();
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    opt.stop_after = stage;
    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(xe, os, XE_LEVEL_MIGRATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, stage))
        return NULL;
    xe->opt.stop_after = 0;
    return os;
}

/* Many contexts: each with an ID of its own, found again by it, on the engine it was made for. */
static void test_exec_queues(void)
{
    struct xe_device xe;
    struct xe_os *os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    struct xe_guc_submission_state *st = &xe.guc.submission_state;
    struct xe_hw_engine *rcs, *bcs;
    struct xe_exec_queue *q[300], *extra = NULL;
    struct xe_vm *vm = NULL;
    const u32 enable_3[3] = { XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET, 3, GUC_CONTEXT_ENABLE };
    int heap0, dma0, n;
    u32 i;

    if (!os)
        return;
    memset(q, 0, sizeof(q));
    rcs = &xe.gt.hw_engines[XE_HW_ENGINE_RCS0];
    bcs = &xe.gt.hw_engines[XE_HW_ENGINE_BCS0];
    heap0 = os->heap_live;
    dma0 = os->dma_live;
    CHECK(st->idm.total == GUC_ID_MAX && st->idm.used == 0 && st->queues == 0);

    /* what is refused, leaving nothing behind */
    CHECK(xe_exec_queue_create(&xe, NULL, NULL, 0, &extra) == -XE_ENODEV && !extra);
    CHECK(xe_exec_queue_create(&xe, &xe.gt.hw_engines[XE_HW_ENGINE_VCS1], NULL, 0, &extra) == -XE_ENODEV);  /* fused off */
    {
        struct xe_hw_engine other = { .name = "other", .class = XE_ENGINE_CLASS_OTHER };

        CHECK(xe_exec_queue_create(&xe, &other, NULL, 0, &extra) == -XE_EINVAL);  /* no image */
    }
    CHECK(xe_exec_queue_create(&xe, rcs, NULL, BIT(9), &extra) == -XE_EINVAL);
    CHECK(xe_exec_queue_create(&xe, rcs, NULL, EXEC_QUEUE_FLAG_PERMANENT, &extra) == -XE_EINVAL);
    CHECK(xe_exec_queue_create(&xe, rcs, NULL, EXEC_QUEUE_FLAG_HIGH_PRIORITY, &extra) == -XE_EINVAL);
    CHECK(xe_exec_queue_create_class(&xe, NULL, XE_ENGINE_CLASS_OTHER, 0, &extra) == -XE_ENODEV && !extra);
    CHECK(os->heap_live == heap0 && os->dma_live == dma0 && st->idm.used == 0 && !extra);
    xe_exec_queue_destroy(&xe, NULL);

    /* IDs in order, each leading back to its queue; engine, mask and priority as asked */
    for (i = 0; i < 300; i++) {
        CHECK(xe_exec_queue_create(&xe, i & 1 ? bcs : rcs, NULL, i % 3 ? EXEC_QUEUE_FLAG_KERNEL : 0, &q[i]) == 0);
        if (!q[i])
            return;
        if (q[i]->guc_id != i || xe_guc_exec_queue_lookup(&xe, i) != q[i])
            break;
    }
    CHECK(i == 300 && st->queues == 300 && st->idm.used == 300 && !extra);
    if (i != 300 || st->queues != 300 || extra)
        return;                                                 /* the rest would only stumble over this */
    CHECK(st->lookup[0] && st->lookup[1] && !st->lookup[2] && st->leaf_used[0] == 256 && st->leaf_used[1] == 44);
    CHECK(os->heap_live == heap0 + 300 + 2);
    CHECK(q[0]->hwe == rcs && q[1]->hwe == bcs && q[0]->logical_mask == 1 && q[1]->logical_mask == 1);
    CHECK(q[1]->sched_props.priority == GUC_CLIENT_PRIORITY_KMD_NORMAL && q[1]->sched_props.timeslice_us == 1000 &&
          q[1]->sched_props.preempt_timeout_us == 640000);
    CHECK(q[0]->lrc.size == SZ_16K + 14 * SZ_4K && q[1]->lrc.size == SZ_16K + 2 * SZ_4K);
    CHECK(xe_guc_exec_queue_lookup(&xe, 300) == NULL && xe_guc_exec_queue_lookup(&xe, 5000) == NULL &&
          xe_guc_exec_queue_lookup(&xe, GUC_ID_MAX) == NULL && xe_guc_exec_queue_lookup(&xe, ~0u) == NULL);

    /* freed IDs are the next handed out; a leaf with nothing in it goes */
    xe_exec_queue_destroy(&xe, q[7]);
    xe_exec_queue_destroy(&xe, q[3]);
    CHECK(xe_guc_exec_queue_lookup(&xe, 7) == NULL && st->queues == 298 && st->leaf_used[0] == 254);
    CHECK(xe_exec_queue_create(&xe, bcs, NULL, EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_HIGH_PRIORITY, &q[3]) == 0);
    CHECK(q[3] && q[3]->guc_id == 3 && q[3]->sched_props.priority == GUC_CLIENT_PRIORITY_KMD_HIGH);
    CHECK(xe_exec_queue_create_class(&xe, NULL, XE_ENGINE_CLASS_COPY, EXEC_QUEUE_FLAG_KERNEL, &q[7]) == 0);
    CHECK(q[7] && q[7]->guc_id == 7 && q[7]->hwe == bcs && q[7]->logical_mask == 1);
    for (i = 256; i < 300; i++)
        xe_exec_queue_destroy(&xe, q[i]);
    CHECK(!st->lookup[1] && st->leaf_used[1] == 0 && st->queues == 256 && os->heap_live == heap0 + 256 + 1);

    /* no memory for a new leaf: the ID goes back, and nothing of the queue stays */
    n = os->dma_live;
    os->heap_fail_after = os->heap_allocs + 1;                  /* the queue itself, then the leaf */
    CHECK(xe_exec_queue_create(&xe, bcs, NULL, 0, &extra) == -XE_ENOMEM && !extra && xe.heap_fail == 1);
    os->heap_fail_after = os->heap_allocs;                      /* and the queue itself */
    CHECK(xe_exec_queue_create(&xe, bcs, NULL, 0, &extra) == -XE_ENOMEM && !extra && xe.heap_fail == 2);
    os->heap_fail_after = -1;
    CHECK(st->idm.used == 256 && st->queues == 256 && os->dma_live == n && !st->lookup[1]);
    xe.heap_fail = 0;
    os->dma_fail_after = os->dma_allocs;                        /* no memory for its image */
    CHECK(xe_exec_queue_create(&xe, bcs, NULL, 0, &extra) == -XE_ENOMEM && !extra);
    os->dma_fail_after = -1;
    CHECK(st->idm.used == 256 && os->heap_live == heap0 + 256 + 1);

    /* a queue in an address space counts in it */
    CHECK(xe_vm_create(&xe, BIT(5), &vm) == -XE_EINVAL && !vm);
    CHECK(xe_vm_create(&xe, XE_VM_FLAG_MIGRATION | XE_VM_FLAG_SCRATCH_PAGE, &vm) == -XE_EINVAL && !vm);
    CHECK(xe_vm_create(&xe, 0, &vm) == 0 && vm);
    if (!vm)
        return;
    CHECK(xe_exec_queue_create(&xe, bcs, vm, 0, &extra) == 0 && extra && vm->queues == 1 && extra->guc_id == 256);
    CHECK(!xe_exec_queue_is_migration(extra) && !xe_exec_queue_is_migration(q[0]));
    CHECK(xe_vm_destroy(&xe, vm) == -XE_EBUSY);
    os->errors_logged = 0;
    xe_exec_queue_destroy(&xe, extra);
    CHECK(vm->queues == 0 && xe_vm_destroy(&xe, vm) == 0);

    /* what the GuC says about an ID that names no registered context is refused, whoever holds the ID */
    CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);
    {
        const u32 sched_done[2] = { 3, 1 }, dereg_done[1] = { 3 }, reset[1] = { 3 }, beyond[2] = { GUC_ID_MAX, 1 };
        const u32 nobody[2] = { 4000, 1 };

        CHECK(xe_guc_sched_done_handler(&xe, sched_done, 2) == -XE_EPROTO);
        CHECK(xe_guc_deregister_done_handler(&xe, dereg_done, 1) == -XE_EPROTO);
        CHECK(xe_guc_exec_queue_reset_handler(&xe, reset, 1) == -XE_EPROTO);
        CHECK(xe_guc_exec_queue_memory_cat_error_handler(&xe, reset, 1) == -XE_EPROTO);
        CHECK(xe_guc_sched_done_handler(&xe, beyond, 2) == -XE_EPROTO);
        CHECK(xe_guc_sched_done_handler(&xe, nobody, 2) == -XE_EPROTO);
        CHECK(os->errors_logged == 6 && q[3]->state == 0 && xe.guc.resets_seen == 0);
        os->errors_logged = 0;
    }

    /* waiting for a job: finished, never, refused meanwhile, or the engine reset under it */
    {
        const u32 last = xe_lrc_seqno(&q[2]->lrc), failures = xe.guc.ct.fast_req_failures;
        struct xe_exec_queue fake = *q[2];

        CHECK(xe_guc_submit_job_wait(&xe, q[2], last, failures, 10) == 0);
        CHECK(xe_guc_submit_job_wait(&xe, q[2], last + 1, failures, 10) == -XE_ETIMEDOUT);
        CHECK(xe_guc_submit_job_wait(&xe, q[2], last, failures - 1, 10) == -XE_EPROTO);
        q[2]->state |= EXEC_QUEUE_STATE_RESET;
        CHECK(xe_guc_submit_job_wait(&xe, q[2], last, failures, 10) == -XE_EIO);
        q[2]->state = 0;

        /* a queue the ID table does not know, or one that holds another's ID, is not registered */
        fake.guc_id = 4000;
        CHECK(xe_guc_submit_register(&xe, &fake) == -XE_EINVAL && fake.state == 0);
        fake.guc_id = 3;
        CHECK(xe_guc_submit_register(&xe, &fake) == -XE_EINVAL && fake.state == 0);
        CHECK(os->errors_logged == 2 && xe.guc.ct.h2g_sent == (u32)os->ct_h2g_msgs && mock_registered_contexts(os) == 0);
        os->errors_logged = 0;
    }

    /* two registered at once: each is told apart by its ID, and taken back by itself */
    CHECK(xe_guc_submit_register(&xe, q[2]) == 0 && xe_guc_submit_register(&xe, q[3]) == 0);
    CHECK(xe_guc_ct_receive(&xe) == 0 && mock_registered_contexts(os) == 2);
    CHECK(os->ctx[2].guc_class == GUC_RENDER_CLASS && os->ctx[3].guc_class == GUC_BLITTER_CLASS);
    CHECK(os->ctx[2].policies == 1 && os->ctx[3].policies == 1);
    CHECK(xe_guc_ct_send(&xe, enable_3, 3, G2H_LEN_DW_SCHED_CONTEXT_MODE_SET, 1) == 0);      /* scheduling on for 3, behind the driver's back */
    CHECK(xe_guc_ct_receive(&xe) == 0);                         /* its "done" finds 3 not waiting for one: said */
    CHECK(os->errors_logged == 2 && (q[2]->state & EXEC_QUEUE_STATE_REGISTERED));
    os->errors_logged = 0;
    q[3]->state |= EXEC_QUEUE_STATE_ENABLED;                    /* as the GuC has it */
    CHECK(xe_guc_submit_teardown(&xe, q[3]) == 0);
    CHECK(q[3]->state == EXEC_QUEUE_STATE_DESTROYED && (q[2]->state & EXEC_QUEUE_STATE_REGISTERED));
    CHECK(mock_registered_contexts(os) == 1 && os->ctx[2].registered && !os->ctx[3].registered);
    CHECK(xe_guc_exec_queue_lookup(&xe, 3) == q[3]);            /* the ID is the queue's until the queue goes */
    CHECK(xe_guc_submit_teardown(&xe, q[3]) == 0);              /* nothing to do twice */

    /* the GuC is reset: it remembers none, and the driver knows */
    xe_guc_submit_reset(&xe);
    CHECK(q[2]->state == 0);
    CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);

    for (i = 0; i < 256; i++)
        xe_exec_queue_destroy(&xe, q[i]);
    CHECK(st->queues == 0 && st->idm.used == 0 && !st->lookup[0] && os->heap_live == heap0 && os->dma_live == dma0);
    CHECK(os->errors_logged == 0 && xe.guc.ct.fast_req_failures == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    CHECK(os->gt_resets == 0);

    /* a device removed with a queue nobody freed: said, and its ID table does not stay */
    mock_destroy(os);
    os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    if (!os)
        return;
    CHECK(xe_exec_queue_create(&xe, &xe.gt.hw_engines[XE_HW_ENGINE_BCS0], NULL, 0, &extra) == 0 && extra);
    xe_device_remove(&xe);
    CHECK(os->errors_logged == 2 && xe.guc.submission_state.idm.bitmap == NULL);    /* the queue, and its ID */
    CHECK(xe.guc.submission_state.lookup[0] == NULL && os->heap_live == 1);         /* only the queue itself is lost */
    mock_destroy(os);
}

static u32 ring_dw(const struct xe_lrc *lrc, u32 byte)
{
    return ((const u32 *)lrc->bo.cpu)[(byte & (lrc->ring.size - 1)) / 4];
}

/* The copy engine's context image and what goes into its ring, dword for dword, as Linux writes them. */
static void test_level5_pure_functions(void)
{
    struct xe_device xe;
    struct xe_os *os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    struct xe_hw_engine *rcs, *bcs;
    struct xe_exec_queue *q = NULL;
    struct xe_vm *vm = NULL;
    const struct xe_lrc *lrc;
    const u32 *regs;
    u32 at, start_seqno, seqno, job_ts, ctx_ts;

    if (!os)
        return;
    rcs = &xe.gt.hw_engines[XE_HW_ENGINE_RCS0];
    bcs = &xe.gt.hw_engines[XE_HW_ENGINE_BCS0];

    /* the engine as set up: execlist mode, running, a status page of its own, its one register */
    CHECK(bcs->ring_enabled && bcs->hwsp_ggtt && bcs->hwsp_ggtt != rcs->hwsp_ggtt);
    CHECK(mock_peek32(os, 0x2229c) & GFX_DISABLE_LEGACY_MODE);
    CHECK(!(mock_peek32(os, 0x2209c) & STOP_RING));
    CHECK(mock_peek32(os, 0x22080) == bcs->hwsp_ggtt && mock_peek32(os, 0x22098) == ~0u);
    CHECK(mock_peek32(os, 0x220c4) == ((1u << 8) | (1u << 1)));         /* command streamer's default MOCS */
    CHECK(bcs->reg_sr.count == 1 && bcs->reg_sr.errors == 0);
    /* its context registers: BLIT_CCTL, both MOCS fields at the uncached entry; the render engine has none here */
    CHECK(bcs->reg_lrc.count == 1 && bcs->reg_lrc.entry[0].reg.addr == 0x22204);
    CHECK(bcs->reg_lrc.entry[0].clr_bits == 0x7e7e && bcs->reg_lrc.entry[0].set_bits == 0x0202);
    CHECK(rcs->reg_lrc.count == 0);
    CHECK(mock_peek32(os, 0x22204) == 0);                               /* not written by the set-up */
    CHECK(xe_device_ccs_bytes(&xe, SZ_64K) == 256 && xe_device_ccs_bytes(&xe, 1) == 1 &&
          xe_device_ccs_bytes(&xe, 257) == 2 && xe_device_ccs_bytes(&xe, SZ_8M) == 32768);

    /* the image: Linux's gen12_xcs_offsets against the layout header */
    CHECK(xe_exec_queue_create(&xe, bcs, NULL, EXEC_QUEUE_FLAG_KERNEL, &q) == 0 && q);
    if (!q)
        return;
    lrc = &q->lrc;
    regs = (const u32 *)((const u8 *)lrc->bo.cpu + xe_lrc_regs_offset(lrc));
    CHECK(lrc->size == SZ_16K + 2 * SZ_4K && lrc->bo.npages == 6);
    CHECK(regs[0] == 0 && regs[1] == (0x11000000u | BIT(19) | BIT(12) | 25));         /* 13 registers, posted */
    CHECK(regs[CTX_CONTEXT_CONTROL - 1] == 0x22244 && regs[CTX_CONTEXT_CONTROL] == 0x00090009);
    CHECK(regs[CTX_RING_HEAD - 1] == 0x22034 && regs[CTX_RING_TAIL - 1] == 0x22030);
    CHECK(regs[CTX_RING_START - 1] == 0x22038 && regs[CTX_RING_START] == lrc->ggtt);
    CHECK(regs[CTX_RING_CTL - 1] == 0x2203c && regs[CTX_RING_CTL] == (0x3000 | 1));
    CHECK(regs[26] == 0x222b4 && regs[28] == 0 && regs[32] == 0);                   /* the last of 13, then five skipped */
    CHECK(regs[33] == (0x11000000u | BIT(19) | BIT(12) | 17));                      /* 9 registers */
    CHECK(regs[CTX_TIMESTAMP - 1] == 0x223a8);
    CHECK(regs[CTX_PDP0_UDW - 1] == 0x22274 && regs[CTX_PDP0_LDW - 1] == 0x22270);
    CHECK(regs[CTX_PDP0_UDW] == 0 && regs[CTX_PDP0_LDW] == 0);
    CHECK(regs[52] == (0x05000000u | 1) && regs[53] == 0);                          /* end of the list */
    CHECK(regs[0x71] == (0x100u << 16));                                            /* ring not stopped */
    CHECK(xe_lrc_descriptor(lrc) == (1 | (3 << 3) | (u64)(lrc->ggtt + SZ_16K)));

    start_seqno = lrc->ggtt + SZ_16K + 520;
    seqno = lrc->ggtt + SZ_16K + 512;
    job_ts = lrc->ggtt + SZ_16K + 528;
    ctx_ts = lrc->ggtt + SZ_16K + SZ_4K + CTX_TIMESTAMP * 4;

    /* a plain job in the global GTT: the context registers first, then __emit_job_gen12_simple */
    CHECK(lrc->ring.tail == 8);
    CHECK(xe_force_wake_get(&xe, XE_FW_GT) == 0);
    xe_ring_ops_emit_job(&xe, q, 0x12345000, 7);
    at = 8;
    CHECK(ring_dw(lrc, at) == 0x11000001 && ring_dw(lrc, at + 4) == 0x22204 && ring_dw(lrc, at + 8) == 0x0202 &&
          ring_dw(lrc, at + 12) == 0);
    at += 16;
    CHECK(ring_dw(lrc, at) == 0x17600003 && ring_dw(lrc, at + 4) == job_ts && ring_dw(lrc, at + 8) == 0 &&
          ring_dw(lrc, at + 12) == ctx_ts && ring_dw(lrc, at + 16) == 0 && ring_dw(lrc, at + 20) == 0);
    at += 24;
    CHECK(ring_dw(lrc, at) == 0x10400002 && ring_dw(lrc, at + 4) == start_seqno && ring_dw(lrc, at + 8) == 0 &&
          ring_dw(lrc, at + 12) == 7);
    at += 16;
    CHECK(ring_dw(lrc, at) == 0x18800001 && ring_dw(lrc, at + 4) == 0x12345000 && ring_dw(lrc, at + 8) == 0);
    at += 12;
    CHECK(ring_dw(lrc, at) == 0x13004002 && ring_dw(lrc, at + 4) == (seqno | 4) && ring_dw(lrc, at + 8) == 0 &&
          ring_dw(lrc, at + 12) == 7);
    at += 16;
    CHECK(ring_dw(lrc, at) == 0x01000000 && ring_dw(lrc, at + 4) == 0x04000001 && ring_dw(lrc, at + 8) == 0x02800000);
    at += 12;
    CHECK(lrc->ring.tail == at && q->lrc_regs_emitted);

    /* the copy engine's own kind of job; the registers are not loaded a second time */
    xe_ring_ops_emit_migration_job(&xe, q, 0x4000fe0000ull, 0x4000fe0040ull, BIT(16), 8);
    CHECK(ring_dw(lrc, at) == 0x17600003 && ring_dw(lrc, at + 4) == job_ts && ring_dw(lrc, at + 12) == ctx_ts);
    at += 24;
    CHECK(ring_dw(lrc, at) == 0x10400002 && ring_dw(lrc, at + 4) == start_seqno && ring_dw(lrc, at + 12) == 8);
    at += 16;
    CHECK(ring_dw(lrc, at) == 0x04000000);                                          /* no preemption from here */
    at += 4;
    CHECK(ring_dw(lrc, at) == 0x18800101 && ring_dw(lrc, at + 4) == 0x00fe0000 && ring_dw(lrc, at + 8) == 0x40);
    at += 12;
    CHECK(ring_dw(lrc, at) == 0x02800101);
    CHECK(ring_dw(lrc, at + 4) == 0x13244002 && ring_dw(lrc, at + 8) == (0xd0 | 4) && ring_dw(lrc, at + 12) == 0 &&
          ring_dw(lrc, at + 16) == ~0u);                                            /* forget every translation */
    CHECK(ring_dw(lrc, at + 20) == 0x02800100);
    at += 24;
    CHECK(ring_dw(lrc, at) == 0x18800101 && ring_dw(lrc, at + 4) == 0x00fe0040 && ring_dw(lrc, at + 8) == 0x40);
    at += 12;
    CHECK(ring_dw(lrc, at) == 0x13054002 && ring_dw(lrc, at + 4) == (seqno | 4) && ring_dw(lrc, at + 8) == 0 &&
          ring_dw(lrc, at + 12) == 8);                                              /* flush, the metadata too */
    at += 16;
    CHECK(ring_dw(lrc, at) == 0x01000000 && ring_dw(lrc, at + 4) == 0x04000001 && ring_dw(lrc, at + 8) == 0x02800000);
    at += 12;
    CHECK(lrc->ring.tail == at);
    xe_exec_queue_destroy(&xe, q);

    /* with page tables of its own, a plain job starts by having the engine forget its translations */
    CHECK(xe_vm_create(&xe, 0, &vm) == 0 && vm);
    if (!vm)
        return;
    xe.opt.mig_no_lrc_regs = 1;                                                     /* and no register load */
    CHECK(xe_exec_queue_create(&xe, bcs, vm, EXEC_QUEUE_FLAG_KERNEL, &q) == 0 && q);
    if (!q)
        return;
    lrc = &q->lrc;
    start_seqno = lrc->ggtt + SZ_16K + 520;
    seqno = lrc->ggtt + SZ_16K + 512;
    regs = (const u32 *)((const u8 *)lrc->bo.cpu + xe_lrc_regs_offset(lrc));
    CHECK(regs[CTX_PDP0_LDW] == lower_32_bits(vm->root->dpa | 3) && regs[CTX_PDP0_UDW] == upper_32_bits(vm->root->dpa));
    CHECK(xe_lrc_descriptor(lrc) == (1 | (3 << 3) | BIT(8) | (u64)(lrc->ggtt + SZ_16K)));
    xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 3);
    at = 8 + 24;
    CHECK(ring_dw(lrc, 8) == 0x17600003);
    CHECK(ring_dw(lrc, at) == 0x02800101 && ring_dw(lrc, at + 4) == 0x13044002 &&
          ring_dw(lrc, at + 8) == (start_seqno | 4) && ring_dw(lrc, at + 12) == 0 && ring_dw(lrc, at + 16) == 3 &&
          ring_dw(lrc, at + 20) == 0x02800100);
    at += 24;
    CHECK(ring_dw(lrc, at) == 0x18800101 && ring_dw(lrc, at + 4) == 0x12345000 && ring_dw(lrc, at + 8) == 0x8000);
    at += 12;
    CHECK(ring_dw(lrc, at) == 0x13004002 && ring_dw(lrc, at + 4) == (seqno | 4) && ring_dw(lrc, at + 12) == 3);
    CHECK(lrc->ring.tail == at + 16 + 12);
    /* second job without a new VM bind omits MI_INVALIDATE_TLB (uses plain store) */
    at = lrc->ring.tail;
    xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 4);
    CHECK(ring_dw(lrc, at) == 0x17600003);
    CHECK(ring_dw(lrc, at + 24) == 0x10400002 && ring_dw(lrc, at + 28) == start_seqno && ring_dw(lrc, at + 36) == 4);
    CHECK(ring_dw(lrc, at + 40) == 0x18800101);
    /* third job after a bind_gen bump emits MI_INVALIDATE_TLB again */
    vm->bind_gen++;
    at = lrc->ring.tail;
    xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 5);
    CHECK(ring_dw(lrc, at) == 0x17600003);
    CHECK(ring_dw(lrc, at + 24) == 0x02800101 && ring_dw(lrc, at + 28) == 0x13044002 &&
          ring_dw(lrc, at + 32) == (start_seqno | 4) && ring_dw(lrc, at + 40) == 5 &&
          ring_dw(lrc, at + 44) == 0x02800100);
    xe_exec_queue_destroy(&xe, q);

    /* same bind_gen TLB skip check on RCS (PIPE_CONTROL_TLB_INVALIDATE) */
    {
        struct xe_hw_engine *rcs = &xe.gt.hw_engines[XE_HW_ENGINE_RCS0];

        if (rcs->name) {
            CHECK(xe_exec_queue_create(&xe, rcs, vm, EXEC_QUEUE_FLAG_KERNEL, &q) == 0 && q);
            if (q) {
                lrc = &q->lrc;
                /* 1st job: preparser_disable(true) + PIPE_CONTROL with TLB invalidate + preparser_disable(false) */
                at = lrc->ring.tail;
                xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 1);
                CHECK(ring_dw(lrc, at + 24) == 0x02800101);
                CHECK((ring_dw(lrc, at + 32) & PIPE_CONTROL_TLB_INVALIDATE) != 0);
                CHECK(ring_dw(lrc, at + 52) == 0x02800100);
                /* 2nd job without new bind: no preparser_disable, no PIPE_CONTROL_TLB_INVALIDATE */
                at = lrc->ring.tail;
                xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 2);
                CHECK(ring_dw(lrc, at + 24) == GFX_OP_PIPE_CONTROL(6));
                CHECK((ring_dw(lrc, at + 28) & PIPE_CONTROL_TLB_INVALIDATE) == 0);
                /* 3rd job after bind_gen bump: PIPE_CONTROL_TLB_INVALIDATE emitted again */
                vm->bind_gen++;
                at = lrc->ring.tail;
                xe_ring_ops_emit_job(&xe, q, 0x800012345000ull, 3);
                CHECK(ring_dw(lrc, at + 24) == 0x02800101);
                CHECK((ring_dw(lrc, at + 32) & PIPE_CONTROL_TLB_INVALIDATE) != 0);
                CHECK(ring_dw(lrc, at + 52) == 0x02800100);
                xe_exec_queue_destroy(&xe, q);
            }
        }
    }
    CHECK(xe_vm_destroy(&xe, vm) == 0);
    xe.opt.mig_no_lrc_regs = 0;
    CHECK(xe_force_wake_put(&xe, XE_FW_GT) == 0);

    CHECK(os->errors_logged == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* Model memory the driver cannot reach: set it, and ask what it holds. */
static void vram_set(struct xe_os *os, u64 offset, u64 size, u8 value)
{
    u64 at;

    for (at = 0; at < size; at += 0x1000)
        memset(mock_vram(os, offset + at), value, size - at < 0x1000 ? (size_t)(size - at) : 0x1000);
}

static bool vram_is(struct xe_os *os, u64 offset, u64 size, u8 value)
{
    u64 at, i;

    for (at = 0; at < size; at += 0x1000) {
        const u8 *p = mock_vram(os, offset + at);

        for (i = 0; i < 0x1000 && at + i < size; i++)
            if (p[i] != value)
                return false;
    }
    return true;
}

static void ccs_set(struct xe_os *os, u64 offset, u64 size, u8 value)
{
    u64 at;

    for (at = 0; at < size; at += SZ_64K)
        memset(mock_ccs(os, offset + at), value, 256);
}

static bool ccs_is(struct xe_os *os, u64 offset, u64 size, u8 value)
{
    u64 at;
    unsigned int i;

    for (at = 0; at < size; at += SZ_64K) {
        const u8 *p = mock_ccs(os, offset + at);

        for (i = 0; i < 256; i++)
            if (p[i] != value)
                return false;
    }
    return true;
}

/* A buffer in video memory the CPU cannot reach, made to hold something known, metadata included. */
static struct xe_bo *dirty_vram(struct xe_os *os, struct xe_device *xe, u64 size, u8 data, u8 ccs)
{
    struct xe_bo *bo = NULL;

    CHECK(xe_bo_create(xe, size, XE_BO_FLAG_VRAM, &bo) == 0 && bo);
    if (!bo)
        return NULL;
    vram_set(os, bo->vram_offset, bo->size, data);
    ccs_set(os, bo->vram_offset, bo->size, ccs);
    return bo;
}

/*
 * What is next to a buffer, 64 KiB on each side, data and metadata, as it is now: to see afterwards that an
 * operation on the buffer stayed inside it. Where nothing is allocated there, it is first made to hold something
 * that is neither zero nor what a new page of the model holds.
 */
struct around {
    u32 sum[4];
};

static bool vram_unused(const struct xe_device *xe, u64 start, u64 size)
{
    u32 i;

    for (i = 0; i < xe->vram_mgr.nfree; i++)
        if (start >= xe->vram_mgr.free[i].start &&
            start + size <= xe->vram_mgr.free[i].start + xe->vram_mgr.free[i].size)
            return true;
    return false;
}

static u32 sum_vram(struct xe_os *os, u64 offset, u64 size, bool ccs)
{
    u32 sum = 0;
    u64 at, i;

    for (at = 0; at < size; at += ccs ? SZ_64K : 0x1000) {
        const u8 *p = ccs ? mock_ccs(os, offset + at) : mock_vram(os, offset + at);

        for (i = 0; i < (ccs ? 256u : 0x1000u); i++)
            sum = sum * 31 + p[i];
    }
    return sum;
}

static struct around around_snap(struct xe_os *os, const struct xe_device *xe, const struct xe_bo *bo)
{
    const u64 side[2] = { bo->vram_offset - SZ_64K, bo->vram_offset + bo->size };
    struct around a;
    unsigned int i;

    for (i = 0; i < 2; i++) {
        if (vram_unused(xe, side[i], SZ_64K)) {
            vram_set(os, side[i], SZ_64K, 0x77);
            ccs_set(os, side[i], SZ_64K, 0x66);
        }
        a.sum[2 * i] = sum_vram(os, side[i], SZ_64K, false);
        a.sum[2 * i + 1] = sum_vram(os, side[i], SZ_64K, true);
    }
    return a;
}

/* Nothing next to the buffer was touched since, data or metadata. */
static bool around_intact(struct xe_os *os, const struct xe_bo *bo, const struct around *a)
{
    return a->sum[0] == sum_vram(os, bo->vram_offset - SZ_64K, SZ_64K, false) &&
           a->sum[1] == sum_vram(os, bo->vram_offset - SZ_64K, SZ_64K, true) &&
           a->sum[2] == sum_vram(os, bo->vram_offset + bo->size, SZ_64K, false) &&
           a->sum[3] == sum_vram(os, bo->vram_offset + bo->size, SZ_64K, true);
}

static u32 fill_word(u64 i, u32 salt)
{
    return ((u32)i * 2654435761u) ^ salt;
}

static struct xe_bo *filled_sys(struct xe_device *xe, u64 size, u32 salt)
{
    struct xe_bo *bo = NULL;
    u64 i;

    CHECK(xe_bo_create(xe, size, XE_BO_FLAG_SYSTEM, &bo) == 0 && bo);
    if (bo)
        for (i = 0; i < size / 4; i++)
            ((u32 *)bo->vaddr)[i] = fill_word(i, salt);
    return bo;
}

/* Does memory hold the words filled_sys writes? cpu: the buffer itself, or the model's video memory at offset. */
static bool holds_fill(struct xe_os *os, const void *cpu, u64 offset, u64 size, u32 salt)
{
    u64 i;

    for (i = 0; i < size / 4; i++) {
        u32 v;

        memcpy(&v, cpu ? (const u8 *)cpu + i * 4 : mock_vram(os, offset + i * 4), 4);
        if (v != fill_word(i, salt))
            return false;
    }
    return true;
}

/* The copy engine's context: its address space as written, and clear and copy for every kind and size of buffer. */
static void test_migrate(void)
{
    static const struct { u64 size; u32 passes; } clears[] = {
        { SZ_64K, 1 }, { 2 * SZ_64K, 1 }, { SZ_1M, 1 }, { SZ_1M + SZ_64K, 2 }, { SZ_8M, 1 }, { SZ_8M + SZ_64K, 2 },
        { 9 * SZ_1M + 3 * SZ_64K, 3 }, { 20 * SZ_1M, 3 },
    };
    static const struct { u64 size; u32 passes; } copies[] = {
        { SZ_64K, 1 }, { SZ_2M + SZ_64K, 2 }, { 10 * SZ_1M + SZ_64K, 3 }, { 16 * SZ_1M + 2 * SZ_64K, 3 },
    };
    struct xe_device xe;
    struct xe_os *os = up_to_stage(&xe, XE_STAGE_MIGRATE, NULL);
    struct xe_migrate *m;
    struct xe_bo *top = NULL, *bo, *bo2, *sys, *sys2;
    const u64 *t, *root;
    const u64 dm = XE_PPGTT_PTE_DM, ps = BIT_ULL(7);
    struct around ar;
    u64 pt, offset;
    u32 i, k, jobs, blits;
    int walks0;
    void *cpu = NULL;
    bool ok;

    if (!os)
        return;
    walks0 = os->walks_vram[0];
    m = xe.migrate;
    CHECK(m && xe_migrate_ready(&xe) && xe.migtest.probe_ok && !xe.migtest.probe);
    if (!m)
        return;

    /* the context: a kernel queue on the copy engine, registered by its first job, in an address space of its own */
    CHECK(m->q->hwe == &xe.gt.hw_engines[XE_HW_ENGINE_BCS0] && m->q->guc_id == 0 && m->q->vm == m->vm);
    CHECK(m->q->flags == (EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_PERMANENT));
    CHECK(m->q->sched_props.priority == GUC_CLIENT_PRIORITY_KMD_NORMAL && xe_exec_queue_is_migration(m->q));
    CHECK((m->q->state & (EXEC_QUEUE_STATE_REGISTERED | EXEC_QUEUE_STATE_ENABLED)) ==
          (EXEC_QUEUE_STATE_REGISTERED | EXEC_QUEUE_STATE_ENABLED));
    CHECK(os->ctx[0].registered && os->ctx[0].guc_class == GUC_BLITTER_CLASS && os->ctx[0].submit_mask == 1);
    CHECK(xe_vm_is_migration(m->vm) && m->vm->queues == 1 && m->vm->tables == 1);
    CHECK(xe_vm_bind(&xe, m->vm, SZ_1G, NULL, 0, SZ_4K, XE_VMA_NULL) == -XE_EINVAL);     /* not through xe_vm_bind */
    CHECK(xe_migrate_init(&xe) == -XE_EBUSY);
    CHECK(m->batch_base_ofs == (256ull << 30) + m->bb_bo->vram_offset && m->cleared_mem_ofs == (255ull << 30));
    CHECK(m->min_chunk_size == SZ_1M && m->pt_bo->size == 32 * SZ_4K && m->bb_bo->size == SZ_64K);
    CHECK(xe_bo_cpu_visible(&xe, m->pt_bo) && xe_bo_cpu_visible(&xe, m->bb_bo));

    /* its first job: one entry written by the engine itself, through the tables' own mapping, and used */
    CHECK(m->jobs == 1 && m->ptes_emitted == 1 && os->sdi_qwords == 1 && os->walks_compact > 0);
    /* (the copy engine ran one context before it, in the test of two contexts at once) */
    CHECK(os->eng[MOCK_BCS].contexts_run == 2 && os->eng[MOCK_BCS].batches_executed == 3);
    CHECK(os->eng[MOCK_BCS].tlb_flushes == 2 && os->flush_dws == 3 && os->blt_fills == 0 && os->blt_copies == 0);
    CHECK(os->lri_writes == 2 && os->lri_dropped == 0 && mock_peek32(os, 0x22204) == 0x0202);
    CHECK(os->walks_vram[2] > 0);                           /* the batch, through a 1 GiB entry of the identity map */

    /* the tables, entry by entry */
    pt = m->pt_bo->vram_offset;
    t = (const u64 *)(const void *)mock_vram(os, pt);
    root = (const u64 *)(const void *)mock_vram(os, m->vm->root->dpa);
#define PT(page, index) t[(page) * 512 + (index)]
    CHECK(root[0] == ((pt + 29 * SZ_4K) | 3));
    for (ok = true, i = 1; i < 512; i++)
        ok &= root[i] == 0;
    CHECK(ok);
    CHECK(PT(27, 0) == (pt | 3 | dm) && PT(27, 1) == ((pt + SZ_64K) | 3 | dm));     /* the tables themselves */
    for (ok = true, i = 2; i < 512; i++)
        ok &= PT(27, i) == 0;
    CHECK(ok);
    CHECK(PT(28, 0) == ((pt + 27 * SZ_4K) | 3 | XE_PDE_64K));                       /* in the compact layout */
    for (ok = true, i = 1; i <= 27; i++)
        ok &= PT(28, i) == ((pt + (i - 1) * SZ_4K) | 3);                            /* the slots */
    for (i = 28; i < 512; i++)
        ok &= PT(28, i) == 0;
    CHECK(ok);
    CHECK(PT(29, 0) == ((pt + 28 * SZ_4K) | 3));
    CHECK(PT(29, 255) == (3 | dm | ps | XE_PTE_NULL));                              /* 1 GiB of nothing */
    for (ok = true, i = 0; i < 7; i++)
        ok &= PT(29, 256 + i) == (((u64)i << 30) | 3 | dm | ps);                    /* video memory, 1 GiB each */
    CHECK(ok);
    CHECK(PT(29, 263) == ((pt + 30 * SZ_4K) | 3));                                  /* and its last GiB */
    for (ok = true, i = 1; i < 512; i++)
        if (i != 255 && (i < 256 || i > 263))
            ok &= PT(29, i) == 0;
    CHECK(ok);
    for (ok = true, i = 0; i < 512; i++)
        ok &= PT(30, i) == ((7ull << 30) + (u64)i * SZ_2M) + (3 | dm | ps);         /* by 2 MiB */
    CHECK(ok);
    for (ok = true, i = 0; i < 512; i++)
        ok &= PT(31, i) == 0;
    CHECK(ok);
    CHECK((PT(0, 0) & 0xfff) == 3 && PT(0, 1) == 0);                                /* what the first job wrote */
    for (ok = true, k = 1; k < 27; k++)
        for (i = 0; i < 512; i++)
            ok &= PT(k, i) == 0;
    CHECK(ok);

    /* what is refused */
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &top) == 0 && top);            /* keeps the rest off the very top */
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM, &sys) == 0 && sys);
    if (!top || !sys)
        return;
    CHECK(xe_migrate_clear(&xe, NULL, XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_EINVAL);
    CHECK(xe_migrate_clear(&xe, top, 0) == -XE_EINVAL);
    CHECK(xe_migrate_clear(&xe, top, BIT(2) | XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_EINVAL);
    CHECK(xe_migrate_clear(&xe, sys, XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_EINVAL);    /* system memory comes zeroed */
    CHECK(xe_migrate_copy(&xe, sys, NULL) == -XE_EINVAL && xe_migrate_copy(&xe, NULL, sys) == -XE_EINVAL);
    CHECK(xe_migrate_copy(&xe, sys, sys) == -XE_EINVAL);
    CHECK(xe_bo_create(&xe, 2 * SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0);
    CHECK(xe_migrate_copy(&xe, sys, bo) == -XE_EINVAL);                             /* not the same size */
    xe_bo_put(&xe, bo);
    CHECK(xe_migrate_probe(&xe, top, 1) == -XE_EINVAL && xe_migrate_probe(&xe, NULL, 1) == -XE_EINVAL);
    CHECK(m->jobs == 1 && !m->failed && os->errors_logged == 0);
    xe_bo_put(&xe, sys);

    /* clear: every byte of the buffer and of its metadata, and not one next to it */
    for (i = 0; i < ARRAY_SIZE(clears); i++) {
        bo = dirty_vram(os, &xe, clears[i].size, 0xc3, 0x5a);
        if (!bo)
            return;
        jobs = m->jobs;
        blits = (u32)os->blt_fills;
        ar = around_snap(os, &xe, bo);
        CHECK(bo->vram_offset >= xe.vram.cpu_visible && !bo->ccs_cleared);
        CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == 0);
        CHECK(m->jobs - jobs == clears[i].passes && (u32)os->blt_fills - blits == clears[i].passes);
        CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && ccs_is(os, bo->vram_offset, bo->size, 0));
        CHECK(around_intact(os, bo, &ar) && bo->ccs_cleared);
        xe_bo_put(&xe, bo);
    }
    CHECK(m->clears == ARRAY_SIZE(clears) && os->walks_vram[0] == walks0);          /* all through the identity map */
    CHECK(os->ccs_unflushed == 0 && os->blt_mocs_bad == 0 && m->ccs_blits == (u32)os->ccs_blits);

    /* the two halves by themselves */
    bo = dirty_vram(os, &xe, 3 * SZ_64K, 0xc3, 0x5a);
    if (!bo)
        return;
    blits = (u32)os->blt_fills;
    ar = around_snap(os, &xe, bo);
    CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_CCS_DATA) == 0 && bo->ccs_cleared);
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0xc3) && ccs_is(os, bo->vram_offset, bo->size, 0));
    CHECK((u32)os->blt_fills == blits && around_intact(os, bo, &ar));
    bo->ccs_cleared = false;
    ccs_set(os, bo->vram_offset, bo->size, 0x5a);
    CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_BO_DATA) == 0 && !bo->ccs_cleared);
    /* (as in Linux the metadata goes with any clear; only the record of it was not asked for) */
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && ccs_is(os, bo->vram_offset, bo->size, 0) &&
          around_intact(os, bo, &ar));
    xe_bo_put(&xe, bo);

    /* a buffer the CPU can reach is cleared the same way */
    CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &bo) == 0 && bo);
    if (!bo)
        return;
    CHECK(xe_bo_vmap(&xe, bo, &cpu) == 0 && cpu);
    memset(cpu, 0xee, (size_t)bo->size);
    CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == 0);
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && ((const u8 *)cpu)[SZ_2M - 1] == 0);
    xe_bo_vunmap(&xe, bo);
    xe_bo_put(&xe, bo);

    /* copy, in every direction */
    for (i = 0; i < ARRAY_SIZE(copies); i++) {
        const u64 size = copies[i].size;
        const u32 ptes = m->ptes_emitted;

        sys = filled_sys(&xe, size, 0x1234 + i);
        bo = dirty_vram(os, &xe, size, 0xc3, 0x5a);
        if (!sys || !bo)
            return;
        CHECK(xe_bo_create(&xe, size, XE_BO_FLAG_SYSTEM, &sys2) == 0 && sys2);
        if (!sys2)
            return;

        /* system memory to video memory: the data arrives, the metadata of the destination is cleared */
        jobs = m->jobs;
        ar = around_snap(os, &xe, bo);
        CHECK(xe_migrate_copy(&xe, sys, bo) == 0);
        CHECK(m->jobs - jobs == copies[i].passes && m->ptes_emitted - ptes == size / SZ_4K);
        CHECK(holds_fill(os, NULL, bo->vram_offset, size, 0x1234 + i) && ccs_is(os, bo->vram_offset, size, 0));
        CHECK(around_intact(os, bo, &ar) && holds_fill(os, sys->vaddr, 0, size, 0x1234 + i));

        /* video memory to system memory: no metadata is touched */
        jobs = m->jobs;
        blits = (u32)os->ccs_blits;
        ccs_set(os, bo->vram_offset, size, 0x3c);
        CHECK(xe_migrate_copy(&xe, bo, sys2) == 0 && m->jobs - jobs == copies[i].passes);
        CHECK(holds_fill(os, sys2->vaddr, 0, size, 0x1234 + i) && (u32)os->ccs_blits == blits);
        CHECK(ccs_is(os, bo->vram_offset, size, 0x3c));

        /* video memory to video memory: the metadata goes along as it is */
        bo2 = dirty_vram(os, &xe, size, 0x11, 0x22);
        if (!bo2)
            return;
        ar = around_snap(os, &xe, bo2);
        CHECK(xe_migrate_copy(&xe, bo, bo2) == 0);
        CHECK(holds_fill(os, NULL, bo2->vram_offset, size, 0x1234 + i) && ccs_is(os, bo2->vram_offset, size, 0x3c));
        CHECK(around_intact(os, bo2, &ar) && holds_fill(os, NULL, bo->vram_offset, size, 0x1234 + i));
        xe_bo_put(&xe, bo2);

        /* system memory to system memory */
        memset(sys->vaddr, 0, (size_t)size);
        blits = (u32)os->ccs_blits;
        CHECK(xe_migrate_copy(&xe, sys2, sys) == 0);
        CHECK(holds_fill(os, sys->vaddr, 0, size, 0x1234 + i) && (u32)os->ccs_blits == blits);

        xe_bo_put(&xe, sys);
        xe_bo_put(&xe, sys2);
        xe_bo_put(&xe, bo);
    }
    CHECK(m->copies == 4 * ARRAY_SIZE(copies) && os->blt_copy_garbles == false && os->stale_tlb_uses == 0);
    CHECK(os->blit_cctl_at_first_copy == 0x0202);           /* the context had loaded BLIT_CCTL before its first copy */
    CHECK(os->ccs_unflushed == 0 && os->blt_mocs_bad == 0 && os->errors_logged == 0 && !m->failed);
    CHECK(os->walks_sys[0] > 0 && os->walks_vram[0] == walks0 && os->null_reads > 0);

    /* system memory in one piece is still mapped page by page */
    os->dma_contiguous = true;
    sys = filled_sys(&xe, SZ_2M, 0x77);
    os->dma_contiguous = false;
    bo = dirty_vram(os, &xe, SZ_2M, 0xc3, 0x5a);
    if (!sys || !bo)
        return;
    i = m->ptes_emitted;
    CHECK(xe_migrate_copy(&xe, sys, bo) == 0 && m->ptes_emitted - i == 512);
    CHECK(holds_fill(os, NULL, bo->vram_offset, SZ_2M, 0x77));
    xe_bo_put(&xe, sys);

    /* a buffer for a process: cleared by xe_bo_create, wherever it is; and in system memory there is nothing to do */
    offset = bo->vram_offset;
    xe_bo_put(&xe, bo);
    jobs = m->jobs;
    CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0 && bo);
    if (!bo)
        return;
    CHECK(bo->vram_offset == offset && m->jobs == jobs + 1 && bo->ccs_cleared);
    CHECK(vram_is(os, offset, SZ_2M, 0) && ccs_is(os, offset, SZ_2M, 0));
    xe_bo_put(&xe, bo);
    CHECK(xe_bo_create(&xe, 3 * SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER | XE_BO_FLAG_NEEDS_CPU_ACCESS, &bo) == 0 && bo);
    if (!bo)
        return;
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && m->jobs == jobs + 2);
    xe_bo_put(&xe, bo);
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_USER, &bo) == 0 && bo && m->jobs == jobs + 2);
    xe_bo_put(&xe, bo);

    xe_bo_put(&xe, top);
    CHECK(xe.bos_live == 2 && xe.vram_mgr.live == 3);       /* the context's tables and batches, and a table chunk */
    CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0);
    CHECK(os->errors_logged == 0 && os->ct_refusals == 0 && os->exec_fail_reason == NULL);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    CHECK(os->gt_resets == 0 && os->contexts_registered == os->contexts_deregistered);
    mock_destroy(os);
#undef PT
}

/* The experiments on the copy engine's context, each against what the model's memory then holds. */
static void test_migrate_options(void)
{
    struct xe_device xe;
    struct xe_os *os;
    struct xe_migrate *m;
    struct xe_bo *bo, *sys, *sys2;
    struct xe_options opt;
    struct around ar;
    int walks0;
    u32 i;

    /* video memory reached through entries the engine writes itself: sixteen per 64 KiB unit, carrying the hint */
    opt = (struct xe_options){ .mig_no_identity = 1 };
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, &opt);
    if (!os)
        return;
    m = xe.migrate;
    bo = dirty_vram(os, &xe, 9 * SZ_1M + SZ_64K, 0xc3, 0x5a);
    sys = filled_sys(&xe, 9 * SZ_1M + SZ_64K, 0x4321);
    if (!bo || !sys)
        return;
    CHECK(xe_bo_create(&xe, sys->size, XE_BO_FLAG_SYSTEM, &sys2) == 0 && sys2);
    if (!sys2)
        return;
    i = m->ptes_emitted;
    walks0 = os->walks_vram[0];
    ar = around_snap(os, &xe, bo);
    CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == 0);
    CHECK(m->ptes_emitted - i == bo->size / SZ_4K && os->walks_vram[0] > walks0);
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && ccs_is(os, bo->vram_offset, bo->size, 0) &&
          around_intact(os, bo, &ar));
    CHECK(xe_migrate_copy(&xe, sys, bo) == 0 && holds_fill(os, NULL, bo->vram_offset, bo->size, 0x4321));
    CHECK(xe_migrate_copy(&xe, bo, sys2) == 0 && holds_fill(os, sys2->vaddr, 0, bo->size, 0x4321));
    CHECK(around_intact(os, bo, &ar) && os->errors_logged == 0 && os->stale_tlb_uses == 0);
    xe_bo_put(&xe, bo);
    xe_bo_put(&xe, sys);
    xe_bo_put(&xe, sys2);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* the metadata left alone: no such command is sent, and video memory is blitted in smaller steps */
    opt = (struct xe_options){ .mig_no_ccs = 1 };
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, &opt);
    if (!os)
        return;
    m = xe.migrate;
    CHECK(m->min_chunk_size == SZ_64K);
    bo = dirty_vram(os, &xe, SZ_1M + SZ_64K, 0xc3, 0x5a);
    sys = filled_sys(&xe, SZ_1M + SZ_64K, 0x99);
    if (!bo || !sys)
        return;
    i = m->jobs;
    CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == 0 && m->jobs == i + 1 && !bo->ccs_cleared);
    CHECK(vram_is(os, bo->vram_offset, bo->size, 0) && ccs_is(os, bo->vram_offset, bo->size, 0x5a));
    CHECK(xe_migrate_copy(&xe, sys, bo) == 0 && holds_fill(os, NULL, bo->vram_offset, bo->size, 0x99));
    CHECK(ccs_is(os, bo->vram_offset, bo->size, 0x5a) && os->ccs_blits == 0 && m->ccs_blits == 0);
    xe_bo_put(&xe, bo);
    xe_bo_put(&xe, sys);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* the context registers not loaded: BLIT_CCTL stays as the engine came out of reset */
    opt = (struct xe_options){ .mig_no_lrc_regs = 1 };
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, &opt);
    if (!os)
        return;
    CHECK(os->lri_writes == 0 && mock_peek32(os, 0x22204) == 0 && xe.migtest.probe_ok);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* without the copy engine's context no buffer for a process can be made in video memory */
    os = up_for_memory(&xe, 256ull * SZ_1M);
    if (!os)
        return;
    i = xe.vram_mgr.live;
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == -XE_ENODEV && !bo);
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_USER, &bo) == 0 && bo);
    xe_bo_put(&xe, bo);
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0 && bo);              /* the driver's own: as before */
    xe_bo_put(&xe, bo);
    CHECK(xe_migrate_clear(&xe, NULL, 1) == -XE_ENODEV && xe_migrate_copy(&xe, NULL, NULL) == -XE_ENODEV);
    CHECK(xe_migrate_probe(&xe, NULL, 0) == -XE_ENODEV && xe_migrate_init(&xe) == -XE_ENODEV);
    CHECK(xe.vram_mgr.live == i && xe.bos_live == 0 && os->errors_logged == 1);
    os->errors_logged = 0;
    xe_migrate_fini(&xe);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* The whole of level 5 on the model, as it will run on a card. */
static void check_migrate_run(struct xe_os *os, struct xe_device *xe, const struct xe_options *opt, bool small_bar)
{
    const struct xe_migtest *t = &xe->migtest;
    const struct xe_migrate *m = xe->migrate;
    const u64 size = (u64)(opt->mig_size_kb ? opt->mig_size_kb : 10304) << 10;
    const u32 units = (u32)(size / SZ_64K), samples = (units < 256 ? units : 256) * 3;
    /* what Linux's rule gives: 8 MiB at a time, video memory in whole MiB until less than one is left */
    const u64 chunk = opt->mig_no_ccs ? SZ_64K : SZ_1M;
    u32 passes = 0;
    u64 left;

    for (left = size; left; passes++) {
        u64 step = left < SZ_8M ? left : SZ_8M;

        if (step > chunk)
            step -= step % chunk;
        left -= step;
    }

    CHECK(xe->copytest.passed && xe->copytest.result[0] == xe->copytest.value[0] &&
          xe->copytest.result[1] == xe->copytest.value[1] && (xe->copytest.value[0] >> 20) == 0xc0b &&
          (xe->copytest.value[1] >> 20) == 0xc0c);
    CHECK(t->probe_ok && t->clear_ok && t->copy_ok && t->fresh_ok && t->probe_result == t->probe_value);
    CHECK(t->size == size && t->samples == samples && t->mismatches == 0 && t->fresh_same_place);
    CHECK(t->checks == 4 * samples + 2 * (u32)(size / 4) && t->jobs == 5);
    CHECK(t->dirty_beyond_bar == small_bar && t->mid_beyond_bar == small_bar);
    CHECK(t->passes[0] == passes && t->passes[1] == passes && t->passes[2] == passes && t->passes[3] == passes);
    CHECK(xe->memtest.rebind_ok && xe->selftest.passed);        /* levels 3 and 4 ran first */

    /* the copy engine's context is left in place, healthy, and is all that is left */
    CHECK(m && !m->failed && xe_migrate_ready(xe) && !xe->q && !xe->vm);
    if (!m)
        return;
    CHECK(m->jobs == 1 + 5 * passes && m->clears == 2 && m->copies == 3);
    CHECK(m->bytes_cleared == 2 * size && m->bytes_copied == 3 * size);
    CHECK(xe->guc.submission_state.queues == 1 && m->q->guc_id == 0 && mock_registered_contexts(os) == 1);
    CHECK(xe->bos_live == 2 && xe->pt_pool.tables == 1 && xe->vram_mgr.live == 3);

    /* what the model's copy engine did */
    CHECK(os->eng[MOCK_BCS].contexts_run == 1 + (int)m->jobs && os->eng[MOCK_BCS].batches_executed == 1 + 2 * (int)m->jobs);
    CHECK(os->blt_fills == 2 * (int)passes && os->blt_copies == 3 * (int)passes);
    CHECK(os->blt_bytes_filled == 2 * size && os->blt_bytes_copied == 3 * size);
    CHECK(os->ccs_blits == (opt->mig_no_ccs ? 0 : 3 * (int)passes) && os->ccs_unflushed == 0 && os->blt_mocs_bad == 0);
    CHECK(os->lri_writes == (opt->mig_no_lrc_regs ? 0 : 2) && os->lri_dropped == 0 && os->lri_foreign == 0);
    CHECK(os->blit_cctl_at_first_copy == (opt->mig_no_lrc_regs ? 0 : 0x0202));
    CHECK(os->eng[MOCK_BCS].tlb_flushes == 2 * (int)m->jobs && os->flush_dws == 2 * (int)m->jobs + 1);
    /* entries the engine wrote itself: the first job's, and one per page of system memory per copy */
    CHECK(m->ptes_emitted == 1 + (3 + (opt->mig_no_identity ? 5 : 0)) * (u32)(size / SZ_4K));
    CHECK(os->sdi_qwords == (int)m->ptes_emitted && (os->walks_vram[0] > 0 || !opt->mig_no_identity));
    CHECK(os->walks_compact > 0 && os->stale_tlb_uses == 0 && os->submits_while_running == 0);
    CHECK(os->exec_fail_reason == NULL && os->ct_refusals == 0 && os->errors_logged == 0 && os->gt_resets == 0);

    /* nothing reached the firmware's framebuffer, by BAR 2 or by either engine */
    CHECK(os->vram_fb_maps == 0 && os->fb_gpu_writes == 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
}

static void test_level5_migrate(void)
{
    static const struct { u64 bar2; struct xe_options opt; } variants[] = {
        { 256ull * SZ_1M, { 0 } },                          /* the test PC: 256 MiB of BAR for 8 GiB */
        { 0, { 0 } },                                       /* BAR 2 covers all of video memory */
        { 256ull * SZ_1M, { .mig_size_kb = 64 } },          /* one unit, one pass */
        { 256ull * SZ_1M, { .mig_size_kb = 1088 } },        /* a MiB and a remainder */
        { 256ull * SZ_1M, { .mig_size_kb = 24576 } },       /* more units than are sampled */
        { 256ull * SZ_1M, { .mig_no_ccs = 1 } },
        { 256ull * SZ_1M, { .mig_no_identity = 1, .mig_size_kb = 2112 } },
        { 256ull * SZ_1M, { .mig_no_lrc_regs = 1, .mig_size_kb = 128 } },
        { 256ull * SZ_1M, { .simple_ring = 1, .mig_size_kb = 128 } },
        { 256ull * SZ_1M, { .mem_keep = 1, .keep_context = 1, .mig_size_kb = 128 } },   /* put away first */
        { 256ull * SZ_1M, { .mem_no_scratch = 1, .mem_big_mb = 1024, .mig_size_kb = 128 } },
    };
    unsigned int i;
    int run;

    for (i = 0; i < ARRAY_SIZE(variants); i++) {
        struct xe_os *os = fresh3();
        struct xe_device xe;
        const u32 fb_before = fb_pte_checksum(os, MOCK_FB_GGTT);

        if (variants[i].bar2)
            os->bar_len[2] = variants[i].bar2;
        xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
        xe_device_set_options(&xe, &variants[i].opt);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_MIG_FRESH))
            return;
        check_migrate_run(os, &xe, &variants[i].opt, variants[i].bar2 != 0);
        /* two contexts at once in the second test; over the whole run each ID was registered and given back */
        CHECK(os->contexts_registered == 6 && os->contexts_deregistered == 5);
        CHECK(fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);

        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0 && os->contexts_deregistered == 6 && fb_pte_checksum(os, MOCK_FB_GGTT) == fb_before);
        mock_destroy(os);
    }

    /* runs can be repeated on one card: video memory is as dirty as the last run left it */
    {
        struct xe_os *os = fresh3();
        const struct xe_options opt = { .mig_size_kb = 1024 };
        struct xe_device xe;

        os->bar_len[2] = 256ull * SZ_1M;
        for (run = 0; run < 3; run++) {
            xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
            xe_device_set_options(&xe, &opt);
            CHECK(xe_device_probe(&xe) == 0);
            if (!brought_up(os, &xe, XE_STAGE_MIG_FRESH))
                return;
            CHECK(xe.migtest.fresh_ok && xe.migrate->jobs == 6 && os->blt_fills == 2 * (run + 1));
            xe_device_remove(&xe);
            check_clean(os, &xe);
        }
        CHECK(os->gt_resets == 0 && os->errors_logged == 0);
        mock_destroy(os);
    }

    /* stopping after each stage leaves a state that can be undone */
    {
        enum xe_stage stage;

        for (stage = XE_STAGE_ENGINE_BCS; stage < XE_STAGE_MIG_FRESH; stage++) {
            struct xe_device xe;
            const struct xe_options opt = { .mig_size_kb = 256 };
            struct xe_os *os = up_to_stage(&xe, stage, &opt);

            if (!os)
                return;
            CHECK(mock_peek32(os, 0x2229c) & GFX_DISABLE_LEGACY_MODE);
            CHECK(xe.copytest.passed == (stage >= XE_STAGE_COPY_BATCH) && !xe.copytest.q[0] && !xe.copytest.q[1]);
            CHECK(!!xe.migrate == (stage >= XE_STAGE_MIGRATE) && xe.migtest.probe_ok == (stage >= XE_STAGE_MIGRATE));
            CHECK(xe.migtest.clear_ok == (stage >= XE_STAGE_MIG_CLEAR) && !!xe.q == (stage >= XE_STAGE_MIG_CLEAR));
            CHECK(xe.migtest.copy_ok == (stage >= XE_STAGE_MIG_COPY) && !xe.migtest.fresh_ok);
            CHECK(xe.guc.submission_state.queues == (stage >= XE_STAGE_MIG_CLEAR ? 2u : stage >= XE_STAGE_MIGRATE));
            CHECK(mock_registered_contexts(os) == (int)xe.guc.submission_state.queues);
            CHECK(xe.fw[XE_FW_GT].ref == 0 && xe.fw[XE_FW_RENDER].ref == 0 && os->errors_logged == 0);
            xe_device_remove(&xe);
            check_clean(os, &xe);
            CHECK(os->gt_resets == 0);
            mock_destroy(os);
        }
    }

    /* levels below 5 do none of it: the copy engine is not touched */
    {
        struct xe_os *os = fresh3();
        struct xe_device xe;

        xe_device_init(&xe, os, XE_LEVEL_MEMORY);
        CHECK(xe_device_probe(&xe) == 0);
        if (!brought_up(os, &xe, XE_STAGE_MEM_REBIND))
            return;
        CHECK(mock_peek32(os, 0x2229c) == 0 && mock_peek32(os, 0x22080) == 0 && mock_peek32(os, 0x220c4) == 0);
        CHECK(!xe.migrate && !xe.copytest.passed && os->eng[MOCK_BCS].contexts_run == 0 && os->flush_dws == 0);
        CHECK(os->blt_fills == 0 && os->ccs_blits == 0 && os->lri_writes == 0);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        mock_destroy(os);
    }
}

/* A level 5 run that must stop at a stage. The device is left as it stopped, for the caller to look at. */
static void expect_stop5(struct xe_os *os, struct xe_device *xe, const struct xe_options *opt, enum xe_stage failed,
                         int error)
{
    int ret;

    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(xe, os, XE_LEVEL_MIGRATE);
    if (opt)
        xe_device_set_options(xe, opt);
    ret = xe_device_probe(xe);
    CHECK(ret == error);
    CHECK(xe->failed == failed);
    CHECK(os->errors_logged > 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    CHECK(!xe->q && !xe->vm && !xe->copytest.q[0] && !xe->copytest.q[1]);  /* a failed test leaves no context of its own */
    CHECK(xe->bos_live == (xe->migrate ? 2u : 0u));                         /* nor a buffer */
    if (ret != error || xe->failed != failed)
        printf("    stopped at %s with %d, expected %s with %d%s%s\n", xe_stage_name(xe->failed), ret,
               xe_stage_name(failed), error, os->exec_fail_reason ? "; model engine: " : "",
               os->exec_fail_reason ? os->exec_fail_reason : "");
}

static void done5(struct xe_os *os, struct xe_device *xe)
{
    xe_device_remove(xe);
    check_clean(os, xe);
    mock_destroy(os);
}

/* A batch in the global GTT on one engine, by itself: registered, run, waited for, taken back. */
static int run_ggtt_batch(struct xe_device *xe, struct xe_hw_engine *hwe, const u32 *cmds, u32 count)
{
    const u32 failures = xe->guc.ct.fast_req_failures;
    struct xe_exec_queue *q = NULL;
    struct xe_bo *batch = NULL;
    u32 seqno;
    int ret;

    CHECK(xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch) == 0 && batch);
    CHECK(xe_exec_queue_create(xe, hwe, NULL, EXEC_QUEUE_FLAG_KERNEL, &q) == 0 && q);
    if (!batch || !q)
        return -1;
    memcpy(batch->vaddr, cmds, count * sizeof(u32));
    CHECK(xe_gt_fw_get(xe) == 0);
    ret = xe_guc_submit_register(xe, q);
    seqno = q->lrc.next_seqno++;
    xe_ring_ops_emit_job(xe, q, batch->ggtt, seqno);
    if (!ret)
        ret = xe_guc_submit_exec_queue(xe, q);
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, seqno, failures, 50);
    xe_gt_fw_put(xe);
    xe_gt_exec_queue_release(xe, q);
    xe_bo_put(xe, batch);
    return ret;
}

/* Level 5 paused before a stage, to break something behind the driver's back, and then that stage run. */
static void finish_broken5(struct xe_os *os, struct xe_device *xe, int (*stage)(struct xe_device *), int error,
                           int gt_resets)
{
    CHECK(stage(xe) == error);
    CHECK(os->errors_logged > 0);
    CHECK(!xe->q && !xe->vm && xe->bos_live == (xe->migrate ? 2u : 0u));
    xe_device_remove(xe);
    CHECK(os->gt_resets == gt_resets);
    check_clean(os, xe);
    mock_destroy(os);
}

static void test_level5_failures(void)
{
    const struct xe_options small = { .mig_size_kb = 192 };
    struct xe_device xe;
    struct xe_os *os;
    int n, first_dma, first_heap, dma_end, heap_end;

    /* no copy engine in the list (the experiment that describes only the render engine to the GuC) */
    os = fresh3();
    os->guc_accepts_fewer_engines = true;
    {
        const struct xe_options opt = { .only_rcs = 1 };

        expect_stop5(os, &xe, &opt, XE_STAGE_ENGINE_BCS, -XE_ENODEV);
        CHECK(mock_peek32(os, 0x2229c) == 0);
    }
    done5(os, &xe);

    /* the copy engine never runs anything: the render engine's half of the test is fine, the other times out */
    os = fresh3();
    os->bcs_hang = true;
    {
        const struct xe_options opt = { .batch_timeout_ms = 50 };

        expect_stop5(os, &xe, &opt, XE_STAGE_COPY_BATCH, -XE_ETIMEDOUT);
        CHECK(!xe.copytest.passed && xe.copytest.result[0] == xe.copytest.value[0] && xe.copytest.result[1] == 0);
        CHECK(os->eng[MOCK_BCS].contexts_run == 0 && os->gt_resets == 0);
        CHECK(os->contexts_registered == os->contexts_deregistered);       /* both were still given back */
    }
    done5(os, &xe);

    /* the copy engine left in legacy mode behind the driver's back */
    os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    if (!os)
        return;
    mock_poke32(os, 0x2229c, 0);
    xe.opt.batch_timeout_ms = 50;
    finish_broken5(os, &xe, xe_gt_copy_batch, -XE_ETIMEDOUT, 0);

    /* each engine has its own commands: one of the other's is an engine reset, reported for that context */
    os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    if (!os)
        return;
    {
        const u32 store[5] = { 0x10400002, xe.gt.hw_engines[XE_HW_ENGINE_RCS0].hwsp_ggtt + 0x800, 0, 0x1234, 0x05000000 };
        const u32 pipe_control[7] = { 0x7a000004, 0, 0, 0, 0, 0, 0x05000000 };
        const u32 flush_dw[5] = { 0x13000002, 0, 0, 0, 0x05000000 };
        const u32 fill[17] = { 0x5110000e, 0x00400fff, 0, 0x00010400, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x05000000 };
        struct xe_hw_engine *rcs = &xe.gt.hw_engines[XE_HW_ENGINE_RCS0], *bcs = &xe.gt.hw_engines[XE_HW_ENGINE_BCS0];

        CHECK(run_ggtt_batch(&xe, bcs, store, 5) == 0 && run_ggtt_batch(&xe, rcs, store, 5) == 0);
        CHECK(run_ggtt_batch(&xe, bcs, flush_dw, 5) == 0 && run_ggtt_batch(&xe, rcs, pipe_control, 7) == 0);
        CHECK(os->errors_logged == 0 && xe.guc.resets_seen == 0);
        CHECK(run_ggtt_batch(&xe, bcs, pipe_control, 7) == -XE_EIO && xe.guc.resets_seen == 1);
        CHECK(run_ggtt_batch(&xe, rcs, flush_dw, 5) == -XE_EIO && xe.guc.resets_seen == 2);
        CHECK(run_ggtt_batch(&xe, rcs, fill, 17) == -XE_EIO && xe.guc.resets_seen == 3);
        CHECK(os->errors_logged == 3 && os->blt_fills == 0 && os->gt_resets == 0);
        CHECK(xe.guc.submission_state.queues == 0 && mock_registered_contexts(os) == 0);
        os->errors_logged = 0;
    }
    done5(os, &xe);

    /* the GuC refuses the second context */
    os = up_to_stage(&xe, XE_STAGE_ENGINE_BCS, NULL);
    if (!os)
        return;
    os->guc_refuse_register = true;
    finish_broken5(os, &xe, xe_gt_copy_batch, -XE_EPROTO, 1);       /* nor would it confirm a clean release */

    /* a store in the copy engine's batch goes nowhere: its job completes, the value is not there */
    os = fresh3();
    os->bcs_store_lost = true;
    expect_stop5(os, &xe, NULL, XE_STAGE_COPY_BATCH, -XE_EIO);
    CHECK(xe.copytest.result[0] == xe.copytest.value[0] && xe.copytest.result[1] == 0 && xe.guc.resets_seen == 0);
    CHECK(os->eng[MOCK_BCS].contexts_run == 1 && os->eng[MOCK_BCS].batches_executed == 1);
    done5(os, &xe);

    /* the engine works, but its context's first job (an entry written, then used) does not: nothing stays */
    os = up_to_stage(&xe, XE_STAGE_COPY_BATCH, NULL);
    if (!os)
        return;
    os->bcs_hang = true;
    xe.opt.batch_timeout_ms = 50;
    CHECK(xe_gt_migrate_setup(&xe) == -XE_ETIMEDOUT && os->errors_logged > 0 && !xe.migtest.probe_ok);
    CHECK(!xe.migrate && xe.bos_live == 0 && xe.guc.submission_state.queues == 0 && xe.pt_pool.tables == 0);
    CHECK(mock_registered_contexts(os) == 0 && os->contexts_registered == os->contexts_deregistered);
    CHECK(os->gt_resets == 0);
    done5(os, &xe);

    /* ... or completes without the value having arrived */
    os = up_to_stage(&xe, XE_STAGE_COPY_BATCH, NULL);
    if (!os)
        return;
    os->bcs_store_lost = true;
    CHECK(xe_gt_migrate_setup(&xe) == -XE_EIO && os->errors_logged > 0 && !xe.migtest.probe_ok);
    CHECK(xe.migtest.probe_result == 0 && xe.guc.cat_errors_seen == 0 && xe.guc.resets_seen == 0);
    CHECK(!xe.migrate && xe.bos_live == 0 && xe.guc.submission_state.queues == 0 && mock_registered_contexts(os) == 0);
    done5(os, &xe);

    /* BAR 2 cannot be mapped for its tables */
    os = up_to_stage(&xe, XE_STAGE_COPY_BATCH, NULL);
    if (!os)
        return;
    os->vram_map_fail = true;
    finish_broken5(os, &xe, xe_gt_migrate_setup, -XE_ENOMEM, 0);

    /* its tables never reach the card: the first job faults, and the GuC says so */
    os = up_to_stage(&xe, XE_STAGE_COPY_BATCH, NULL);
    if (!os)
        return;
    os->vram_writes_lost = true;
    finish_broken5(os, &xe, xe_gt_migrate_setup, -XE_EIO, 0);
    CHECK(xe.guc.cat_errors_seen == 1);

    /* the fill stops a row short: the last sample of each pass is still there */
    os = fresh3();
    os->blt_fill_short = true;
    expect_stop5(os, &xe, NULL, XE_STAGE_MIG_CLEAR, -XE_EIO);
    CHECK(xe.migtest.mismatches == 3 && xe.migrate && !xe.migrate->failed);
    done5(os, &xe);

    /*
     * a fill that leaves the very last page of the buffer alone, in a buffer of more units than are sampled: the
     * last unit is always among the samples
     */
    {
        const struct xe_options big = { .mig_size_kb = 24576 };
        struct xe_bo *bo = NULL;

        os = up_to_stage(&xe, XE_STAGE_MIGRATE, &big);
        if (!os)
            return;
        CHECK(xe_bo_create(&xe, 24576ull << 10, XE_BO_FLAG_VRAM, &bo) == 0 && bo);      /* where the test's will be */
        if (!bo)
            return;
        os->blt_fill_skip_page = bo->vram_offset + bo->size - SZ_4K;
        xe_bo_put(&xe, bo);
        CHECK(xe_gt_migrate_clear(&xe) == -XE_EIO && !xe.migtest.clear_ok && os->errors_logged > 0);
        CHECK(xe.migtest.samples == 768 && xe.migtest.mismatches == 1 && os->blt_fills == 3);
        done5(os, &xe);
    }

    /* a copy that changes one byte in every page: the round trip shows it */
    os = fresh3();
    os->blt_copy_garbles = true;
    expect_stop5(os, &xe, &small, XE_STAGE_MIG_COPY, -XE_EIO);
    CHECK(xe.migtest.clear_ok && !xe.migtest.copy_ok && xe.migtest.mismatches == 192 / 4);
    done5(os, &xe);

    /*
     * a copy that reverses the bytes of every dword: there and back gives the original, so the round trip alone
     * would pass. The render engine's look at the copy in video memory is what catches it.
     */
    os = fresh3();
    os->blt_copy_swaps = true;
    expect_stop5(os, &xe, &small, XE_STAGE_MIG_COPY, -XE_EIO);
    CHECK(xe.migtest.clear_ok && !xe.migtest.copy_ok && xe.migtest.mismatches == 9 && xe.migtest.passes[2] == 0);
    done5(os, &xe);

    /* the metadata is not written at all: nothing in the driver can see that (only the model can) */
    os = fresh3();
    os->ccs_ignored = true;
    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
    xe_device_set_options(&xe, &small);
    CHECK(xe_device_probe(&xe) == 0 && xe.migtest.fresh_ok && os->ccs_blits == 3);
    CHECK(!ccs_is(os, xe.migtest.mid_offset, xe.migtest.size, 0));
    done5(os, &xe);

    /*
     * a fill that leaves one dword behind in every 64 KiB, where no sample is: only the look at every dword of the
     * new buffer, through the copy engine, shows it
     */
    os = up_to_stage(&xe, XE_STAGE_MIG_COPY, &small);
    if (!os)
        return;
    os->blt_fill_leaves_word = true;
    CHECK(xe_gt_migrate_fresh(&xe) == -XE_EIO && !xe.migtest.fresh_ok && xe.migtest.fresh_same_place);
    CHECK(xe.migtest.mismatches == 3 && os->errors_logged > 0 && !xe.q && !xe.vm && xe.bos_live == 2);
    done5(os, &xe);

    /*
     * the copy engine's own map of video memory is off by 16 MiB where the new buffer lies. Its clear and its copy
     * out both miss by the same amount, so every dword it brings back is zero; the render engine, through page
     * tables of its own, finds the old data still there.
     */
    os = up_to_stage(&xe, XE_STAGE_MIG_COPY, &small);
    if (!os)
        return;
    {
        u64 *t = (u64 *)(void *)mock_vram(os, xe.migrate->pt_bo->vram_offset);
        const unsigned int e = (unsigned int)((xe.migtest.mid->vram_offset - (7ull << 30)) / SZ_2M);

        t[30 * 512 + e] = t[30 * 512 + e - 8];
    }
    CHECK(xe_gt_migrate_fresh(&xe) == -XE_EIO && !xe.migtest.fresh_ok && xe.migtest.fresh_same_place);
    CHECK(xe.migtest.mismatches == 9 && os->errors_logged > 0 && !xe.q && !xe.vm && xe.bos_live == 2);
    done5(os, &xe);

    /* the new buffer does not come to lie where the data was: the stage says it proves nothing, and fails */
    os = up_to_stage(&xe, XE_STAGE_MIG_COPY, &small);
    if (!os)
        return;
    xe.migtest.size -= SZ_64K;
    CHECK(xe_gt_migrate_fresh(&xe) == -XE_EIO && !xe.migtest.fresh_ok && !xe.migtest.fresh_same_place);
    CHECK(os->errors_logged == 1 && !xe.q && !xe.vm && xe.bos_live == 2);
    done5(os, &xe);

    /* the control: a buffer for a process that is not cleared holds the last one's data, and the test says so */
    os = fresh3();
    {
        const struct xe_options opt = { .mig_no_clear = 1, .mig_size_kb = 192 };

        expect_stop5(os, &xe, &opt, XE_STAGE_MIG_FRESH, -XE_EIO);
        CHECK(xe.migtest.copy_ok && !xe.migtest.fresh_ok && xe.migtest.fresh_same_place);
        CHECK(xe.migtest.mismatches == 9 + 192 * 1024 / 4 && os->blt_fills == 1);
    }
    done5(os, &xe);

    /* the copy engine stops in the middle of the tests: the operation fails, and nothing more is asked of the context */
    os = up_to_stage(&xe, XE_STAGE_MIG_CLEAR, &small);
    if (!os)
        return;
    os->bcs_hang = true;
    xe.opt.batch_timeout_ms = 50;
    CHECK(xe_gt_migrate_copy(&xe) == -XE_ETIMEDOUT);
    CHECK(xe.migrate && xe.migrate->failed && !xe_migrate_ready(&xe) && !xe.q && !xe.vm && xe.bos_live == 2);
    {
        struct xe_bo *bo = NULL, *sys = NULL;
        const u32 live = xe.vram_mgr.live;

        os->errors_logged = 0;
        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0 && bo);
        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM, &sys) == 0 && sys);
        CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_ECANCELED);
        CHECK(xe_migrate_copy(&xe, sys, bo) == -XE_ECANCELED && xe_migrate_probe(&xe, sys, 1) == -XE_ECANCELED);
        xe_bo_put(&xe, bo);
        xe_bo_put(&xe, sys);
        /* and no buffer for a process can be made: it could not be cleared */
        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == -XE_ENODEV && !bo);
        CHECK(xe.vram_mgr.live == live && xe.bos_live == 2 && os->errors_logged == 0);
    }
    xe_device_remove(&xe);
    check_clean(os, &xe);
    CHECK(os->gt_resets == 0);                              /* the GuC still took both contexts back */
    mock_destroy(os);

    /* a clear that fails inside xe_bo_create: the buffer is not handed out, and its memory goes back */
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, NULL);
    if (!os)
        return;
    {
        struct xe_bo *bo = NULL;
        const u32 live = xe.vram_mgr.live;
        const u64 avail = xe.vram_mgr.avail;

        os->bcs_hang = true;
        xe.opt.batch_timeout_ms = 50;
        CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == -XE_ETIMEDOUT && !bo);
        CHECK(xe.vram_mgr.live == live && xe.vram_mgr.avail == avail && xe.bos_live == 2 && os->errors_logged > 0);
        CHECK(xe.migrate->failed);
    }
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* the identity map loses the entry for the buffer's part of video memory: a fault, reported by the GuC */
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, NULL);
    if (!os)
        return;
    {
        struct xe_bo *bo = NULL;
        u64 *t = (u64 *)(void *)mock_vram(os, xe.migrate->pt_bo->vram_offset);

        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0 && bo);
        if (!bo)
            return;
        t[30 * 512 + (unsigned int)((bo->vram_offset - (7ull << 30)) / SZ_2M)] = 0;
        CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_EIO);
        CHECK(xe.guc.cat_errors_seen == 1 && xe.migrate->failed && !bo->ccs_cleared && os->errors_logged > 0);
        xe_bo_put(&xe, bo);
    }
    xe_device_remove(&xe);
    check_clean(os, &xe);
    CHECK(os->gt_resets == 0);
    mock_destroy(os);

    /* a slot's directory entry is gone: the copy of system memory faults where the identity map would not */
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, NULL);
    if (!os)
        return;
    {
        struct xe_bo *bo = NULL, *sys = NULL;
        u64 *t = (u64 *)(void *)mock_vram(os, xe.migrate->pt_bo->vram_offset);

        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0 && bo);
        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM, &sys) == 0 && sys);
        if (!bo || !sys)
            return;
        CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == 0);
        t[28 * 512 + 1] = 0;
        CHECK(xe_migrate_copy(&xe, sys, bo) == -XE_EIO && xe.guc.cat_errors_seen == 1 && xe.migrate->failed);
        xe_bo_put(&xe, bo);
        xe_bo_put(&xe, sys);
    }
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);

    /* the GuC goes silent with the copy engine's context registered: nothing confirms its release, so the GT is reset */
    os = up_to_stage(&xe, XE_STAGE_MIGRATE, NULL);
    if (!os)
        return;
    os->ct_drop_replies = true;
    xe_device_remove(&xe);
    CHECK(os->errors_logged > 0 && os->gt_resets == 1);
    check_clean(os, &xe);
    mock_destroy(os);

    /*
     * the GT has to be reset to get one context off the card: the copy engine's context is gone with it, the
     * driver knows, and nothing more is asked of it
     */
    os = up_to_stage(&xe, XE_STAGE_MIG_CLEAR, &small);
    if (!os)
        return;
    os->ct_drop_replies = true;
    xe_gt_exec_queue_release(&xe, xe.q);
    xe.q = NULL;
    CHECK(os->gt_resets == 1 && xe.migrate->failed && !xe_migrate_ready(&xe));
    CHECK(!(xe.migrate->q->state & (EXEC_QUEUE_STATE_REGISTERED | EXEC_QUEUE_STATE_ENABLED)));
    {
        struct xe_bo *bo = NULL;

        os->errors_logged = 0;
        CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_VRAM, &bo) == 0 && bo);
        CHECK(xe_migrate_clear(&xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL) == -XE_ECANCELED && os->errors_logged == 0);
        xe_bo_put(&xe, bo);
    }
    xe_device_remove(&xe);
    CHECK(os->gt_resets == 1);
    check_clean(os, &xe);
    mock_destroy(os);

    /* ... and with the tests' render-engine context registered as well: one reset takes both off the card */
    os = up_to_stage(&xe, XE_STAGE_MIG_CLEAR, &small);
    if (!os)
        return;
    os->ct_drop_replies = true;
    xe_device_remove(&xe);
    CHECK(os->errors_logged > 0 && os->gt_resets == 1);
    check_clean(os, &xe);
    mock_destroy(os);

    /* out of system memory at each allocation of level 5, and out of bookkeeping memory at each */
    os = fresh3();
    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(&xe, os, XE_LEVEL_MEMORY);
    CHECK(xe_device_probe(&xe) == 0);
    first_dma = os->dma_allocs;
    first_heap = os->heap_allocs;
    xe_device_remove(&xe);
    xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
    xe_device_set_options(&xe, &small);
    os->dma_allocs = os->heap_allocs = 0;
    CHECK(xe_device_probe(&xe) == 0);
    dma_end = os->dma_allocs;
    heap_end = os->heap_allocs;
    xe_device_remove(&xe);
    mock_destroy(os);
    CHECK(dma_end - first_dma == 1 + 6 + 2 + 2 + 2 && heap_end > first_heap + 30);
    for (n = first_dma; n < dma_end; n++) {
        os = fresh3();
        os->dma_fail_after = n;
        os->bar_len[2] = 256ull * SZ_1M;
        xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
        xe_device_set_options(&xe, &small);
        CHECK(xe_device_probe(&xe) == -XE_ENOMEM && xe.failed >= XE_STAGE_ENGINE_BCS && os->errors_logged > 0);
        CHECK(!xe.q && !xe.vm && xe.bos_live == (xe.migrate ? 2u : 0u));
        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0);
        mock_destroy(os);
    }
    for (n = first_heap; n < heap_end; n++) {
        os = fresh3();
        os->heap_fail_after = n;
        os->bar_len[2] = 256ull * SZ_1M;
        xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
        xe_device_set_options(&xe, &small);
        CHECK(xe_device_probe(&xe) == -XE_ENOMEM && xe.heap_fail == 1 && xe.failed >= XE_STAGE_COPY_BATCH);
        CHECK(!xe.q && !xe.vm && xe.bos_live == (xe.migrate ? 2u : 0u));
        xe_device_remove(&xe);
        check_clean(os, &xe);
        CHECK(os->gt_resets == 0);
        mock_destroy(os);
    }
}

/* Level 5 with Intel's actual image. */
static void test_real_firmware_level5(const char *path)
{
    FILE *f = fopen(path, "rb");
    struct xe_os *os;
    struct xe_device xe;
    void *data;
    long len;

    if (!f) {
        printf("    (skipped: %s not present)\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)len);
    CHECK(fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);

    os = mock_create();
    os->verbose = g_verbose;
    os->bar_len[2] = 256ull * SZ_1M;
    mock_set_hwconfig(os, a750_hwconfig, ARRAY_SIZE(a750_hwconfig));
    mock_set_firmware(os, data, (size_t)len);
    xe_device_init(&xe, os, XE_LEVEL_MIGRATE);
    CHECK(xe_device_probe(&xe) == 0);
    if (brought_up(os, &xe, XE_STAGE_MIG_FRESH)) {
        CHECK(xe.migtest.fresh_ok && xe.copytest.passed);
        xe_device_remove(&xe);
        check_clean(os, &xe);
        mock_destroy(os);
    }
    free(data);
}

#include "test_level6.h"
#include "test_level7.h"
#include "test_level8.h"
#include "test_level9.h"
#include "test_metal.h"
#include "test_metal2.h"
#include "test_metal3.h"
#include "test_metal4.h"
#include "test_metal5.h"
#include "test_metal6.h"
#include "test_metal7.h"
#include "test_pipe.h"
#include "test_boot.h"
#include "test_cursor.h"
#include "arcxefb_modes.h"
#include "arcxe_hotplug.h"
#include "test_display.h"
#include "test_flip.h"
#include "test_hdmi.h"
#include "test_scaled.h"
#include "test_pm.h"
#include "test_media.h"
#include "test_huc.h"

#define RUN(t)                                              \
    do {                                                    \
        const int checks_before_ = g_checks;                \
                                                            \
        g_test_failed = 0;                                  \
        printf("  %s\n", #t);                               \
        g_bail_armed = 1;                                   \
        if (!setjmp(g_bail)) {                              \
            t;                                              \
        }                                                   \
        g_bail_armed = 0;                                   \
        if (g_verbose)                                      \
            printf("    (%d checks)\n", g_checks - checks_before_);    \
        printf("    %s\n", g_test_failed ? "FAIL" : "ok"); \
    } while (0)

int main(int argc, char **argv)
{
    const char *real_fw = "tests/host/fw/dg2_guc_70.bin";
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);       /* so the output survives if a broken driver crashes the run */
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v"))
            g_verbose = 1;
        else
            real_fw = argv[i];
    }
    g_fw = mock_make_firmware(SZ_64K * 4, 384, 70, 36, 0, &g_fw_size);

    printf("ArcXe core on the DG2 model\n");
    RUN(test_pure_functions());
    RUN(test_level1_reads_only());
    RUN(test_level2_guc_and_hwconfig());
    RUN(test_ggtt_avoids_firmware_plane());
    RUN(test_small_bar());
    RUN(test_second_start_finds_wopcm_locked());
    RUN(test_failures());
    RUN(test_framebuffer_decisions());
    RUN(test_trace_guard());
    RUN(test_desktop_guard());
    RUN(test_level3_pure_functions());
    RUN(test_level3_first_batch());
    RUN(test_level3_ggtt_batch());
    RUN(test_level3_experiments());
    RUN(test_level3_leaves_lower_levels_alone());
    RUN(test_level3_stop_after_each_stage());
    RUN(test_ct_wraps());
    RUN(test_ct_requests());
    RUN(test_level3_failures());
    RUN(test_level3_broken_contexts());
    RUN(test_vram_manager());
    RUN(test_buffer_objects());
    RUN(test_address_space());
    RUN(test_level4_memory());
    RUN(test_level4_failures());
    RUN(test_guc_id_mgr());
    RUN(test_exec_queues());
    RUN(test_level5_pure_functions());
    RUN(test_migrate());
    RUN(test_migrate_options());
    RUN(test_level5_migrate());
    RUN(test_level5_failures());
    RUN(test_default_lrc());
    RUN(test_level6_clients());
    RUN(test_level6_failures());
    RUN(test_client_calls());
    RUN(test_client_jobs());
    RUN(test_client_robustness());
    RUN(test_level7_interrupts());
    RUN(test_level7_controls());
    RUN(test_level7_failures());
    RUN(test_irq_handler());
    RUN(test_irq_waits());
    RUN(test_level7_clients());
    RUN(test_level7_teardown());
    RUN(test_level7_bridge());
    /* the tests of clients once more, on a device whose waits sleep until the card's interrupt */
    g_irq_mode = 1;
    RUN(test_client_calls());
    RUN(test_client_jobs());
    RUN(test_client_robustness());
    g_irq_mode = 0;
    RUN(test_rtp());
    RUN(test_step());
    RUN(test_wa_tables());
    RUN(test_reg_sr_state());
    RUN(test_lrc_state_helpers());
    RUN(test_mocs());
    RUN(test_level8_state());
    RUN(test_level8_controls());
    RUN(test_guc_pc());
    RUN(test_job_timer());
    RUN(test_level8_failures());
    RUN(test_guc_regset_steering());
    RUN(test_level8_go_on());
    RUN(test_level8_bridge());
    /* (the calls one by one first, then all of them in the order Mesa makes them) */
    RUN(test_level9_split());
    RUN(test_level9_timelines());
    RUN(test_level9_transfers());
    RUN(test_level9_binds());
    RUN(test_low_latency());
    RUN(test_level9_userptr());
    RUN(test_level9_misc());
    RUN(test_level9_more());
    RUN(test_level9_anv());
    /* ... and where waits sleep until the card's interrupt */
    g_irq_mode = 1;
    RUN(test_level9_timelines());
    RUN(test_level9_transfers());
    RUN(test_level9_binds());
    RUN(test_level9_userptr());
    RUN(test_level9_more());
    RUN(test_level9_anv());
    g_irq_mode = 0;
    RUN(test_metal_service());
    RUN(test_metal_gate());
    RUN(test_metal_library());
    RUN(test_metal_formats());
    RUN(test_metal_spirv());
    RUN(test_metal_bind());
    RUN(test_metal_push_to_uniform());
    RUN(test_metal_nonuniform());
    RUN(test_metal_bind_arrays());
    RUN(test_metal_bind_sampler_array());
    RUN(test_metal_heap());
    RUN(test_metal_ids());
    RUN(test_metal_id_bytes());
    RUN(test_metal_arg_layout());
    RUN(test_metal_arg_types());
    RUN(test_metal_bind_argbuf());
    RUN(test_metal_surface());
    RUN(test_metal_anisotropy());
    RUN(test_metal_simd_groups());
    RUN(test_metal_gate_early());
    RUN(test_metal_gate_file());
    RUN(test_metal_headless());
    RUN(test_metal_events());
    RUN(test_metal_surface_more());
    RUN(test_metal_store());
    RUN(test_metal_tess());
    RUN(test_metal_mesh());
    RUN(test_metal_rays());
    RUN(test_metal_texels());
    RUN(test_metal_varyings());
    RUN(test_pipe_agdc());
    RUN(test_pipe_switch());
    RUN(test_pipe_presentment());
    RUN(test_pipe_copy());
    RUN(test_pipe_transactions());
    RUN(test_pipe_marks());
    RUN(test_cursor());
    RUN(test_edid());
    RUN(test_vbt());
    RUN(test_display_math());
    RUN(test_display_modeset());
    RUN(test_display_modes());
    RUN(test_display_failures());
    RUN(test_display_lane_reversal());
    RUN(test_display_takeover());
    RUN(test_display_inplace());
    RUN(test_display_two_heads());
    RUN(test_fb_modes());
    RUN(test_display_hotplug());
    RUN(test_display_sleep_irq_tile4());
    RUN(test_flip_pipe());
    RUN(test_flip_display());
    RUN(test_flip_cursor());
    RUN(test_flip_client());
    RUN(test_hdmi_tables());
    RUN(test_hdmi_edid_and_table());
    RUN(test_display_three_heads());
    RUN(test_display_hdmi_alone());
    RUN(test_display_four_heads());
    RUN(test_scaled_modes());
    RUN(test_hotplug_decide());
    RUN(test_pipe_clients());
    RUN(test_pm_sleep_wake());
    RUN(test_pm_wake_fails());
    RUN(test_pm_straggler());
    RUN(test_pm_many_chunks());
    RUN(test_ccs0_and_pm());
    RUN(test_boot_session());
    RUN(test_media_bringup());
    RUN(test_media_off());
    RUN(test_media_hang());
    RUN(test_media_controls());
    RUN(test_media_sleep());
    RUN(test_huc_image());
    RUN(test_huc_load());
    RUN(test_huc_connection());
    RUN(test_huc_sleep());
    RUN(test_huc_failures());
    RUN(test_huc_foreign_memory());
    RUN(test_real_firmware(real_fw));
    RUN(test_real_firmware_level3(real_fw));
    RUN(test_real_firmware_level5(real_fw));
    RUN(test_real_firmware_level6(real_fw));
    RUN(test_real_firmware_level7(real_fw));
    RUN(test_real_firmware_level8(real_fw));

    printf("%d checks, %d failed\n", g_checks, g_failed);
    free(g_fw);
    return g_failed ? 1 : 0;
}
