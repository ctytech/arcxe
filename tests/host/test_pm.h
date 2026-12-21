/* SPDX-License-Identifier: MIT */
/*
 * Sleep and wake on the model (xe_pm.c). Between xe_pm_suspend and xe_pm_resume the card loses its power
 * (mock_power_cycle): registers, GuC, engines, display, video memory with its compression metadata and the global
 * GTT's entries are gone. Whatever a client and the display had must be there again after, and the clients go on.
 * Included by test_core.c after test_hdmi.h, whose helpers (and those of the levels before) it uses.
 */

/* A pattern in video memory as the card has it, page by page (the model gives a page at a time). */
static void pm_fill(struct xe_os *os, u64 offset, u64 size, u32 seed)
{
    u64 at, i;

    for (at = 0; at < size; at += 0x1000) {
        u32 *p = (u32 *)mock_vram(os, offset + at);

        for (i = 0; i < 0x1000 / 4; i++)
            p[i] = seed ^ (u32)((at + i * 4) * 2654435761u);
    }
}

static bool pm_same(struct xe_os *os, u64 offset, u64 size, u32 seed)
{
    u64 at, i;

    for (at = 0; at < size; at += 0x1000) {
        const u32 *p = (const u32 *)mock_vram(os, offset + at);

        for (i = 0; i < 0x1000 / 4; i++) {
            if (p[i] != (seed ^ (u32)((at + i * 4) * 2654435761u))) {
                printf("    video memory at %#llx: %#x, expected %#x\n", (unsigned long long)(offset + at + i * 4), p[i],
                       seed ^ (u32)((at + i * 4) * 2654435761u));
                return false;
            }
        }
    }
    return true;
}

/* ... and in its compression metadata: a byte per 256 bytes */
static void pm_fill_ccs(struct xe_os *os, u64 offset, u64 size, u8 seed)
{
    u64 at;

    for (at = 0; at < size; at += 256)
        *mock_ccs(os, offset + at) = (u8)(seed + (at >> 8) * 7);
}

static bool pm_same_ccs(struct xe_os *os, u64 offset, u64 size, u8 seed)
{
    u64 at;

    for (at = 0; at < size; at += 256) {
        if (*mock_ccs(os, offset + at) != (u8)(seed + (at >> 8) * 7)) {
            printf("    metadata of video memory at %#llx: %#x, expected %#x\n", (unsigned long long)(offset + at),
                   *mock_ccs(os, offset + at), (u8)(seed + (at >> 8) * 7));
            return false;
        }
    }
    return true;
}

/* Level 8, serving, with two monitors (DisplayPort on port B, HDMI on port C) known to the display engine. */
static struct xe_os *pm_up(struct xe_device *xe, u8 *vbt, u8 *hedid)
{
    struct xe_os *os = up8(xe, 0, NULL);

    if (!os)
        return NULL;
    CHECK(xe->serving && !xe->wedged && xe_irq_armed(xe));
    mock_poke32(os, 0x70008, 0);
    mock_poke32(os, 0x70180, 0);
    mock_display_set_vbt(os, vbt, disp_make_vbt(vbt, true, 249));
    os->disp.board_lanes_reversed = true;
    os->disp.sink[0].need_vswing = 1;
    mock_display_plug(os, 1, 1, disp_edid, sizeof(disp_edid));
    mock_display_plug_hdmi(os, 2, 2, 3, 7, hedid, hdmi_make_edid(hedid, true, 68, false, 0));
    CHECK(xe_display_init(xe) == 0 && xe_display_detect(xe) == 2);
    return os;
}

static void pm_down(struct xe_device *xe, struct xe_os *os)
{
    if (os->disp.violations)
        printf("    the model's display engine was misused %u times; first: %s\n", os->disp.violations,
               os->disp.first_violation);
    CHECK(os->disp.violations == 0);
    xe_display_fini(xe);
    done6(os, xe);
}

