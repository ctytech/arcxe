/* SPDX-License-Identifier: MIT */
/*
 * The pointer's compositor (kexts/ArcXe/arcxe_cursor.h) and the display pipe's copy with a pointer on its
 * destination (arcxe_pipe_copy with an overlay), against a model that knows nothing of "beneath": the frame as it
 * would be without a pointer, and the pointer's image, place and visibility. After every step the whole screen
 * must be the frame with the pointer composited where it lies, and not a byte outside the screen may be touched.
 */
#ifndef TEST_CURSOR_H
#define TEST_CURSOR_H

#include "arcxe_cursor.h"

#define CUR_W 96u
#define CUR_H 64u
#define CUR_ROW (CUR_W * 4 + 16)        /* rows longer than the picture, as a framebuffer's may be */
#define CUR_GUARD 4096u

static uint32_t cur_seed = 0x2468ace1u;
static uint32_t cur_rand(void) { cur_seed = cur_seed * 1664525u + 1013904223u; return cur_seed >> 8; }

/* the rule itself, slowly */
static uint32_t cur_model_px(uint32_t s, uint32_t d)
{
    const uint32_t a = s >> 24;
    uint32_t out = 0;
    int sh;

    d &= 0x00ffffffu;
    if (!a)
        return (s & 0x00ffffffu) == 0x00ffffffu ? d ^ 0x00ffffffu : d;
    for (sh = 0; sh < 24; sh += 8) {
        const uint32_t c = (s >> sh) & 0xff, b = (d >> sh) & 0xff;

        out |= ((c * a + b * (255 - a) + 127) / 255) << sh;
    }
    return out;
}

struct cur_model {
    uint32_t frame[CUR_W * CUR_H];              /* the picture without a pointer */
    uint32_t image[ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX];
    uint32_t w, h;
    int32_t x, y;
    int visible;
};

/* the screen must be the model's frame with the model's pointer on it; the padding and the guards untouched */
static int cur_screen_is(const uint8_t *mem, const struct cur_model *m)
{
    uint32_t x, y;
    size_t i;

    for (i = 0; i < CUR_GUARD; i++)
        if (mem[i] != 0xa5 || mem[CUR_GUARD + (size_t)CUR_ROW * CUR_H + i] != 0xa5)
            return 0;
    for (y = 0; y < CUR_H; y++) {
        const uint8_t *row = mem + CUR_GUARD + (size_t)y * CUR_ROW;

        for (x = 0; x < CUR_W; x++) {
            uint32_t want = m->frame[y * CUR_W + x], got;
            const int64_t ix = (int64_t)x - m->x, iy = (int64_t)y - m->y;

            if (m->visible && m->w && ix >= 0 && iy >= 0 && ix < m->w && iy < m->h)
                want = cur_model_px(m->image[iy * m->w + ix], want);
            memcpy(&got, row + x * 4, 4);
            if (got != want)
                return 0;
        }
        for (i = CUR_W * 4; i < CUR_ROW; i++)
            if (row[i] != 0x5a)
                return 0;
    }
    return 1;
}

static uint32_t cur_random_pixel(void)
{
    const uint32_t k = cur_rand() % 8;
    const uint32_t rgb = cur_rand() & 0x00ffffffu;

    if (k == 0) return 0;                               /* transparent */
    if (k == 1) return ARCXE_CURSOR_INVERT;             /* inverting */
    if (k < 5) return 0xff000000u | rgb;                /* opaque */
    return ((cur_rand() % 254 + 1) << 24) | rgb;        /* in between */
}

