/* SPDX-License-Identifier: MIT */
/*
 * The HuC firmware on the model (xe_huc.c, xe_heci.c): the card's GSC behind its HECI interface is given its
 * memory, restarts, and is asked to load the image; what a process is told; a second bring-up; a sleep; and every
 * way the model's GSC can refuse. Included by test_core.c after test_media.h.
 */
#include "xe_uc_fw_abi.h"

/* Level 8, the media stages and the HuC on a card the caller has prepared; `want`: the stage it must end at. */
static bool up_huc_on(struct xe_os *os, struct xe_device *xe, enum xe_stage want, const struct xe_options *extra)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    opt.media = 1;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    return brought_up(os, xe, want);
}

/* What a process is told of the HuC: 0 and its version, or the error. */
static int huc_query(struct xe_device *xe, struct xe_file *xef, struct drm_xe_query_uc_fw_version *v)
{
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION, .size = sizeof(*v), .data = UP(v) };

    memset(v, 0, sizeof(*v));
    v->uc_type = XE_QUERY_UC_TYPE_HUC;
    return UCALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, q);
}

static bool huc_place_kept(const struct xe_device *xe, u64 start, u64 size)
{
    u32 i;

    for (i = 0; i < xe->vram_mgr.nresv; i++)
        if (xe->vram_mgr.resv[i].start <= start && start + size <= xe->vram_mgr.resv[i].start + xe->vram_mgr.resv[i].size)
            return true;
    return false;
}

static void test_huc_image(void)
{
    struct xe_fw_version v = { 0 };
    const char *why = NULL;
    size_t size = 0;
    u8 *f = mock_make_huc(7, 10, 16, 3, &size);
    u16 build = 0;

    CHECK(xe_huc_image_check(f, size, &v, &build, &why) == 0 && v.major == 7 && v.minor == 10 && v.patch == 16 &&
          build == 3);
    /* what is not one: too short, another beginning, a directory that runs off the file, no manifest */
    CHECK(xe_huc_image_check(f, 8, &v, &build, &why) == -XE_ENOEXEC);
    f[0] ^= 1;
    CHECK(xe_huc_image_check(f, size, &v, &build, &why) == -XE_ENOEXEC);
    f[0] ^= 1;
    CHECK(xe_huc_image_check(f, 40, &v, &build, &why) == -XE_EPROTO);
    ((struct gsc_cpd_entry *)(f + sizeof(struct gsc_cpd_header_v2)))->name[0] = 'X';
    CHECK(xe_huc_image_check(f, size, &v, &build, &why) == -XE_EPROTO && why && strstr(why, "manifest"));
    free(f);
}