/* The whole way: a client's buffers and its context, two lit heads (one of them flipped to a frame of its own). */
static void test_pm_sleep_wake(void)
{
    struct xe_display_request req0 = { .port = -1 }, req2 = { .port = -1 };
    struct xe_device xe_, *xe = &xe_;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = pm_up(xe, vbt, hedid);
    struct xe_display *d = &xe->display;
    struct xe_bo *bo, *frame = NULL;
    struct uclient c;
    u32 big, round, heap0, dma0, ctxs, live0;
    u64 fb0, fb2, big_at;
    int slot;

    if (!os)
        return;
    CHECK(xe_display_modeset(xe, 0, &req0) == 0 && d->head[0].active && d->head[0].port == XE_PORT_B);
    CHECK(xe_display_modeset(xe, 2, &req2) == 0 && d->head[2].active && d->head[2].port == XE_PORT_C);
    CHECK(mock_display_hdmi_signal(os, 2));
    fb0 = d->head[0].fb.vram_offset;
    fb2 = d->head[2].fb.vram_offset;
    pm_fill(os, fb0, d->head[0].fb.bytes, 0x0f0f0f0f);
    pm_fill(os, fb2, d->head[2].fb.bytes, 0x2222aaaa);
    /* head 0 shows a frame of its own (a pinned buffer of WindowServer's, as with display-flip=1) */
    CHECK(xe_bo_create(xe, (u64)d->head[0].fb.stride * d->head[0].fb.height, XE_BO_FLAG_VRAM, &frame) == 0);
    if (!frame)
        return;
    pm_fill(os, frame->vram_offset, frame->size, 0x77777777);
    slot = xe_display_scanout_pin(xe, frame, 0, d->head[0].fb.width, d->head[0].fb.height, d->head[0].fb.stride);
    CHECK(slot >= 0 && xe_display_flip(xe, 0, (u32)slot) == 0 && flip_wait(xe, 0) && d->head[0].flipped);

    /* a client: its jobs, a buffer in video memory with a pattern and compression metadata */
    CHECK(uclient_open(xe, &c, T1, false));
    big = U_VRAM(xe, c.xef, SZ_4M);
    CHECK(big != 0);
    bo = xe_handle_lookup(&c.xef->bos, big);
    CHECK(bo && xe_bo_is_vram(bo));
    if (!bo)
        return;
    big_at = bo->vram_offset;
    pm_fill(os, big_at, SZ_4M, 0x12345678);
    pm_fill_ccs(os, big_at, SZ_4M, 0x31);
    CHECK(uclient_store(xe, &c, 0, 0, 0x1234) == 0 && c.d[0] == 0x1234);
    ctxs = (u32)os->contexts_registered;
    live0 = xe->vram_mgr.live;

    for (round = 0; round < 2; round++) {
        heap0 = (u32)os->heap_live;
        dma0 = (u32)os->dma_live;

        /* the sleep: everything kept, the card stopped */
        CHECK(xe_pm_suspend(xe) == 0 && xe->pm.suspended && xe->pm.how == XE_PM_KEPT);
        CHECK(xe->pm.kept_bytes >= SZ_4M + frame->size + d->head[0].fb.bytes + d->head[2].fb.bytes);
        CHECK(xe->pm.heads[0].lit && !xe->pm.heads[1].lit && xe->pm.heads[2].lit && xe->pm.heads[0].flipped);
        CHECK(xe->pm.quiesce_bans == 0 && xe->pm.ggtt_entries > 0 && !os->guc_running);
        CHECK(!os->irq_master && !os->irq_os_enabled && !os->timer_armed && !xe->irq.enabled);
        CHECK(xe_pm_suspend(xe) == 0 && xe->pm.suspends == round + 1);          /* (twice: nothing more) */
        mock_power_cycle(os);
        CHECK(*(u32 *)mock_vram(os, big_at) != 0x12345678);                    /* (junk now) */
        c.d[0] = 0;

        /* the wake: everything as it was */
        CHECK(xe_pm_resume(xe) == 0 && !xe->pm.suspended && !xe->wedged && xe->pm.resumes == round + 1);
        if (xe->pm.failed_at)
            printf("    the wake failed at: %s\n", xe->pm.failed_at);
        CHECK(xe->pm.heads_lit == ((1u << 0) | (1u << 2)) && xe->pm.cpu_bytes > 0);
        CHECK(os->guc_running && os->guc_full && os->ct_enabled && xe_irq_armed(xe) && xe->irq.guc_enabled);
        CHECK(pm_same(os, big_at, SZ_4M, 0x12345678) && pm_same_ccs(os, big_at, SZ_4M, 0x31));
        CHECK(pm_same(os, frame->vram_offset, frame->size, 0x77777777));
        CHECK(pm_same(os, fb2, d->head[2].fb.bytes, 0x2222aaaa));
        CHECK(pm_same(os, fb0, d->head[0].fb.bytes, 0x0f0f0f0f));
        CHECK(xe->vram_mgr.live == live0);
        /* what was kept is let go of */
        CHECK((u32)os->heap_live == heap0 && (u32)os->dma_live == dma0);

        /* the heads lit again where they were, head 0 still showing the client's frame */
        CHECK(d->head[0].active && d->head[2].active && !d->head[1].active);
        CHECK(d->head[0].fb.vram_offset == fb0 && d->head[2].fb.vram_offset == fb2);
        CHECK(d->head[0].flipped && d->head[0].flip_slot == (u8)slot);
        CHECK(os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == xe->vram.tile_offset + frame->vram_offset);
        CHECK(os->disp.pipe[2].plane_on && os->disp.pipe[2].scan_vram == xe->vram.tile_offset + fb2);
        CHECK(mock_display_hdmi_signal(os, 2));
        CHECK(xe_display_check(xe, 0, 50) == 0 && xe_display_check(xe, 2, 50) == 0);

        /* the client goes on: its context is registered with the new GuC; the job it ran before is not run again */
        CHECK(uclient_store(xe, &c, 0x100 + round * 0x40, 1 + round, 0x5678 + round) == 0);
        CHECK(c.d[1 + round] == 0x5678 + round && c.d[0] == 0);
        CHECK((u32)os->contexts_registered > ctxs);
        ctxs = (u32)os->contexts_registered;
    }
    CHECK(os->power_cycles == 2 && os->fb_gpu_writes == 0 && os->stale_tlb_uses == 0 && os->asleep_accesses == 0);
    CHECK(os->ccs_unflushed == 0 && os->blt_mocs_bad == 0 && os->bad_writes == 0);

    /* a second client after the wake: everything a new one needs */
    {
        struct uclient c2;

        CHECK(uclient_open(xe, &c2, T2, false));
        CHECK(uclient_store(xe, &c2, 0, 3, 0xabcd) == 0 && c2.d[3] == 0xabcd);
        xe_file_close(xe, c2.xef);
    }

    xe_display_unflip(xe, 0, true);
    xe_display_scanout_unpin(xe, (u32)slot);
    xe_bo_put(xe, frame);
    xe_file_close(xe, c.xef);
    pm_down(xe, os);
}

