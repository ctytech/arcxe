/* SPDX-License-Identifier: MIT */
/*
 * Scaled modes (ArcXe 0.30.0, ArcXeFB 0.11.0): a framebuffer of another size than the monitor's mode, fitted to it by
 * the pipe's scaler, which is what macOS's "looks like" resolutions are. The framebuffer driver's rules
 * (arcxefb_modes.h: which timings it takes of the ones macOS asks about, the list it keeps of the ones installed)
 * are run here with no kernel, and held to the core's own answers: what the driver takes, the core lights.
 */

/* A timing as macOS would ask about it: the monitor's mode m with a framebuffer of w x h. */
static struct arcxefb_timing scaled_timing(const struct ArcXeDisplayMode *m, u32 id, u32 w, u32 h)
{
    struct arcxefb_timing t;

    memset(&t, 0, sizeof(t));
    t.id = id;
    t.clockHz = (u64)m->clock * 1000;
    t.hActive = m->width;
    t.hBlanking = m->htotal - m->width;
    t.vActive = m->height;
    t.vBlanking = m->vtotal - m->height;
    t.scaledWidth = w;
    t.scaledHeight = h;
    return t;
}

static void test_scaled_modes(void)
{
    static const u16 sizes[][2] = {
        { 3840, 2160 }, { 5120, 2880 }, { 3200, 1800 }, { 1920, 1080 }, { 1280, 720 }, { 2560, 1600 }, { 3008, 1692 },
        { 7680, 4320 }, { 7679, 4319 }, { 5120, 1440 }, { 640, 480 }, { 639, 480 }, { 4096, 2304 }, { 2560, 1440 },
        { 5121, 2880 }, { 1024, 768 }, { 3840, 1080 }, { 800, 4320 }, { 6016, 3384 }, { 1920, 1200 },
    };
    static struct ArcXeFBDisplay disp;
    static struct arcxefb_scaled list;
    struct arcxefb_timing t[8];
    struct ArcXeDisplayState st;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    struct xe_display_request req = { .port = -1 };
    const struct ArcXeDisplayMode *m, *fast = NULL;
    u64 place = 0;
    u32 i, k, w, h, index = 0, taken = 0, refused = 0;

    if (!os)
        return;
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    /* the head in a place of 64 MiB, as a framebuffer driver's screen is: every mode set in the same memory */
    CHECK(xe_display_place(&xe, 0, 64 * (u64)SZ_1M, &place) == 0);
    req.fb_fixed = true; req.fb_vram_offset = place; req.fb_capacity = 64 * (u64)SZ_1M;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !d->head[0].scaled);
    arcxe_core_display_state(&xe, 0, &st);
    memset(&disp, 0, sizeof(disp));
    disp.version = ARCXE_DISPLAY_LINK_VERSION;
    disp.port = st.port;
    disp.screen.physical = 0x4000000000ull + place;
    disp.screen.capacity = 64 * (u64)SZ_1M;
    disp.screen.width = st.fbWidth; disp.screen.height = st.fbHeight; disp.screen.rowBytes = st.fbRowBytes;
    disp.screen.modeIndex = st.modeIndex;
    disp.nmodes = st.nmodes;
    memcpy(disp.modes, st.modes, sizeof(disp.modes));
    arcxe_core_display_scaler_limits(&disp.scalerMaxWidth, &disp.scalerMaxHeight, &disp.scalerMaxRateKHz);
    CHECK(disp.scalerMaxWidth == 5120 && disp.scalerMaxHeight == 4320 && disp.scalerMaxRateKHz == 1305600);
    m = &disp.modes[st.modeIndex - 1];
    CHECK(m->width == 2560 && m->height == 1440 && st.modeIndex == 1);

    /* a timing is one of the monitor's modes by its size, its blanking and its clock to within half a percent */
    t[0] = scaled_timing(m, 0, 3840, 2160);
    CHECK(arcxefb_timing_index(&disp, &t[0]) == 1 && arcxefb_timing_check(&disp, &t[0], &index) == NULL && index == 1);
    t[0].clockHz += t[0].clockHz / 250;
    CHECK(arcxefb_timing_index(&disp, &t[0]) == 1);
    t[0].clockHz += t[0].clockHz / 100;
    CHECK(arcxefb_timing_index(&disp, &t[0]) == 0 && arcxefb_timing_check(&disp, &t[0], NULL) != NULL);
    t[0] = scaled_timing(m, 0, 3840, 2160);
    t[0].hBlanking++;
    CHECK(arcxefb_timing_check(&disp, &t[0], NULL) != NULL);
    /* not scaled, stretched, rotated, inset: not taken */
    t[0] = scaled_timing(m, 0, 0, 0);
    CHECK(arcxefb_timing_check(&disp, &t[0], NULL) != NULL);
    t[0] = scaled_timing(m, 0, 3840, 2160);
    t[0].scalerFlags = 1;
    CHECK(arcxefb_timing_check(&disp, &t[0], NULL) != NULL);
    t[0].scalerFlags = 0; t[0].hInset = 8;
    CHECK(arcxefb_timing_check(&disp, &t[0], NULL) != NULL);

    /*
     * What the framebuffer driver takes, the core lights; what it does not take, the core would not light (or the
     * screen's memory does not hold). Every size, on every mode of the monitor the framebuffer offers.
     */
    for (i = 0; i < disp.nmodes; i++) {
        if (!arcxefb_mode_offered(&disp, i))
            continue;
        if (disp.modes[i].clock > 900000)
            fast = &disp.modes[i];
        for (k = 0; k < ARRAY_SIZE(sizes); k++) {
            const char *why;
            int r;

            w = sizes[k][0]; h = sizes[k][1];
            why = arcxefb_scaled_check(&disp, &disp.modes[i], w, h);
            if (w == disp.modes[i].width && h == disp.modes[i].height) {
                CHECK(why != NULL);             /* (the mode itself is no scaled mode) */
                continue;
            }
            req = (struct xe_display_request){ .port = -1, .mode_index = i + 1, .fb_width = w, .fb_height = h,
                                               .fb_fixed = true, .fb_vram_offset = place, .fb_capacity = 64 * (u64)SZ_1M };
            r = xe_display_modeset(&xe, 0, &req);
            if (!why) {
                taken++;
                CHECK(r == 0 && d->head[0].scaled && d->head[0].fb.width == w && d->head[0].fb.height == h);
                CHECK(xe_display_check(&xe, 0, 20) == 0);
            } else {
                refused++;
                /* (sizes below 640 x 480 the core would light and the driver has no use for) */
                CHECK(r != 0 || w < 640 || h < 480);
            }
        }
    }
    CHECK(taken > 40 && refused > 40 && fast != NULL);
    /* 3840 x 2160 on 2560 x 1440 at 60 Hz is the HiDPI desktop of 1920 x 1080; 5120 x 2880, that of 2560 x 1440, is
     * read four times as fast as the mode's clock: 966 MHz at 60 Hz, and more than the core clock carries at 240 */
    CHECK(arcxefb_scaled_check(&disp, m, 3840, 2160) == NULL && arcxefb_scaled_check(&disp, m, 5120, 2880) == NULL);
    CHECK(arcxefb_scaled_check(&disp, fast, 3840, 2160) != NULL && arcxefb_scaled_check(&disp, fast, 1920, 1080) == NULL);
    /* a screen of 32 MiB holds 3840 x 2160 and not 5120 x 2880; no scaler named: nothing */
    disp.screen.capacity = 32 * (u64)SZ_1M;
    CHECK(arcxefb_scaled_check(&disp, m, 3840, 2160) == NULL && arcxefb_scaled_check(&disp, m, 5120, 2880) != NULL);
    arcxefb_scaler_most(&disp, &w, &h);
    CHECK(w == 3840 && h == 2160);
    disp.screen.capacity = 64 * (u64)SZ_1M;
    arcxefb_scaler_most(&disp, &w, &h);
    CHECK(w == 5120 && h == 2880);
    disp.scalerMaxRateKHz = 0;
    CHECK(arcxefb_scaled_check(&disp, m, 3840, 2160) != NULL);
    arcxe_core_display_scaler_limits(&disp.scalerMaxWidth, &disp.scalerMaxHeight, &disp.scalerMaxRateKHz);

    /* the list macOS hands over: the scaled ones with a number of macOS's range, each number once; it replaces the
     * list before */
    t[0] = scaled_timing(m, ARCXEFB_SCALED_BASE + 0, 3840, 2160);
    t[1] = scaled_timing(m, ARCXEFB_SCALED_BASE + 1, 5120, 2880);
    t[2] = scaled_timing(m, ARCXEFB_SCALED_BASE + 1, 3200, 1800);       /* a number twice */
    t[3] = scaled_timing(m, 0x1005, 3200, 1800);                        /* not a number of that range */
    t[4] = scaled_timing(m, ARCXEFB_SCALED_BASE + 4, 7680, 4320);       /* more than the scaler takes */
    t[5] = scaled_timing(m, ARCXEFB_SCALED_BASE + 5, 0, 0);             /* not scaled */
    t[6] = scaled_timing(fast, ARCXEFB_SCALED_BASE + 6, 1920, 1080);    /* scaled up, on another of the monitor's modes */
    memset(&list, 0, sizeof(list));
    CHECK(arcxefb_scaled_install(&list, &disp, t, 7) == 3 && list.n == 3 && list.refused == 4 && list.installs == 1);
    CHECK(arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 1) && arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 1)->width == 5120);
    CHECK(arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 6)->index != 1 && arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE)->index == 1);
    CHECK(!arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 4) && !arcxefb_scaled_by_id(&list, 0x1005) &&
          !arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 5));
    CHECK(arcxefb_scaled_install(&list, &disp, t, 1) == 1 && !arcxefb_scaled_by_id(&list, ARCXEFB_SCALED_BASE + 1));
    CHECK(arcxefb_scaled_install(&list, NULL, t, 7) == 0 && arcxefb_scaled_install(&list, &disp, NULL, 0) == 0 && list.n == 0);

    /* the scaled mode as ArcXe sets it for the framebuffer driver: the monitor's mode, a framebuffer of 3840 x 2160
     * in the same place, fitted by the pipe: PIPESRC is the framebuffer, the scaler's window the whole mode, and the
     * core clock carries the faster reading (241.5 MHz x 2.25) */
    req = (struct xe_display_request){ .port = -1, .mode_index = 1, .fb_width = 3840, .fb_height = 2160, .fb_fixed = true,
                                       .fb_vram_offset = place, .fb_capacity = 64 * (u64)SZ_1M };
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].scaled && d->head[0].mode.hdisplay == 2560);
    CHECK(mock_peek32(os, 0x6001c) == (((3840u - 1) << 16) | (2160u - 1)) && (mock_peek32(os, 0x68180) >> 31));
    CHECK(mock_peek32(os, 0x68174) == ((2560u << 16) | 1440u) && mock_peek32(os, 0x68170) == 0);
    CHECK(mock_peek32(os, 0x70190) == (((2160u - 1) << 16) | (3840u - 1)) && d->cdclk >= 271688);
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.scaled && st.fbWidth == 3840 && st.fbHeight == 2160 && st.fbRowBytes == 15360 && st.modeIndex == 1 &&
          st.mode.width == 2560);
    /* ... the pointer's place is in the framebuffer's pixels, to the framebuffer's edges */
    CHECK(xe_display_cursor_on_screen(3800, 2100, 64, d->head[0].fb.width, d->head[0].fb.height) &&
          !xe_display_cursor_on_screen(3840, 100, 64, d->head[0].fb.width, d->head[0].fb.height));
    /* ... and back to the mode's own size: the scaler off */
    req.fb_width = req.fb_height = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !d->head[0].scaled && !(mock_peek32(os, 0x68180) >> 31));
    xe_display_disable(&xe);
    disp_down(&xe, os);
}
