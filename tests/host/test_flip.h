/* SPDX-License-Identifier: MIT */
/*
 * Frames shown where they were drawn (ArcXe 0.22.0): the pipe's part (arcxe_pipe.h: scanouts, what a mark is
 * answered, a transaction that is flipped and waits for the vertical blank), the core's (xe_display.c: a client's
 * buffer pinned for the display engine, the plane pointed at it and back, a buffer let go of while it is shown)
 * and the cursor plane. On the model: its pipe takes a new surface address at the next vertical blank and says
 * what a plane or a cursor armed wrongly would have cost (mock_display.c).
 */

/* --- the pipe ---------------------------------------------------------------------------------------------------- */

static struct {
    int answer;                     /* what flip() says */
    int done;                       /* what flip_done() says */
    int flips, dones, unflips;
    uint32_t index, surface;
    struct arcxe_pipe_rect sr, dr;
} g_flip;

static int flip_op(void *ctx, uint64_t owner, uint32_t index, uint32_t surface, const struct arcxe_pipe_rect *sr,
                   const struct arcxe_pipe_rect *dr)
{
    (void)ctx; (void)owner;
    g_flip.flips++;
    g_flip.index = index;
    g_flip.surface = surface;
    g_flip.sr = *sr;
    g_flip.dr = *dr;
    return g_flip.answer;
}

static int flip_done_op(void *ctx, uint64_t owner, uint32_t index)
{
    (void)ctx; (void)owner; (void)index;
    g_flip.dones++;
    return g_flip.done;
}

static void unflip_op(void *ctx, uint64_t owner, uint32_t index)
{
    (void)ctx; (void)owner; (void)index;
    g_flip.unflips++;
}

/* one transaction of a client, begun and ended and not yet worked on */
static uint32_t flip_txn(struct arcxe_pipe_client *c, uint32_t surface, const float *src, const float *dst, uint64_t token, u64 now)
{
    uint8_t blk[ARCXE_PIPE_BLOCK_BYTES];
    uint64_t id = 0;

    if (arcxe_pipe_begin(c, &id) != ARCXE_KIO_OK)
        return 0;
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_TIME, ARCXE_PIPE_PLANE_IOSURFACE, surface, src, dst, NULL, token);
    return arcxe_pipe_end(c, blk, sizeof(blk), now) == ARCXE_KIO_OK ? (uint32_t)id : 0;
}