/* A wake the card does not come back from: the device is wedged, and a client's call fails instead of hanging. */
static void test_pm_wake_fails(void)
{
    struct xe_device xe_, *xe = &xe_;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = pm_up(xe, vbt, hedid);
    struct uclient c;

    if (!os)
        return;
    CHECK(uclient_open(xe, &c, T1, false));
    CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_KEPT);
    mock_power_cycle(os);
    os->pcode_not_ready = true;
    CHECK(xe_pm_resume(xe) != 0 && xe->wedged && !xe->pm.suspended && xe->pm.failures == 1);
    CHECK(xe->pm.failed_at && strstr(xe->pm.failed_at, "power controller"));
    CHECK(uclient_store(xe, &c, 0, 0, 1) != 0);
    xe_file_close(xe, c.xef);
    os->pcode_not_ready = false;
    /* (an entry of the global GTT the driver never wrote holds what the card came back with; the check of the
     * teardown is that the driver leaves nothing of its own behind) */
    mock_poke_pte(os, GUC_GGTT_TOP - 0x1000, 0);
    pm_down(xe, os);

    /* a sleep at which nothing could be kept: the wake finds the device wedged, the card's wells held as counted */
    os = pm_up(xe, vbt, hedid);
    if (!os)
        return;
    os->dma_fail_after = os->dma_allocs;
    CHECK(xe_pm_suspend(xe) == -XE_ENOMEM && xe->pm.how == XE_PM_LOST && xe->pm.suspended);
    CHECK(!os->guc_running && !os->irq_master);
    os->dma_fail_after = -1;
    mock_power_cycle(os);
    CHECK(xe_pm_resume(xe) == -XE_ENODEV && xe->wedged && !xe->pm.suspended && xe->pm.failures == 1);
    CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) != 0 || xe->wedged);
    mock_poke_pte(os, GUC_GGTT_TOP - 0x1000, 0);
    pm_down(xe, os);

    /* a sleep before the bring-up got far: nothing to keep, nothing to put back */
    {
        struct xe_os *os2 = fresh3();
        struct xe_options opt = { .stop_after = XE_STAGE_VRAM };

        xe_device_init(xe, os2, XE_LEVEL_PROBE);
        xe_device_set_options(xe, &opt);
        CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_VRAM);
        CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_NOTHING);
        CHECK(xe_pm_resume(xe) == 0 && !xe->wedged && !xe->pm.suspended);
        xe_device_remove(xe);
        mock_destroy(os2);
    }
}