static void test_huc_load(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    const struct xe_huc *huc = &xe->huc;
    struct drm_xe_query_uc_fw_version v;
    struct uclient c;
    size_t size = 0;
    void *image = mock_make_huc(7, 10, 16, 3, &size);
    u64 place;
    unsigned int d;

    mock_set_huc(os, image, size);
    if (!up_huc_on(os, xe, XE_STAGE_MEDIA_HUC, NULL))
        return;
    /* the GSC was given its memory once, restarted, and loaded the image that lies where it was told */
    CHECK(huc->running && !huc->found_running && !huc->pxp_was_ready && huc->loads == 1 && !huc->failed_at);
    CHECK(huc->version.major == 7 && huc->version.minor == 10 && huc->version.patch == 16 && huc->build == 3);
    CHECK(os->gsc.mem_ready == 1 && os->gsc.restarts == 1 && os->gsc.huc_requests == 1 && os->gsc.huc_loads == 1 &&
          os->gsc.connects == 0 && os->gsc.resets == 2 && xe->heci.conn_fixed);
    if (os->gsc.violations)
        printf("    the model's GSC was misused %d times; first: %s\n", os->gsc.violations, os->gsc.first_violation);
    CHECK(os->gsc.violations == 0 && (mock_peek32(os, HUC_KERNEL_LOAD_INFO.addr) & HUC_LOAD_SUCCESSFUL));
    CHECK(huc->pxp_wait_us >= 300000 && huc->load_us >= huc->pxp_wait_us && huc->pxp_status == 0);
    CHECK(xe->heci.up && xe->heci.gsc_cap && xe->heci.major == 2 && xe->heci.minor == 2 && xe->heci.nclients == 3 &&
          xe->heci.stray == 0 && !xe->heci.failed_at);
    /* the PXP client was not on the list right after the restart: the GSC added it, and that was waited for */
    CHECK(xe->heci.added == 1 && os->gsc.adds == 1 && huc->client_wait_us > 0 && huc->client_wait_us < 100000);
    /* its place: the last 8 MiB the CPU reaches, kept out of use; the GSC's 4 MiB first, then the image */
    place = xe->vram_mgr.visible_size - XE_HUC_PLACE_BYTES;
    CHECK(huc->have_place && huc->place == place && huc_place_kept(xe, place, XE_HUC_PLACE_BYTES));
    CHECK(os->gsc.opmem_lo == (u32)place && os->gsc.opmem_hi == 0 && os->gsc.opmem_limit == (1024 | (1u << 31)));
    CHECK(!memcmp(mock_vram(os, place + XE_HUC_IMAGE_OFFSET), image, size) && *(u32 *)mock_vram(os, place) == 0);
    CHECK(xe->serving && xe->media.offered && os->errors_logged == 0 && os->asleep_accesses == 0 && os->fw2_gets == 1);
    for (d = 0; d < XE_FW_DOMAIN_COUNT; d++)
        CHECK(xe->fw[d].ref == 0);

    /* a process is told a HuC runs, and which */
    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    CHECK(huc_query(xe, c.xef, &v) == 0 && v.major_ver == 7 && v.minor_ver == 10 && v.patch_ver == 16);
    xe_file_close(xe, c.xef);

    /* taken down and brought up again, the card not having lost its power: the HuC is found running, the GSC is
     * asked nothing, and its memory is where it was */
    xe_device_remove(xe);
    CHECK(os->fw2_gets == 0);
    if (!up_huc_on(os, xe, XE_STAGE_MEDIA_HUC, NULL))
        return;
    CHECK(huc->running && huc->found_running && huc->place == place && os->gsc.mem_ready == 1 &&
          os->gsc.huc_requests == 1 && os->gsc.resets == 2 && os->gsc.violations == 0);

    /* ... and once more with the card saying no HuC is verified (as after a reset of the GT that cost it): the GSC
     * has its memory already, is not told again, and loads the image again */
    xe_device_remove(xe);
    mock_poke32(os, HUC_KERNEL_LOAD_INFO.addr, 0);
    if (!up_huc_on(os, xe, XE_STAGE_MEDIA_HUC, NULL))
        return;
    CHECK(huc->running && !huc->found_running && huc->pxp_was_ready && huc->pxp_wait_us == 0);
    CHECK(os->gsc.mem_ready == 1 && os->gsc.restarts == 1 && os->gsc.huc_requests == 2 && os->gsc.huc_loads == 2 &&
          os->gsc.violations == 0);
    done6(os, xe);
    free(image);
}

/* A GSC whose PXP client is not at a fixed address: a connection is made, and each side sends only on a credit. */
static void test_huc_connection(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    size_t size = 0;
    void *image = mock_make_huc(7, 10, 16, 3, &size);

    mock_set_huc(os, image, size);
    os->gsc.pxp_dynamic = true;
    if (!up_huc_on(os, xe, XE_STAGE_MEDIA_HUC, NULL))
        return;
    if (os->gsc.violations)
        printf("    the model's GSC was misused %d times; first: %s\n", os->gsc.violations, os->gsc.first_violation);
    CHECK(xe->huc.running && os->gsc.connects == 1 && os->gsc.huc_loads == 1 && os->gsc.violations == 0 &&
          !xe->heci.conn_fixed && os->errors_logged == 0);
    /* (the credit the GSC gave for the next command lies in its buffer: nobody has had to read it) */
    CHECK(xe->heci.tx_credits == 0 && os->gsc.credits_given == 1);
    done6(os, xe);
    free(image);
}

/* A sleep in which the card loses its power: the GSC starts anew and the HuC is gone; the wake brings both back. */
static void test_huc_sleep(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    struct drm_xe_query_uc_fw_version v;
    struct uclient c;
    size_t size = 0;
    void *image = mock_make_huc(7, 10, 16, 3, &size);

    mock_set_huc(os, image, size);
    if (!up_huc_on(os, xe, XE_STAGE_MEDIA_HUC, NULL))
        return;
    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    CHECK(xe_pm_suspend(xe) == 0);
    mock_power_cycle(os);
    CHECK(!(mock_peek32(os, HUC_KERNEL_LOAD_INFO.addr) & 1) && os->gsc.opmem_limit == 0);
    CHECK(xe_pm_resume(xe) == 0 && !xe->wedged);
    CHECK(xe->huc.running && xe->huc.loads == 2 && os->gsc.mem_ready == 2 && os->gsc.huc_loads == 2 &&
          os->gsc.violations == 0 && (mock_peek32(os, HUC_KERNEL_LOAD_INFO.addr) & 1));
    CHECK(huc_query(xe, c.xef, &v) == 0 && v.major_ver == 7);
    check_media_card(os, xe);

    /* a wake at which the GSC does not do it: said aloud, the device serves, and a process is told there is none */
    CHECK(xe_pm_suspend(xe) == 0);
    mock_power_cycle(os);
    os->gsc.refuse_huc = true;
    CHECK(xe_pm_resume(xe) == 0 && !xe->wedged && !xe->huc.running && xe->huc.failed_at && os->errors_logged > 0);
    CHECK(huc_query(xe, c.xef, &v) == -XE_ENODEV && xe->media.offered);
    xe_file_close(xe, c.xef);
    done6(os, xe);
    free(image);
}