static void test_flip_pipe(void)
{
    const uint64_t A = PIPE_OWNER(PIPE_TASK_A), B = PIPE_OWNER(PIPE_TASK_B);
    struct arcxe_pipe_scanouts t;
    struct arcxe_pipe_shown shown;
    struct arcxe_pipe_scanout *e;
    struct arcxe_pipe_rect whole = { 0, 0, 96, 64 }, none = { 0, 0, 0, 0 }, part = { 0, 0, 48, 64 }, moved = { 1, 0, 96, 64 };
    uint32_t slots[ARCXE_PIPE_SCANOUTS], slot = 99, i;

    /* the table: a surface of a process and the core's slot its buffer is in */
    memset(&t, 0, sizeof(t));
    CHECK(!arcxe_pipe_scanout_find(&t, A, 5));
    CHECK(arcxe_pipe_scanout_add(&t, A, 5, 96, 64, 96 * 4, 3) == 0 && t.added == 1);
    CHECK(arcxe_pipe_scanout_add(&t, A, 5, 96, 64, 96 * 4, 4) == 17 && t.refused == 1);     /* named already */
    CHECK(arcxe_pipe_scanout_add(&t, B, 5, 96, 64, 96 * 4, 4) == 0);                        /* another process's 5 */
    CHECK(arcxe_pipe_scanout_add(&t, 0, 6, 96, 64, 96 * 4, 0) == 22 && arcxe_pipe_scanout_add(&t, A, 0, 96, 64, 96 * 4, 0) == 22);
    CHECK(arcxe_pipe_scanout_add(&t, A, 6, 0, 64, 96 * 4, 0) == 22 && arcxe_pipe_scanout_add(&t, A, 6, 96, 0, 96 * 4, 0) == 22);
    CHECK(arcxe_pipe_scanout_add(&t, A, 6, 96, 64, 96 * 4 - 1, 0) == 22);                   /* rows shorter than the picture */
    CHECK(arcxe_pipe_scanout_add(&t, A, 6, 96, 64, 96 * 4, ARCXE_PIPE_SCANOUTS) == 22);     /* no such slot */
    e = arcxe_pipe_scanout_find(&t, A, 5);
    CHECK(e && e->slot == 3 && e->width == 96 && e->height == 64 && e->row_bytes == 96 * 4 && !e->behind);
    CHECK(arcxe_pipe_scanout_find(&t, B, 5)->slot == 4 && !arcxe_pipe_scanout_find(&t, B, 6) && !arcxe_pipe_scanout_find(&t, 0, 0));
    CHECK(arcxe_pipe_scanout_remove(&t, A, 6, &slot) == 2 && slot == 99);
    CHECK(arcxe_pipe_scanout_remove(&t, A, 5, &slot) == 0 && slot == 3 && t.removed == 1 && !arcxe_pipe_scanout_find(&t, A, 5));
    CHECK(arcxe_pipe_scanout_find(&t, B, 5) != NULL);
    /* full: as many as the core has slots */
    for (i = 0; i < ARCXE_PIPE_SCANOUTS - 1; i++)
        CHECK(arcxe_pipe_scanout_add(&t, A, 100 + i, 8, 8, 32, i) == 0);
    CHECK(arcxe_pipe_scanout_add(&t, A, 200, 8, 8, 32, 0) == 28);
    /* a process goes: its own, and nobody else's */
    memset(slots, 0xff, sizeof(slots));
    CHECK(arcxe_pipe_scanouts_drop(&t, A, slots) == ARCXE_PIPE_SCANOUTS - 1 && slots[0] == 0 && slots[ARCXE_PIPE_SCANOUTS - 2] == ARCXE_PIPE_SCANOUTS - 2);
    CHECK(arcxe_pipe_scanout_find(&t, B, 5) && t.dropped == ARCXE_PIPE_SCANOUTS - 1);
    CHECK(arcxe_pipe_scanouts_drop(&t, A, slots) == 0);
    CHECK(arcxe_pipe_scanouts_drop(&t, 0, slots) == 1 && slots[0] == 4 && !arcxe_pipe_scanout_find(&t, B, 5));     /* everybody */

    /* the surfaces the pipe was handed: the last sixteen, each once */
    memset(&shown, 0, sizeof(shown));
    CHECK(!arcxe_pipe_shown_has(&shown, A, 5) && !arcxe_pipe_shown_has(&shown, 0, 0));
    arcxe_pipe_shown_note(&shown, A, 5);
    arcxe_pipe_shown_note(&shown, A, 5);
    arcxe_pipe_shown_note(&shown, 0, 5);
    arcxe_pipe_shown_note(&shown, A, 0);
    CHECK(arcxe_pipe_shown_has(&shown, A, 5) && !arcxe_pipe_shown_has(&shown, B, 5) && shown.next == 1);
    for (i = 0; i < ARCXE_PIPE_SHOWN; i++)
        arcxe_pipe_shown_note(&shown, B, 1000 + i);
    CHECK(!arcxe_pipe_shown_has(&shown, A, 5) && arcxe_pipe_shown_has(&shown, B, 1000) && arcxe_pipe_shown_has(&shown, B, 1000 + ARCXE_PIPE_SHOWN - 1));
    arcxe_pipe_shown_note(&shown, A, 7);
    arcxe_pipe_shown_drop(&shown, B);
    CHECK(arcxe_pipe_shown_has(&shown, A, 7) && !arcxe_pipe_shown_has(&shown, B, 1001));
    arcxe_pipe_shown_drop(&shown, 0);
    CHECK(!arcxe_pipe_shown_has(&shown, A, 7));

    /* what a mark is answered, and what it makes of the surface's memory */
    {
        struct arcxe_pipe_scanout s = { .owner = A, .surface = 5, .width = 96, .height = 64, .row_bytes = 384, .slot = 1 };

        CHECK(arcxe_pipe_mark_answer(NULL, 1, 0) == ARCXE_PIPE_MARK_COPY);              /* no scanout, never presented */
        CHECK(arcxe_pipe_mark_answer(NULL, 0, 1) == ARCXE_PIPE_MARK_WANTED);            /* presented: name its buffer */
        CHECK(arcxe_pipe_mark_answer(&s, 1, 0) == ARCXE_PIPE_MARK_FLIP && s.behind);    /* its memory need not hold the frame */
        CHECK(arcxe_pipe_mark_answer(&s, 1, 1) == ARCXE_PIPE_MARK_FLIP && s.behind);
        CHECK(arcxe_pipe_mark_answer(&s, 0, 1) == ARCXE_PIPE_MARK_COPY && !s.behind);   /* no head would show it: copied, whole again */

        /* what a transaction's rectangles allow */
        CHECK(arcxe_pipe_rect_whole(&none, 96, 64) && arcxe_pipe_rect_whole(&whole, 96, 64) && !arcxe_pipe_rect_whole(&part, 96, 64) &&
              !arcxe_pipe_rect_whole(&moved, 96, 64) && !arcxe_pipe_rect_whole(&whole, 96, 65));
        CHECK(arcxe_pipe_flip_plan(NULL, &none, &none) == ARCXE_PIPE_FLIP_COPY);
        CHECK(arcxe_pipe_flip_plan(&s, &none, &none) == ARCXE_PIPE_FLIP_SHOWN && arcxe_pipe_flip_plan(&s, &whole, &whole) == ARCXE_PIPE_FLIP_SHOWN);
        CHECK(arcxe_pipe_flip_plan(&s, &part, &whole) == ARCXE_PIPE_FLIP_COPY && arcxe_pipe_flip_plan(&s, &whole, &moved) == ARCXE_PIPE_FLIP_COPY);
        s.behind = 1;                                                                   /* ... and nothing right to copy */
        CHECK(arcxe_pipe_flip_plan(&s, &part, &whole) == ARCXE_PIPE_FLIP_NOTHING && arcxe_pipe_flip_plan(&s, &whole, &whole) == ARCXE_PIPE_FLIP_SHOWN);
    }

    /* a client's transactions through a pipe that flips */
    {
        struct xe_os *os = mock_create();
        const struct arcxe_pipe_ops ops = { .surface = mock_pipe_ops.surface, .release = mock_pipe_ops.release, .message = mock_pipe_ops.message,
                                            .flip = flip_op, .flip_done = flip_done_op, .unflip = unflip_op };
        const uint32_t src = mock_surface_create(os, PIPE_TASK_A, 96, 64, 96 * 4, PIPE_BGRA);
        const uint32_t dst = mock_surface_create(os, PIPE_TASK_A, 96, 64, 96 * 4, PIPE_BGRA);
        struct mock_surface *ss = mock_surface(os, src), *sd = mock_surface(os, dst);
        static const float half[4] = { 0, 0, 48, 64 };
        struct arcxe_pipe_client c;
        uint8_t wait[ARCXE_PIPE_WAIT_BYTES];
        uint64_t id = 0;
        uint32_t again = 0, wid, wms;

        pipe_fill(ss, 0x00c10000);
        pipe_clear(sd, 0x33333333);
        arcxe_pipe_client_init(&c, A);
        CHECK(arcxe_pipe_set_index(&c, 0, &id) == ARCXE_KIO_OK);
        c.notify_set = 1;
        memset(&g_flip, 0, sizeof(g_flip));

        /* a destination that is a surface (the test's pipe): never asked, copied */
        CHECK(arcxe_pipe_set_destination(&c, dst) == ARCXE_KIO_OK);
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa1, 100) == 1);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 100, 1, &again) == 1 && again == 0);
        CHECK(g_flip.flips == 0 && g_flip.unflips == 0 && c.flips == 0 && pipe_copied(ss, sd, 0x00c10000, 0, 0, 0, 0, 96, 64, 0x33333333));
        CHECK(os->pipe_message_count == 1);

        /* the screen. Flipped, and the plane has not taken it: the transaction stays, nothing is said, asked again */
        c.destination = ARCXE_PIPE_DESTINATION_FB;
        g_flip.answer = ARCXE_PIPE_FLIP_SHOWN;
        g_flip.done = 0;
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa2, 1000) == 2);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 1000, 2, &again) == 0 && again == ARCXE_PIPE_FLIP_POLL_US);
        CHECK(g_flip.flips == 1 && g_flip.index == 0 && g_flip.surface == src && g_flip.dones == 1 && c.flips == 1);
        CHECK(c.queued == 1 && c.q[0].state == ARCXE_PIPE_TXN_FLIPPING && c.q[0].flipped_us == 1000 && os->pipe_message_count == 1);
        CHECK(os->surface_lookups == 2);                                        /* (the first transaction's two: none since) */
        /* ... a query says it is queued; it is not the one shown yet */
        arcxe_wr32(wait, 0, 2); arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_QUERY); arcxe_wr32(wait, 8, 0);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_QUEUED);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 2000, 2, &again) == 0 && again == ARCXE_PIPE_FLIP_POLL_US && g_flip.flips == 1 && g_flip.dones == 2);
        /* ... a second one waits behind it, in order */
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa3, 2500) == 3);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 3000, 2, &again) == 0 && g_flip.flips == 1 && c.queued == 2);
        /* ... the vertical blank came: answered, and the next one is flipped at once (and waits in its turn) */
        g_flip.done = 1;
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 17000, 0x7777, &again) == 2 && again == 0 && c.queued == 0);
        CHECK(g_flip.flips == 2 && c.flips == 2 && c.s.completed == 3 && c.s.failed == 0 && c.flip_late == 0);
        CHECK(os->pipe_message_count == 3 && os->pipe_messages[1].words[0] == 0xa2 && os->pipe_messages[1].words[8] == ARCXE_PIPE_DONE &&
              os->pipe_messages[1].words[1] == ((uint64_t)2 << 32) && os->pipe_messages[1].words[2] == 0x7777);
        CHECK(os->pipe_messages[2].words[0] == 0xa3 && os->surface_lookups == 2 && g_flip.unflips == 0);
        arcxe_wr32(wait, 0, 3);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_LIVE);

        /* a plane that never says it took the surface: answered when the limit is over, and counted */
        g_flip.done = 0;
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa4, 20000) == 4);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 20000, 3, &again) == 0);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 20000 + ARCXE_PIPE_FLIP_LIMIT_US - 1, 3, &again) == 0 && again == ARCXE_PIPE_FLIP_POLL_US);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 20000 + ARCXE_PIPE_FLIP_LIMIT_US, 3, &again) == 1 && again == 0 && c.flip_late == 1);
        CHECK(os->pipe_message_count == 4 && os->pipe_messages[3].words[8] == ARCXE_PIPE_DONE);

        /* the rectangles reach the flip as the block had them */
        g_flip.done = 1;
        CHECK(flip_txn(&c, src, half, half, 0xa5, 200000) == 5);
        g_flip.answer = ARCXE_PIPE_FLIP_NOTHING;                                /* cannot be flipped, nothing right to copy */
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 200000, 4, &again) == 1 && again == 0);
        CHECK(g_flip.sr.w == 48 && g_flip.sr.h == 64 && g_flip.dr.w == 48 && c.flip_missed == 1 && c.flips == 3);
        CHECK(os->pipe_message_count == 5 && os->pipe_messages[4].words[8] == ARCXE_PIPE_DONE && os->surface_lookups == 2);

        /* "copy it": copied as before (the screen is not the model's to find: no destination), and no unflip for a
         * copy that was not made */
        g_flip.answer = ARCXE_PIPE_FLIP_COPY;
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa6, 300000) == 6);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 300000, 5, &again) == 1);
        CHECK(c.s.failed == 1 && c.s.last_why == ARCXE_PIPE_WHY_NO_DESTINATION && g_flip.unflips == 0 && c.unflips == 0);

        /* a transaction with nothing on the plane, and one that fails at its end: no flip is asked */
        {
            uint8_t blk[ARCXE_PIPE_BLOCK_BYTES];
            const int before = g_flip.flips;

            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_TIME, ARCXE_PIPE_PLANE_EMPTY, 0, NULL, NULL, NULL, 0xa7);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 400000) == ARCXE_KIO_OK);
            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0 | (1ull << 11), ARCXE_PIPE_PLANE_IOSURFACE, src, NULL, NULL, NULL, 0xa8);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 400000) == ARCXE_KIO_OK);
            CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 400000, 6, &again) == 2 && g_flip.flips == before);
        }

        /* the client closes with a flip under way: dropped, nothing more is asked or said */
        g_flip.answer = ARCXE_PIPE_FLIP_SHOWN;
        g_flip.done = 0;
        CHECK(flip_txn(&c, src, NULL, NULL, 0xa9, 500000) != 0);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 500000, 7, &again) == 0 && c.q[0].state == ARCXE_PIPE_TXN_FLIPPING);
        {
            const int messages = os->pipe_message_count, dones = g_flip.dones;

            arcxe_pipe_close(&c);
            CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 600000, 8, &again) == 0 && again == 0);
            CHECK(os->pipe_message_count == messages && g_flip.dones == dones && c.queued == 0);
        }

        /* a pipe whose flip is always "copy it", with a screen that is a surface of the model: every frame is
         * copied, and after each the plane is told to show the screen's own memory */
        arcxe_pipe_client_init(&c, A);
        CHECK(arcxe_pipe_set_index(&c, 0, &id) == ARCXE_KIO_OK);
        c.destination = dst;                                                    /* (a surface: unflip is not asked) */
        g_flip.answer = ARCXE_PIPE_FLIP_COPY;
        CHECK(flip_txn(&c, src, NULL, NULL, 0, 700000) == 1);
        CHECK(arcxe_pipe_work(&c, &ops, os, NULL, 700000, 9, &again) == 1 && c.unflips == 0 && g_flip.unflips == 0);

        mock_surface_free(os, src);
        mock_surface_free(os, dst);
        mock_destroy(os);
    }
}