/* A client's job that does not end before the sleep: its context is taken away, the others are not. */
static void test_pm_straggler(void)
{
    struct xe_device xe_, *xe = &xe_;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = pm_up(xe, vbt, hedid);
    struct uclient c, c2;
    int ret;

    if (!os)
        return;
    CHECK(uclient_open(xe, &c, T1, false) && uclient_open(xe, &c2, T2, false));
    hang_batch(&c, 0);
    do {
        ret = u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out);
        if (ret == -XE_EAGAIN)
            u_again(xe);
    } while (ret == -XE_EAGAIN);
    CHECK(ret == 0);
    CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_KEPT);
    mock_power_cycle(os);
    CHECK(xe_pm_resume(xe) == 0 && !xe->wedged);
    /* the one that hung has lost its context; the other goes on */
    CHECK(uclient_store(xe, &c2, 0, 0, 0x99) == 0 && c2.d[0] == 0x99);
    CHECK(uclient_store(xe, &c, 0x200, 0, 0x98) != 0);
    xe_file_close(xe, c.xef);
    xe_file_close(xe, c2.xef);
    pm_down(xe, os);
}

/* The list of pieces grows at piece 0, 64, 128, 256, ...: the first time it does at a piece of the kind asked for. */
static int pm_growth_at(const struct xe_pm *pm, bool special)
{
    u32 g, at;

    for (g = 0, at = 0; at < pm->npieces; g++, at = at ? 2 * at : 64)
        if ((pm->pieces[at].cpu || pm->pieces[at].skip) == special)
            return (int)g;
    return -1;
}

static int g_pm_fail_growth = -1;

/* After "video memory to system memory" pm_plan allocates its special ranges, then the list of pieces as it grows */
static void hook_pm_checkpoint(struct xe_os *os, const char *what)
{
    if (g_pm_fail_growth >= 0 && strstr(what, "video memory to system memory"))
        os->heap_fail_after = os->heap_allocs + 1 + g_pm_fail_growth;
}

/* A sleep at which the list of pieces cannot grow the g-th time: nothing is kept, and nothing is left behind. */
static void pm_plan_fails(struct xe_device *xe, struct xe_os *os, int g)
{
    const int live0 = os->heap_live;

    g_pm_fail_growth = g;
    os->checkpoint_hook = hook_pm_checkpoint;
    CHECK(xe_pm_suspend(xe) == -XE_ENOMEM && xe->pm.how == XE_PM_LOST);
    os->checkpoint_hook = NULL;
    os->heap_fail_after = -1;
    g_pm_fail_growth = -1;
    CHECK(os->heap_live == live0);
    mock_power_cycle(os);
    CHECK(xe_pm_resume(xe) == -XE_ENODEV && xe->wedged);
    mock_poke_pte(os, GUC_GGTT_TOP - 0x1000, 0);
}

/*
 * Many chunks of page tables (an address space with tens of thousands of tables): at the wake the CPU puts every one
 * back, the oldest too, which holds the copy engine's own root table, before the copy engine's first job. A sleep at
 * which the list of pieces cannot grow, at a chunk or at an ordinary piece, leaves nothing behind.
 */
static void test_pm_many_chunks(void)
{
    struct xe_device xe_, *xe = &xe_;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = pm_up(xe, vbt, hedid);
    const u32 want = 64, cap = (want + 1) * XE_PT_CHUNK_PAGES;
    const struct xe_pt_chunk *c, *oldest = NULL;
    struct xe_vm *vm = NULL;
    struct xe_pt **pts;
    u32 n = 0, i;
    int special, ordinary;
    u64 root0;

    if (!os)
        return;
    CHECK(xe_vm_create(xe, 0, &vm) == 0);
    pts = calloc(cap, sizeof(*pts));
    CHECK(vm && pts);
    if (!vm || !pts)
        return;
    while (xe->pt_pool.nchunks < want && n < cap && xe_pt_create(xe, vm, 0, &pts[n]) == 0)
        n++;
    for (c = xe->pt_pool.chunks; c; c = c->next)
        oldest = c;
    CHECK(xe->pt_pool.nchunks == want && oldest && xe->migrate->vm->root->chunk == oldest);
    root0 = xe->migrate->vm->root->cpu[0];
    CHECK(root0 != 0);
    CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_KEPT);
    special = pm_growth_at(&xe->pm, true);
    mock_power_cycle(os);
    CHECK(xe_pm_resume(xe) == 0 && !xe->wedged);
    CHECK(xe->pm.cpu_bytes >= (u64)want * XE_PT_CHUNK_SIZE);
    CHECK(xe->migrate->vm->root->cpu[0] == root0);
    CHECK(special >= 0);
    if (special >= 0)
        pm_plan_fails(xe, os, special);
    for (i = 0; i < n; i++)
        xe_pt_destroy(xe, vm, pts[i]);
    free(pts);
    xe_vm_destroy(xe, vm);
    pm_down(xe, os);

    /* a device without them: its list of pieces grows at an ordinary piece */
    os = pm_up(xe, vbt, hedid);
    if (!os)
        return;
    CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_KEPT);
    ordinary = pm_growth_at(&xe->pm, false);
    mock_power_cycle(os);
    CHECK(xe_pm_resume(xe) == 0 && !xe->wedged);
    CHECK(ordinary >= 0);
    if (ordinary >= 0)
        pm_plan_fails(xe, os, ordinary);
    pm_down(xe, os);
}