/* Every way it does not come to a HuC: the video engines are offered all the same, and a process is told. */
static void test_huc_failures(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct drm_xe_query_uc_fw_version v;
    size_t size = 0;
    void *image = mock_make_huc(7, 10, 16, 3, &size);
    static const char *const what[] = { "no file", "not asked for", "a dead interface", "an old bus protocol",
                                        "no extended header", "no PXP client after the restart", "the GSC refuses",
                                        "never verified", "no answer", "not an image", "another image in the file",
                                        "the PXP client never added" };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(what); i++) {
        struct xe_os *os = fresh8();
        struct xe_options opt = { 0 };
        struct uclient c;
        u8 junk[64] = { 1, 2, 3 };
        size_t other_size = 0;
        void *other = NULL;

        if (i)
            mock_set_huc(os, image, size);
        switch (i) {
        case 1: opt.media_no_huc = 1; break;
        case 2: os->gsc.dead = true; break;
        case 3: os->gsc.old_bus = true; break;
        case 4: os->gsc.no_gsc_cap = true; break;
        case 5: os->gsc.never_pxp = true; break;
        case 6: os->gsc.refuse_huc = true; break;
        case 7: os->gsc.no_verify = true; break;
        case 8: os->gsc.silent = true; break;
        case 9: os->fw2_file = junk; os->fw2_file_size = sizeof(junk); break;
        case 10:
            /* the file is an image, and not the one the card's GSC takes (its signature would not hold) */
            other = mock_make_huc(9, 9, 9, 9, &other_size);
            os->fw2_file = other;
            os->fw2_file_size = other_size;
            break;
        case 11: os->gsc.no_late_client = true; break;
        default: break;
        }
        if (!up_huc_on(os, xe, i == 8 ? XE_STAGE_MEDIA_HUC : XE_STAGE_MEDIA_CLIENT, &opt)) {
            printf("    (case: %s)\n", what[i]);
            continue;
        }
        if (i == 8) {
            /* the GSC did it and its answer never came: what the card says counts, and it says a HuC runs */
            CHECK(xe->reached == XE_STAGE_MEDIA_HUC && xe->huc.running && os->errors_logged == 0 &&
                  os->gsc.huc_loads == 1 && os->gsc.violations == 0 && xe->heci.timeouts == 1);
            CHECK(uclient_open(xe, &c, T1, false));
            if (c.xef) {
                CHECK(huc_query(xe, c.xef, &v) == 0 && v.major_ver == 7);
                xe_file_close(xe, c.xef);
            }
            done6(os, xe);
            continue;
        }
        CHECK(xe->serving && xe->media.offered && !xe->huc.running && !xe->wedged);
        CHECK((os->errors_logged > 0) == (i >= 2) && (xe->huc.failed_at != NULL) == (i >= 2));
        if ((os->errors_logged > 0) != (i >= 2) || os->gsc.violations)
            printf("    (case: %s; %d error(s) logged; the model's GSC misused %d times: %s)\n", what[i],
                   os->errors_logged, os->gsc.violations, os->gsc.first_violation ? os->gsc.first_violation : "");
        CHECK(os->gsc.violations == 0);
        CHECK(!(mock_peek32(os, HUC_KERNEL_LOAD_INFO.addr) & 1));
        if (os->gsc.violations || (mock_peek32(os, HUC_KERNEL_LOAD_INFO.addr) & 1))
            printf("    (case: %s; the model's GSC misused %d times: %s)\n", what[i], os->gsc.violations,
                   os->gsc.first_violation ? os->gsc.first_violation : "");
        CHECK(xe->huc.have_place == (i != 1) && (os->gsc.resets == 0) == (i <= 2 || i == 9));
        CHECK(uclient_open(xe, &c, T1, false));
        if (c.xef) {
            CHECK(huc_query(xe, c.xef, &v) == -XE_ENODEV);
            CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, NULL) == 2);
            xe_file_close(xe, c.xef);
        }
        done6(os, xe);
        free(other);
    }
    free(image);
}

/* What the GSC's registers name as its memory when the driver first looks is nobody else's, HuC or no HuC. */
static void test_huc_foreign_memory(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();

    os->gsc.opmem_lo = 64u << 20;
    os->gsc.opmem_limit = 1024 | (1u << 31);
    if (!up8_on(os, xe, 0, NULL))
        return;
    CHECK(huc_place_kept(xe, 64ull << 20, 4ull << 20) && !xe->huc.have_place && os->gsc.resets == 0);
    done6(os, xe);
}