/* --- the core: a client's buffer on a plane ----------------------------------------------------------------------- */

/* waits, on the model's clock, until the plane has taken what it was pointed at; false if it never does */
static bool flip_wait(struct xe_device *xe, unsigned int head)
{
    unsigned int n;

    for (n = 0; n < 200 && !xe_display_flip_done(xe, head); n++)
        xe_os_usleep(1000);
    return n < 200;
}

static void test_flip_display(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    struct xe_display_head *h = &d->head[0];
    struct xe_bo *frame[XE_SCANOUT_SLOTS + 1] = { NULL }, *small = NULL, *sys = NULL;
    const u32 W = 2560, H = 1440, ROW = 2560 * 4;
    u32 live0, arms, i;
    int slot0, slot1, s;

    if (!os)
        return;
    live0 = xe.vram_mgr.live;
    for (i = 0; i < XE_SCANOUT_SLOTS + 1; i++)
        CHECK(xe_bo_create(&xe, (u64)ROW * H, XE_BO_FLAG_VRAM, &frame[i]) == 0);
    CHECK(xe_bo_create(&xe, (u64)1920 * 4 * 1080, XE_BO_FLAG_VRAM, &small) == 0);
    CHECK(xe_bo_create(&xe, SZ_64K, XE_BO_FLAG_SYSTEM, &sys) == 0);
    if (!frame[XE_SCANOUT_SLOTS] || !small || !sys)
        return;

    /* what a plane can be pointed at */
    CHECK(xe_display_scanout_check(frame[0], 0, W, H, ROW) == 0);
    CHECK(xe_display_scanout_check(NULL, 0, W, H, ROW) == -XE_EINVAL);
    CHECK(xe_display_scanout_check(sys, 0, 64, 64, 256) == -XE_EINVAL);             /* system memory */
    CHECK(xe_display_scanout_check(frame[0], 0, 0, H, ROW) == -XE_EINVAL && xe_display_scanout_check(frame[0], 0, W, 0, ROW) == -XE_EINVAL);
    CHECK(xe_display_scanout_check(frame[0], 0, 16385, 1, 65536) == -XE_EINVAL);
    CHECK(xe_display_scanout_check(frame[0], 0, W, H, ROW - 64) == -XE_EINVAL);      /* rows shorter than the picture */
    CHECK(xe_display_scanout_check(frame[0], 0, 16, 16, 96) == -XE_EINVAL);          /* not a multiple of 64 bytes */
    CHECK(xe_display_scanout_check(frame[0], 0, 16, 16, 64) == 0 && xe_display_scanout_check(frame[0], 0, 16, 16, 128) == 0);
    CHECK(xe_display_scanout_check(frame[0], 0, 1024, 16, 32768 + 64) == -XE_EINVAL);    /* longer than a plane's rows may be */
    CHECK(xe_display_scanout_check(frame[0], 0x800, W, H, ROW) == -XE_EINVAL);       /* not at a page */
    CHECK(xe_display_scanout_check(frame[0], 0x1000, W, H, ROW) == -XE_EINVAL);      /* beyond the buffer's end */
    CHECK(xe_display_scanout_check(frame[0], frame[0]->size + 0x1000, 16, 16, 64) == -XE_EINVAL);
    CHECK(xe_display_scanout_check(frame[0], 0x1000, W, H - 64, ROW) == 0);
    CHECK(xe_display_scanout_check(small, 0, W, H, ROW) == -XE_EINVAL);
    {
        struct xe_bo *huge = NULL;

        CHECK(xe_bo_create(&xe, (u64)XE_SCANOUT_SLOT_BYTES + SZ_64K, XE_BO_FLAG_VRAM, &huge) == 0);
        if (huge) {
            CHECK(xe_display_scanout_check(huge, 0, 8192, 2049, 32768) == -XE_E2BIG);  /* more than a slot maps */
            CHECK(xe_display_scanout_check(huge, 0, 8192, 2048, 32768) == 0);
            xe_bo_put(&xe, huge);
        }
    }

    /* no display engine yet: nothing is pinned, nothing is shown */
    CHECK(xe_display_scanout_pin(&xe, frame[0], 0, W, H, ROW) == -XE_ENODEV && frame[0]->refs == 1);
    CHECK(xe_display_flip(&xe, 0, 0) == -XE_ENODEV && xe_display_flip_done(&xe, 0) == 1 && xe_display_scanout_showable(&xe, 0) == -1);
    xe_display_unflip(&xe, 0, true);
    xe_display_scanout_unpin(&xe, 0);

    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    /* pinned before anything is lit: held and mapped, shown by nobody */
    slot0 = xe_display_scanout_pin(&xe, frame[0], 0, W, H, ROW);
    CHECK(slot0 == 0 && frame[0]->refs == 2 && d->scanout_pins == 1 && d->scanout_ggtt[0] != 0);
    CHECK(d->scanout[0].bytes == ALIGN((u64)ROW * H, (u64)XE_PAGE_SIZE) && d->scanout[0].vram_offset == frame[0]->vram_offset);
    CHECK((mock_peek_pte(os, d->scanout_ggtt[0]) & ~0xfffull) == xe.vram.tile_offset + frame[0]->vram_offset);
    CHECK(mock_peek_pte(os, d->scanout_ggtt[0]) & XE_GGTT_PTE_DM);
    CHECK(xe_display_flip(&xe, 0, 0) == -XE_ENODEV && xe_display_scanout_showable(&xe, 0) == -1);  /* the head is dark */
    CHECK(xe_display_scanout_pin(&xe, sys, 0, 64, 64, 256) == -XE_EINVAL && d->scanout_refused == 1 && sys->refs == 1);

    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && h->active && h->fb.width == W && h->fb.height == H && h->fb.stride == ROW);
    CHECK(!h->flipped && h->flip_surf == h->fb.ggtt && flip_wait(&xe, 0));
    CHECK((xe_os_read32(os, XD_PLANE_SURFLIVE(0)) & XD_PLANE_SURF_ADDR_MASK) == h->fb.ggtt);
    arms = os->disp.pipe[0].plane_arms;

    /* the flip: the stride and the surface register, taken at the next vertical blank */
    CHECK(xe_display_scanout_showable(&xe, 0) == 0);
    CHECK(xe_display_flip(&xe, 0, 9) == -XE_ENOENT && xe_display_flip(&xe, 0, 1) == -XE_ENOENT && xe_display_flip(&xe, 2, 0) == -XE_ENODEV);
    CHECK(xe_display_flip(&xe, 0, 0) == 0 && h->flipped && h->flip_slot == 0 && h->flips == 1 && h->flip_surf == d->scanout_ggtt[0]);
    CHECK(mock_peek32(os, XD_PLANE_SURF(0)) == d->scanout_ggtt[0] && mock_peek32(os, XD_PLANE_STRIDE(0)) == ROW / 64);
    CHECK(mock_peek32(os, XD_PLANE_CTL(0)) == 0x94000000);                          /* (what the mode set made it) */
    CHECK(os->disp.pipe[0].plane_arms == arms + 1 && os->disp.pipe[0].scan_vram == xe.vram.tile_offset + frame[0]->vram_offset);
    CHECK(xe_display_flip_done(&xe, 0) == 0);                                       /* the old picture is still shown */
    CHECK((xe_os_read32(os, XD_PLANE_SURFLIVE(0)) & XD_PLANE_SURF_ADDR_MASK) == h->fb.ggtt);
    CHECK(flip_wait(&xe, 0) && (xe_os_read32(os, XD_PLANE_SURFLIVE(0)) & XD_PLANE_SURF_ADDR_MASK) == d->scanout_ggtt[0]);

    /* a buffer that is not the screen's size is not shown */
    s = xe_display_scanout_pin(&xe, small, 0, 1920, 1080, 1920 * 4);
    CHECK(s == 1 && xe_display_flip(&xe, 0, 1) == -XE_E2BIG && h->flip_slot == 0 && xe_display_scanout_showable(&xe, 1) == -1);
    xe_display_scanout_unpin(&xe, 1);
    CHECK(small->refs == 1 && d->scanout_unpins == 1 && !d->scanout[1].bo);
    CHECK(mock_peek_pte(os, d->scanout_ggtt[1]) == 0);                              /* (and its place maps nothing) */

    /* let go of while it is shown: held until the plane shows something else, and not to be shown again */
    xe_display_scanout_unpin(&xe, 0);
    CHECK(frame[0]->refs == 2 && d->scanout[0].dying && d->scanout_deferred == 1 && d->scanout_unpins == 1);
    xe_display_scanout_unpin(&xe, 0);                                               /* (twice: nothing more) */
    CHECK(frame[0]->refs == 2 && d->scanout_deferred == 1);
    CHECK(xe_display_flip(&xe, 0, 0) == -XE_ENOENT && xe_display_scanout_showable(&xe, 0) == -1);
    CHECK(mock_peek_pte(os, d->scanout_ggtt[0]) & XE_PAGE_PRESENT);
    /* ... the next frame's buffer goes into another slot; when the plane has taken it, the first one goes */
    slot1 = xe_display_scanout_pin(&xe, frame[1], 0, W, H, ROW);
    CHECK(slot1 == 1 && frame[0]->refs == 2);
    CHECK(xe_display_flip(&xe, 0, 1) == 0 && h->flip_slot == 1 && frame[0]->refs == 2);
    CHECK(xe_display_flip_done(&xe, 0) == 0 && frame[0]->refs == 2);                /* still scanned out from */
    CHECK(flip_wait(&xe, 0) && frame[0]->refs == 1 && !d->scanout[0].bo && d->scanout_unpins == 2);
    CHECK(mock_peek_pte(os, d->scanout_ggtt[0]) == 0 && os->disp.pipe[0].scan_vram == xe.vram.tile_offset + frame[1]->vram_offset);

    /* back to the head's own framebuffer, as a copied frame asks: at once in the registers, the buffer free of
     * the plane a vertical blank later */
    xe_display_unflip(&xe, 0, false);
    CHECK(!h->flipped && h->unflips == 1 && mock_peek32(os, XD_PLANE_SURF(0)) == h->fb.ggtt && h->flip_surf == h->fb.ggtt);
    xe_display_unflip(&xe, 0, false);                                               /* (not flipped: nothing) */
    CHECK(h->unflips == 1);
    xe_display_scanout_unpin(&xe, 1);                                               /* the plane still scans out from it */
    CHECK(frame[1]->refs == 2 && d->scanout[1].dying);
    CHECK(flip_wait(&xe, 0) && frame[1]->refs == 1 && !d->scanout[1].bo);

    /* every slot, and one more */
    for (i = 0; i < XE_SCANOUT_SLOTS; i++)
        CHECK(xe_display_scanout_pin(&xe, frame[i], 0, W, H, ROW) == (int)i);
    CHECK(xe_display_scanout_pin(&xe, frame[XE_SCANOUT_SLOTS], 0, W, H, ROW) == -XE_ENOSPC && frame[XE_SCANOUT_SLOTS]->refs == 1);
    for (i = 0; i < XE_SCANOUT_SLOTS; i++)
        CHECK(xe_display_flip(&xe, 0, i) == 0 && flip_wait(&xe, 0));
    /* ... one let go of while a dying one waits for the plane: a pin finds what is free again */
    xe_display_scanout_unpin(&xe, XE_SCANOUT_SLOTS - 1);
    CHECK(d->scanout[XE_SCANOUT_SLOTS - 1].dying);
    CHECK(xe_display_flip(&xe, 0, 2) == 0 && flip_wait(&xe, 0));
    CHECK(!d->scanout[XE_SCANOUT_SLOTS - 1].bo);
    CHECK(xe_display_scanout_pin(&xe, frame[XE_SCANOUT_SLOTS], 0, W, H, ROW) == XE_SCANOUT_SLOTS - 1);

    /* a mode set: the head's own framebuffer, whatever was shown; the pins stay */
    CHECK(h->flipped && h->flip_slot == 2);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !h->flipped && mock_peek32(os, XD_PLANE_SURF(0)) == h->fb.ggtt);
    CHECK(d->scanout[2].bo == frame[2] && frame[2]->refs == 2);
    CHECK(xe_display_flip(&xe, 0, 2) == 0 && flip_wait(&xe, 0));
    /* ... the head switched off under a flip: nothing shows the buffer, and one that was dying goes */
    xe_display_scanout_unpin(&xe, 2);
    CHECK(d->scanout[2].dying && frame[2]->refs == 2);
    xe_display_head_off(&xe, 0);
    CHECK(!h->active && !h->flipped && !d->scanout[2].bo && frame[2]->refs == 1);
    CHECK(xe_display_flip(&xe, 0, 3) == -XE_ENODEV && xe_display_flip_done(&xe, 0) == 1);

    /* the engine given up with buffers pinned and one shown: all let go of */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_flip(&xe, 0, 3) == 0);
    CHECK(os->disp.violations == 0);
    xe_display_fini(&xe);
    for (i = 0; i < XE_SCANOUT_SLOTS + 1; i++) {
        CHECK(frame[i]->refs == 1);
        xe_bo_put(&xe, frame[i]);
    }
    xe_bo_put(&xe, small);
    xe_bo_put(&xe, sys);
    CHECK(xe.vram_mgr.live == live0);
    disp_down(&xe, os);
}