/* Wave 1: CCS0 mode 1 bring-up, engine query, client exec via user IRQ, and CCS_MODE restore on PM resume. */
static void test_ccs0_and_pm(void)
{
    struct xe_device xe_, *xe = &xe_;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = pm_up(xe, vbt, hedid);
    struct uclient c;
    union {
        struct drm_xe_query_engines eng;
        u8 bytes[sizeof(struct drm_xe_query_engines) + 16 * sizeof(struct drm_xe_engine)];
    } u;
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINES };
    struct drm_xe_engine_class_instance eci = { .engine_class = DRM_XE_ENGINE_CLASS_COMPUTE, .engine_instance = 0 };
    struct drm_xe_exec_queue_create qc;
    u32 ccs_mode, i;
    bool found_ccs = false;
    int ret;

    if (!os)
        return;
    CHECK(xe->gt.ccs_offered);
    ccs_mode = mock_peek32(os, CCS_MODE.addr);
    CHECK((ccs_mode & CCS_MODE_CSLICE_MASK) == 0);

    CHECK(uclient_open(xe, &c, T1, false));
    memset(&u, 0, sizeof(u));
    CHECK(UCALL(c.xef, DRM_IOCTL_XE_DEVICE_QUERY, q) == 0 && q.size <= sizeof(u));
    q.data = UP(&u);
    CHECK(UCALL(c.xef, DRM_IOCTL_XE_DEVICE_QUERY, q) == 0);
    for (i = 0; i < u.eng.num_engines; i++)
        if (u.eng.engines[i].instance.engine_class == DRM_XE_ENGINE_CLASS_COMPUTE &&
            u.eng.engines[i].instance.engine_instance == 0)
            found_ccs = true;
    CHECK(found_ccs);

    memset(&qc, 0, sizeof(qc));
    qc.width = 1;
    qc.num_placements = 1;
    qc.vm_id = c.vm;
    qc.instances = UP(&eci);
    CHECK(UCALL(c.xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == 0 && qc.exec_queue_id != 0);
    if (qc.exec_queue_id) {
        u32 *cs = bb_sdi(c.bb + 0x100 / 4, L6_DATA + 4, 0xc05e1111u);
        *cs++ = MI_BATCH_BUFFER_END;
        do {
            ret = u_exec(xe, c.xef, qc.exec_queue_id, L6_BATCH + 0x100, 0, c.out);
            if (ret == -XE_EAGAIN)
                u_again(xe);
        } while (ret == -XE_EAGAIN);
        CHECK(ret == 0 && u_wait(xe, c.xef, c.out, 1000000) == 0 && c.d[1] == 0xc05e1111u);

        CHECK(xe_pm_suspend(xe) == 0 && xe->pm.how == XE_PM_KEPT);
        mock_power_cycle(os);
        CHECK(xe_pm_resume(xe) == 0 && !xe->wedged);
        CHECK((mock_peek32(os, CCS_MODE.addr) & CCS_MODE_CSLICE_MASK) == 0);

        c.d[1] = 0;
        cs = bb_sdi(c.bb + 0x200 / 4, L6_DATA + 4, 0xc05e2222u);
        *cs++ = MI_BATCH_BUFFER_END;
        do {
            ret = u_exec(xe, c.xef, qc.exec_queue_id, L6_BATCH + 0x200, 0, c.out);
            if (ret == -XE_EAGAIN)
                u_again(xe);
        } while (ret == -XE_EAGAIN);
        CHECK(ret == 0 && u_wait(xe, c.xef, c.out, 1000000) == 0 && c.d[1] == 0xc05e2222u);
    }

    xe_file_close(xe, c.xef);
    pm_down(xe, os);
}