static void test_cursor(void)
{
    uint8_t *mem = malloc(CUR_GUARD * 2 + (size_t)CUR_ROW * CUR_H);
    struct arcxe_cursor *c = calloc(1, sizeof(*c));
    struct cur_model *m = calloc(1, sizeof(*m));
    uint32_t *img = malloc(sizeof(uint32_t) * ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX);
    uint32_t *srcpx = malloc(sizeof(uint32_t) * CUR_W * CUR_H);
    struct arcxe_cursor_screen scr;
    unsigned step, x, y, bad = 0, a;

    CHECK(mem && c && m && img && srcpx);
    if (!mem || !c || !m || !img || !srcpx)
        return;

    /* the blend, against the slow rule: every alpha, the corners of colour and a few hundred thousand others */
    for (a = 0; a < 256; a++) {
        static const uint32_t edge[] = { 0x000000, 0xffffff, 0xff0000, 0x00ff00, 0x0000ff, 0x808080, 0x010101, 0xfefefe };
        unsigned i, j;

        for (i = 0; i < 8; i++)
            for (j = 0; j < 8; j++)
                bad += arcxe_cursor_px((a << 24) | edge[i], edge[j]) != cur_model_px((a << 24) | edge[i], edge[j]);
        for (i = 0; i < 1000; i++) {
            const uint32_t s = (a << 24) | (cur_rand() & 0xffffff), d = cur_rand() | (cur_rand() << 24);

            bad += arcxe_cursor_px(s, d & 0x00ffffffu) != cur_model_px(s, d);
        }
    }
    CHECK(bad == 0);
    CHECK(arcxe_cursor_px(0xff123456u, 0x00abcdefu) == 0x00123456u);
    CHECK(arcxe_cursor_px(0x00000000u, 0x00abcdefu) == 0x00abcdefu);
    CHECK(arcxe_cursor_px(ARCXE_CURSOR_INVERT, 0x00abcdefu) == 0x00543210u);

    memset(mem, 0xa5, CUR_GUARD * 2 + (size_t)CUR_ROW * CUR_H);
    memset(mem + CUR_GUARD, 0x5a, (size_t)CUR_ROW * CUR_H);
    scr.base = mem + CUR_GUARD;
    scr.width = CUR_W; scr.height = CUR_H; scr.bytes_per_row = CUR_ROW;
    for (y = 0; y < CUR_H; y++)
        for (x = 0; x < CUR_W; x++) {
            m->frame[y * CUR_W + x] = cur_rand() & 0x00ffffffu;
            memcpy(scr.base + (size_t)y * CUR_ROW + x * 4, &m->frame[y * CUR_W + x], 4);
        }
    CHECK(cur_screen_is(mem, m));

    /* nothing is drawn before there is an image, wherever it is put and whatever is asked */
    arcxe_cursor_set(c, &scr, NULL, 0, 0, 10, 10, 1);
    CHECK(!c->drawn && cur_screen_is(mem, m));
    CHECK(arcxe_cursor_validate(c, &scr) == 0);
    /* no screen: nothing happens, nothing is touched */
    arcxe_cursor_set(c, NULL, NULL, 0, 0, 3, 3, 1);
    CHECK(!c->drawn);
    /* an image that is too large takes the pointer off and leaves none in force */
    arcxe_cursor_set(c, &scr, img, ARCXE_CURSOR_MAX + 1, 4, 5, 5, 1);
    CHECK(!c->drawn && !c->w && cur_screen_is(mem, m));

    bad = 0;
    for (step = 0; step < 6000 && !bad; step++) {
        const uint32_t op = cur_rand() % 16;

        if (op < 6) {                                                           /* a move: on, half off, off the screen */
            m->x = (int32_t)(cur_rand() % (CUR_W + 80)) - 40;
            m->y = (int32_t)(cur_rand() % (CUR_H + 80)) - 40;
            arcxe_cursor_set(c, &scr, NULL, 0, 0, m->x, m->y, m->visible);
        } else if (op < 8) {                                                    /* a new image */
            uint32_t i;

            m->w = cur_rand() % 40 + 1;
            m->h = cur_rand() % 40 + 1;
            if (step % 97 == 0) m->w = m->h = ARCXE_CURSOR_MAX;                /* the largest there is: larger than the screen */
            for (i = 0; i < m->w * m->h; i++)
                m->image[i] = img[i] = cur_random_pixel();
            arcxe_cursor_set(c, &scr, img, m->w, m->h, m->x, m->y, m->visible);
        } else if (op == 8) {                                                   /* shown, hidden */
            m->visible = !m->visible;
            arcxe_cursor_set(c, &scr, NULL, 0, 0, m->x, m->y, m->visible);
        } else if (op < 13) {                                                   /* a frame, whole or a dirty part, through the pipe's copy */
            struct arcxe_pipe_image src, dst;
            struct arcxe_pipe_rect full = { 0, 0, CUR_W, CUR_H }, dirty;
            uint64_t pixels = 0;
            const int part = cur_rand() % 2;

            dirty.x = cur_rand() % CUR_W; dirty.y = cur_rand() % CUR_H;
            dirty.w = cur_rand() % (CUR_W - dirty.x) + 1; dirty.h = cur_rand() % (CUR_H - dirty.y) + 1;
            for (y = 0; y < CUR_H; y++)
                for (x = 0; x < CUR_W; x++) {
                    srcpx[y * CUR_W + x] = cur_rand() & 0x00ffffffu;
                    if (!part || ((int64_t)x >= dirty.x && (int64_t)x < dirty.x + dirty.w && (int64_t)y >= dirty.y &&
                                  (int64_t)y < dirty.y + dirty.h))
                        m->frame[y * CUR_W + x] = srcpx[y * CUR_W + x];
                }
            memset(&src, 0, sizeof(src));
            memset(&dst, 0, sizeof(dst));
            src.base = (uint8_t *)srcpx; src.bytes = sizeof(uint32_t) * CUR_W * CUR_H;
            src.width = CUR_W; src.height = CUR_H; src.bytes_per_row = CUR_W * 4; src.format = ARCXE_PIPE_FORMAT_BGRA;
            dst.base = scr.base; dst.bytes = (uint64_t)CUR_ROW * (CUR_H - 1) + CUR_W * 4;
            dst.width = CUR_W; dst.height = CUR_H; dst.bytes_per_row = CUR_ROW; dst.format = ARCXE_PIPE_FORMAT_BGRA;
            dst.overlay = c;
            bad += arcxe_pipe_copy(&src, &dst, &full, &full, part ? &dirty : NULL, &pixels) != 0;
            bad += pixels != (part ? (uint64_t)dirty.w * dirty.h : (uint64_t)CUR_W * CUR_H);
        } else {                                                                /* somebody writes the screen and tells nobody */
            const uint32_t rx = cur_rand() % CUR_W, ry = cur_rand() % CUR_H;
            const uint32_t rw = cur_rand() % (CUR_W - rx) + 1, rh = cur_rand() % (CUR_H - ry) + 1;

            for (y = ry; y < ry + rh; y++)
                for (x = rx; x < rx + rw; x++) {
                    /* (sometimes exactly what is on the screen already: then nothing can be told, and nothing need be) */
                    uint32_t v = cur_rand() & 0x00ffffffu;

                    if (cur_rand() % 16 == 0) memcpy(&v, scr.base + (size_t)y * CUR_ROW + x * 4, 4);
                    else memcpy(scr.base + (size_t)y * CUR_ROW + x * 4, &v, 4);
                    m->frame[y * CUR_W + x] = v;
                }
            /* (a pixel left as it was keeps the frame the model had under the pointer: put that back in the model) */
            for (y = ry; y < ry + rh; y++)
                for (x = rx; x < rx + rw; x++) {
                    const int64_t ix = (int64_t)x - c->dx, iy = (int64_t)y - c->dy;
                    uint32_t on;

                    memcpy(&on, scr.base + (size_t)y * CUR_ROW + x * 4, 4);
                    if (c->drawn && ix >= 0 && iy >= 0 && ix < c->dw && iy < c->dh && on == c->shown[iy * c->dw + ix])
                        m->frame[y * CUR_W + x] = c->under[iy * c->dw + ix];
                }
            if (cur_rand() % 2) {
                arcxe_cursor_validate(c, &scr);
            } else {                                                            /* the watch: a row a step, once around */
                uint32_t row = cur_rand() % 300, n;

                for (n = 0; n < ARCXE_CURSOR_MAX; n++)
                    arcxe_cursor_watch(c, &scr, &row);
            }
            bad += arcxe_cursor_validate(c, &scr) != 0;                         /* the next look finds nothing */
        }
        bad += !cur_screen_is(mem, m);
        /* what is noted as drawn is what the model has */
        if (c->drawn)
            bad += !(m->visible && c->dx == m->x && c->dy == m->y && c->dw == m->w && c->dh == m->h);
    }
    CHECK(bad == 0);
    CHECK(step == 6000);
    CHECK(c->paints > 100 && c->erases > 100 && c->rows > 100 && c->healed > 100);

    /* off it comes, and the screen is the frame alone */
    m->visible = 0;
    arcxe_cursor_set(c, &scr, NULL, 0, 0, m->x, m->y, 0);
    CHECK(!c->drawn && cur_screen_is(mem, m));

    /* the top byte of a frame's pixels is no colour: it does not reach what is beneath the pointer */
    {
        uint32_t one = 0x80ff0000u, px = 0xcd102030u, got = 0;
        struct arcxe_pipe_image src, dst;
        struct arcxe_pipe_rect r = { 0, 0, 1, 1 }, at = { 7, 9, 1, 1 };

        m->w = m->h = 1; m->image[0] = one; m->x = 7; m->y = 9; m->visible = 1;
        arcxe_cursor_set(c, &scr, &one, 1, 1, 7, 9, 1);
        memset(&src, 0, sizeof(src));
        memset(&dst, 0, sizeof(dst));
        src.base = (uint8_t *)&px; src.bytes = 4; src.width = src.height = 1; src.bytes_per_row = 4; src.format = ARCXE_PIPE_FORMAT_BGRA;
        dst.base = scr.base; dst.bytes = (uint64_t)CUR_ROW * (CUR_H - 1) + CUR_W * 4;
        dst.width = CUR_W; dst.height = CUR_H; dst.bytes_per_row = CUR_ROW; dst.format = ARCXE_PIPE_FORMAT_BGRA;
        dst.overlay = c;
        CHECK(arcxe_pipe_copy(&src, &dst, &r, &at, NULL, NULL) == 0);
        memcpy(&got, scr.base + (size_t)9 * CUR_ROW + 7 * 4, 4);
        CHECK(got == cur_model_px(one, 0x00102030u));
        CHECK(c->under[0] == 0x00102030u);
    }

    free(srcpx);
    free(img);
    free(m);
    free(c);
    free(mem);
}

#endif