/* --- the cursor plane ----------------------------------------------------------------------------------------------- */

static void test_flip_cursor(void)
{
    static u32 image[XE_CURSOR_MAX * XE_CURSOR_MAX], out[XE_CURSOR_MAX * XE_CURSOR_MAX];
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    struct xe_display_head *h = &d->head[0];
    struct xe_display_cursor *c = &h->cursor;
    u32 live0, arms, i;

    if (!os)
        return;
    live0 = xe.vram_mgr.live;

    /* the sides the plane has */
    CHECK(xe_display_cursor_side(0, 0) == 0 && xe_display_cursor_side(0, 5) == 0 && xe_display_cursor_side(5, 0) == 0);
    CHECK(xe_display_cursor_side(1, 1) == 64 && xe_display_cursor_side(64, 64) == 64 && xe_display_cursor_side(16, 65) == 128);
    CHECK(xe_display_cursor_side(65, 2) == 128 && xe_display_cursor_side(128, 128) == 128 && xe_display_cursor_side(129, 1) == 256);
    CHECK(xe_display_cursor_side(256, 256) == 256 && xe_display_cursor_side(257, 1) == 0 && xe_display_cursor_side(1, 257) == 0);

    /* the picture: colours multiplied by alpha, the rest of the square see-through */
    image[0] = 0xffff0000;              /* opaque red: as it is */
    image[1] = 0x80ffffff;              /* half white */
    image[2] = 0x00123456;              /* nothing */
    image[3] = 0x00ffffff;              /* "inverts": half a grey */
    image[4] = 0x40ff8000;
    image[5] = 0x01ffffff;
    memset(out, 0xa5, sizeof(out));
    xe_display_cursor_convert(out, 64, image, 3, 2);
    CHECK(out[0] == 0xffff0000 && out[1] == 0x80808080 && out[2] == 0 && out[3] == 0);
    CHECK(out[64] == 0x80808080 && out[65] == 0x40402000 && out[66] == 0x01010101 && out[67] == 0);
    for (i = 128; i < 64 * 64 && out[i] == 0; i++)
        ;
    CHECK(i == 64 * 64 && out[64 * 64] == 0xa5a5a5a5);

    /* the place: sign and magnitude */
    CHECK(xe_display_cursor_pos(0, 0) == 0 && xe_display_cursor_pos(5, 7) == 0x00070005 && xe_display_cursor_pos(-5, 7) == 0x00078005);
    CHECK(xe_display_cursor_pos(5, -7) == 0x80070005 && xe_display_cursor_pos(-63, -63) == 0x803f803f);
    CHECK(xe_display_cursor_pos(2559, 1439) == 0x059f09ff && xe_display_cursor_pos(100000, -100000) == 0xffff7fff);
    CHECK(xe_display_cursor_pos(INT32_MIN, INT32_MAX) == 0x7fffffff);
    /* ... and whether any of it is on the screen */
    CHECK(xe_display_cursor_on_screen(0, 0, 64, 2560, 1440) && xe_display_cursor_on_screen(-63, -63, 64, 2560, 1440));
    CHECK(!xe_display_cursor_on_screen(-64, 0, 64, 2560, 1440) && !xe_display_cursor_on_screen(0, -64, 64, 2560, 1440));
    CHECK(xe_display_cursor_on_screen(2559, 1439, 64, 2560, 1440) && !xe_display_cursor_on_screen(2560, 0, 64, 2560, 1440));
    CHECK(!xe_display_cursor_on_screen(0, 1440, 64, 2560, 1440) && !xe_display_cursor_on_screen(0, 0, 0, 2560, 1440));
    CHECK(xe_display_cursor_on_screen(-255, 0, 256, 2560, 1440) && !xe_display_cursor_on_screen(INT32_MAX, INT32_MAX, 256, 2560, 1440) &&
          !xe_display_cursor_on_screen(INT32_MIN, 0, 256, 2560, 1440));

    /* no display engine: nothing */
    CHECK(xe_display_cursor_image(&xe, 0, image, 3, 2) == -XE_ENODEV && xe_display_cursor_move(&xe, 0, 1, 1, true) == -XE_ENODEV);
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    CHECK(xe_display_cursor_image(&xe, XE_DISPLAY_HEADS, image, 3, 2) == -XE_ENODEV &&
          xe_display_cursor_move(&xe, XE_DISPLAY_HEADS, 1, 1, true) == -XE_ENODEV);

    /* a picture and a place for a head that is dark: kept, no register written */
    for (i = 0; i < 32 * 32; i++)
        image[i] = 0xff000000 | i;
    CHECK(xe_display_cursor_image(&xe, 0, image, 32, 32) == 0 && c->size == 64 && c->cpu && c->ggtt && !c->on && c->images == 1);
    CHECK(xe_display_cursor_move(&xe, 0, 100, 200, true) == 0 && c->x == 100 && c->y == 200 && c->visible && !c->on);
    CHECK(mock_peek32(os, XD_CURCNTR(0)) == 0 && os->disp.pipe[0].cursor_arms == 0);
    CHECK(xe.vram_mgr.live == live0 + 1);                                           /* its two pictures' worth of video memory */
    /* (in video memory the CPU reaches, mapped for the display engine: both halves) */
    CHECK((mock_peek_pte(os, c->ggtt) & ~0xfffull) == xe.vram.tile_offset + c->vram_offset && (mock_peek_pte(os, c->ggtt) & XE_GGTT_PTE_DM));
    CHECK(mock_peek_pte(os, c->ggtt + 2 * XE_CURSOR_BYTES - 0x1000) & XE_PAGE_PRESENT);
    CHECK(c->which == 1 && c->cpu[XE_CURSOR_BYTES / 4 + 5] == (0xff000000 | 5) && c->cpu[XE_CURSOR_BYTES / 4 + 64 + 1] == (0xff000000 | 33));

    /* the head is lit: the plane comes on with what was kept */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && c->on && c->shown == 1);
    CHECK(mock_peek32(os, XD_CURCNTR(0)) == (XD_MCURSOR_ARB_SLOTS(1) | XD_MCURSOR_MODE_64_ARGB_AX));
    CHECK(mock_peek32(os, XD_CURPOS(0)) == ((200u << 16) | 100u) && mock_peek32(os, XD_CURBASE(0)) == c->ggtt + XE_CURSOR_BYTES);
    CHECK((mock_peek32(os, XD_CUR_WM(0, 0)) & XD_PLANE_WM_EN) && mock_peek32(os, XD_CUR_WM(0, 1)) == 0 && mock_peek32(os, XD_CUR_FBC_CTL(0)) == 0);
    CHECK(h->cursor_wm.blocks >= 2 && h->cursor_wm.min_ddb <= 32);
    CHECK(mock_peek32(os, XD_CUR_BUF_CFG(0)) == (XD_PLANE_BUF_END(2047) | XD_PLANE_BUF_START(2016)));
    CHECK(os->disp.pipe[0].cursor_on && os->disp.pipe[0].cursor_mode == XD_MCURSOR_MODE_64_ARGB_AX);
    arms = os->disp.pipe[0].cursor_arms;

    /* a move: the position, and the base again to arm it */
    CHECK(xe_display_cursor_move(&xe, 0, -10, 1430, true) == 0 && c->on && c->shown == 1);
    CHECK(mock_peek32(os, XD_CURPOS(0)) == ((1430u << 16) | XD_CURSOR_POS_X_SIGN | 10u) && os->disp.pipe[0].cursor_arms == arms + 1);
    CHECK(os->disp.pipe[0].cursor_pos == mock_peek32(os, XD_CURPOS(0)));
    /* off the screen, or not wanted: the plane is off; back on it: on */
    CHECK(xe_display_cursor_move(&xe, 0, 2560, 10, true) == 0 && !c->on && mock_peek32(os, XD_CURCNTR(0)) == 0 && !os->disp.pipe[0].cursor_on);
    CHECK(c->hidden == 1 && mock_peek32(os, XD_CUR_WM(0, 0)) == 0);
    CHECK(xe_display_cursor_move(&xe, 0, 2559, 10, true) == 0 && c->on && c->shown == 2 && os->disp.pipe[0].cursor_on);
    CHECK(xe_display_cursor_move(&xe, 0, 2559, 10, false) == 0 && !c->on && c->hidden == 2);
    CHECK(xe_display_cursor_move(&xe, 0, 50, 60, false) == 0 && !c->on && c->hidden == 2);
    CHECK(xe_display_cursor_move(&xe, 0, 50, 60, true) == 0 && c->on);

    /* a larger picture: the other half of the memory, another mode */
    for (i = 0; i < 100 * 80; i++)
        image[i] = 0x80ffffff;
    CHECK(xe_display_cursor_image(&xe, 0, image, 100, 80) == 0 && c->size == 128 && c->which == 0 && c->on);
    CHECK(mock_peek32(os, XD_CURCNTR(0)) == (XD_MCURSOR_ARB_SLOTS(1) | XD_MCURSOR_MODE_128_ARGB_AX) && mock_peek32(os, XD_CURBASE(0)) == c->ggtt);
    CHECK(c->cpu[0] == 0x80808080 && c->cpu[99] == 0x80808080 && c->cpu[100] == 0 && c->cpu[79 * 128 + 99] == 0x80808080 && c->cpu[80 * 128] == 0);
    CHECK(xe_display_cursor_image(&xe, 0, image, 256, 256) == 0 && c->size == 256 && c->which == 1 &&
          mock_peek32(os, XD_CURCNTR(0)) == (XD_MCURSOR_ARB_SLOTS(1) | XD_MCURSOR_MODE_256_ARGB_AX));
    /* no picture, or one the plane has no side for: off until one comes */
    CHECK(xe_display_cursor_image(&xe, 0, NULL, 0, 0) == 0 && c->size == 0 && !c->on && mock_peek32(os, XD_CURCNTR(0)) == 0);
    CHECK(xe_display_cursor_move(&xe, 0, 51, 61, true) == 0 && !c->on);
    CHECK(xe_display_cursor_image(&xe, 0, image, 257, 4) == 0 && c->size == 0 && !c->on);
    CHECK(xe_display_cursor_image(&xe, 0, image, 16, 16) == 0 && c->size == 64 && c->on && mock_peek32(os, XD_CURPOS(0)) == ((61u << 16) | 51u));

    /* a mode set, with the plane left off for the caller to paint first: the pointer is back with each */
    {
        struct xe_display_request painted = req;
        const u32 shown = c->shown;

        painted.plane_off = true;
        CHECK(xe_display_modeset(&xe, 0, &painted) == 0 && !c->on && !os->disp.pipe[0].cursor_on);
        CHECK(xe_display_cursor_move(&xe, 0, 52, 62, true) == 0 && c->on);              /* (a move meanwhile shows it already) */
        CHECK(xe_display_plane_on(&xe, 0) == 0 && c->on && os->disp.pipe[0].cursor_on && c->shown > shown);
        CHECK(mock_peek32(os, XD_CUR_WM(0, 0)) & XD_PLANE_WM_EN);
        CHECK(mock_peek32(os, XD_CURPOS(0)) == ((62u << 16) | 52u));
    }
    /* a framebuffer of another size, scaled by the pipe: the pointer's place is in the framebuffer's pixels */
    {
        struct xe_display_request scaled = req;

        scaled.fb_width = 1280;
        scaled.fb_height = 720;
        CHECK(xe_display_modeset(&xe, 0, &scaled) == 0 && h->scaled && c->on);
        CHECK(xe_display_cursor_move(&xe, 0, 1279, 719, true) == 0 && c->on);
        CHECK(xe_display_cursor_move(&xe, 0, 1280, 0, true) == 0 && !c->on);
        CHECK(xe_display_cursor_move(&xe, 0, 10, 10, true) == 0 && c->on);
    }
    /* the head switched off: the plane with it; what was wanted is kept for the next light */
    xe_display_head_off(&xe, 0);
    CHECK(!c->on && c->size == 64 && c->visible && mock_peek32(os, XD_CURCNTR(0)) == 0);
    CHECK(xe_display_cursor_move(&xe, 0, 11, 11, true) == 0 && !c->on);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && c->on && mock_peek32(os, XD_CURPOS(0)) == ((11u << 16) | 11u));

    /* the second head has a pointer of its own, on its own pipe */
    CHECK(xe_display_cursor_image(&xe, 1, image, 16, 16) == 0 && d->head[1].cursor.cpu && d->head[1].cursor.cpu != c->cpu);
    CHECK(xe_display_cursor_move(&xe, 1, 5, 5, true) == 0 && !d->head[1].cursor.on && mock_peek32(os, XD_CURCNTR(2)) == 0);

    CHECK(os->disp.violations == 0);
    xe_display_fini(&xe);
    CHECK(!c->cpu && !d->head[1].cursor.cpu && xe.vram_mgr.live == live0);
    disp_down(&xe, os);
}

/* --- a client's buffer, found by where the client mapped it -------------------------------------------------------- */

static void test_flip_client(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os = up_serving(xe, NULL, 0);
    struct xe_file *f = NULL, *g = NULL;
    struct xe_bo *bo, *found;
    struct ArcXeFlipState st;
    u64 off = 77;
    u32 vm, vm2, frame, sysbuf, base_bos;
    const u64 AT = L6_BASE + 0x4000000, SIZE = 4ull * 256 * 128;       /* 256 x 128, rows of 1024 bytes: 128 KiB */
    int slot;

    if (!os)
        return;
    CHECK(xe_file_open(xe, T1, false, &f) == 0 && xe_file_open(xe, T2, false, &g) == 0);
    if (!f || !g)
        return;
    base_bos = xe->bos_live;
    vm = u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    vm2 = u_vm(xe, g, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    frame = U_HIDDEN(xe, f, SIZE);
    sysbuf = U_SYS(xe, f, SZ_64K);
    CHECK(vm && vm2 && frame && sysbuf);
    CHECK(u_bind(xe, f, vm, frame, AT, SIZE) == 0 && u_bind(xe, f, vm, sysbuf, AT + SZ_2M, SZ_64K) == 0);
    bo = xe_handle_lookup(&f->bos, frame);

    /* the buffer at an address of a process: its own connections' address spaces, nobody else's */
    CHECK(xe_file_bo_at(xe, T1, AT, &off) == bo && off == 0);
    CHECK(xe_file_bo_at(xe, T1, AT + 0x3000, &off) == bo && off == 0x3000);
    CHECK(xe_file_bo_at(xe, T1, AT + SIZE - 1, NULL) == bo);
    CHECK(!xe_file_bo_at(xe, T1, AT + SIZE, &off) && !xe_file_bo_at(xe, T1, AT - 1, &off) && !xe_file_bo_at(xe, T1, 0, &off));
    CHECK(!xe_file_bo_at(xe, T2, AT, &off) && !xe_file_bo_at(xe, NULL, AT, &off));
    found = xe_file_bo_at(xe, T1, AT + SZ_2M, &off);
    CHECK(found && !xe_bo_is_vram(found) && off == 0);

    /* through the bridge, as the kext asks. No display engine in this model's run: refused, nothing held */
    CHECK(arcxe_core_scanout_pin(xe, T1, AT, 256, 128, 1024) == -XE_ENODEV && bo->refs == 2);
    CHECK(arcxe_core_scanout_showable(xe, 0) == -1 && arcxe_core_display_flip(xe, 0, 0) == -XE_ENODEV);
    CHECK(arcxe_core_display_flip_done(xe, 0) == 1);
    arcxe_core_display_unflip(xe, 0);
    arcxe_core_scanout_unpin(xe, 0);
    CHECK(arcxe_core_display_cursor_move(xe, 0, 1, 1, 1) == -XE_ENODEV && arcxe_core_display_cursor_image(xe, 0, NULL, 0, 0) == -XE_ENODEV);
    arcxe_core_display_flip_state(xe, &st);
    CHECK(st.pins == 0 && st.pinned == 0 && !st.head[0].active && !st.head[1].flipped);

    /* with one: pinned by its address; another process's address, an address of nothing, system memory: not */
    mock_poke32(os, 0x70008, 0);
    mock_poke32(os, 0x70180, 0);
    CHECK(xe_display_init(xe) == 0);
    CHECK(arcxe_core_scanout_pin(xe, T2, AT, 256, 128, 1024) == -XE_EINVAL);
    CHECK(arcxe_core_scanout_pin(xe, T1, AT + SIZE, 256, 128, 1024) == -XE_EINVAL);
    CHECK(arcxe_core_scanout_pin(xe, T1, AT + SZ_2M, 16, 16, 64) == -XE_EINVAL);
    CHECK(arcxe_core_scanout_pin(xe, T1, AT + 0x1000, 256, 128, 1024) == -XE_EINVAL);    /* (the picture would reach beyond it) */
    slot = arcxe_core_scanout_pin(xe, T1, AT, 256, 128, 1024);
    CHECK(slot == 0 && bo->refs == 3);
    arcxe_core_display_flip_state(xe, &st);
    CHECK(st.pins == 1 && st.pinned == 1 && st.refused == 2);
    /* the process closes its connection with the buffer pinned: the buffer lives until it is let go of */
    xe_file_close(xe, f);
    CHECK(xe->bos_live == base_bos + 1 && xe->display.scanout[0].bo == bo && bo->refs == 1);
    arcxe_core_scanout_unpin(xe, 0);
    CHECK(xe->bos_live == base_bos);
    arcxe_core_display_flip_state(xe, &st);
    CHECK(st.unpins == 1 && st.pinned == 0);
    xe_file_close(xe, g);
    done6(os, xe);
}
