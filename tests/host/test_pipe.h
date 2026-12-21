/* SPDX-License-Identifier: MIT */
/*
 * The pipe stage (ArcXe 0.10.0): the display pipe's logic (kexts/ArcXe/arcxe_pipe.h) against the model's AGDC base
 * class, IOSurface, message port and presentation code (tests/host/mock_os.c). Included by test_core.c.
 *
 *   test_pipe_agdc           the AGDC object's four answers, byte for byte, and what it refuses
 *   test_pipe_switch         when the object exists: pipe=1, by hand, serving, for a time; what the base class asks
 *   test_pipe_presentment    how user space decides that the framebuffer has a pipe, and that in this stage only
 *                            the test program's door gets that far
 *   test_pipe_copy           the copy: rectangles, rows, what is refused
 *   test_pipe_transactions   a client's life: the six selectors, the block, the message
 *   test_pipe_marks          a surface the card is still writing
 *   test_pipe_clients        two clients, one that dies, a surface that goes
 */

#define PIPE_TASK_A ((const void *)(uintptr_t)0x7a0000)
#define PIPE_TASK_B ((const void *)(uintptr_t)0x7b0000)
#define PIPE_OWNER(task) ((uint64_t)(uintptr_t)(task))
#define PIPE_BGRA ARCXE_PIPE_FORMAT_BGRA

static void pipe_agdc_setup(struct xe_os *os, struct arcxe_agdc *a)
{
    os->pipe_fb_object = 0xffffff80aa000100ull;
    os->pipe_pci_object = 0xffffff80aa000200ull;
    os->pipe_fb_id = 0x100000425ull;
    os->pipe_pci_id = 0x1000002a1ull;
    arcxe_agdc_init(a, 0x8086, 0x56a1, 2560, 1440, os->pipe_pci_object, os->pipe_fb_object);
    os->agdc = a;
}

static bool pipe_all(const uint8_t *p, size_t from, size_t to, uint8_t v)
{
    size_t i;

    for (i = from; i < to; i++)
        if (p[i] != v)
            return false;
    return true;
}

static void test_pipe_agdc(void)
{
    struct xe_os *os = mock_create();
    struct arcxe_agdc a;
    static uint8_t in[ARCXE_AGDC_PIPELINE_BYTES + 16], out[ARCXE_AGDC_PIPELINE_BYTES + 16];
    size_t size;
    unsigned kind;

    pipe_agdc_setup(os, &a);
    CHECK(arcxe_agdc_valid(&a));

    /* attribute 1: who it is. 0x2c bytes: a version, a name, the PCI IDs (the vendor in the low half), class 2 */
    memset(out, 0xa5, sizeof(out));
    size = ARCXE_AGDC_VENDOR_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 1, NULL, 0, out, &size) == ARCXE_KIO_OK);
    CHECK(arcxe_rd32(out, 0) == 0x10000 && !strcmp((const char *)out + 4, "ArcXe") && pipe_all(out, 4 + 6, 0x24, 0));
    CHECK(arcxe_rd32(out, 0x24) == 0x56a18086 && (arcxe_rd32(out, 0x24) & 0xffff) == 0x8086);
    CHECK(arcxe_rd32(out, 0x28) == 2);
    CHECK(pipe_all(out, 0x2c, 0x40, 0xa5));                         /* nothing written beyond the answer */
    /* an answer of another size is not given, and nothing is written */
    memset(out, 0xa5, sizeof(out));
    size = ARCXE_AGDC_VENDOR_BYTES - 1;
    CHECK(arcxe_agdc_attribute(&a, 1, NULL, 0, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0x40, 0xa5));
    size = ARCXE_AGDC_VENDOR_BYTES + 1;
    CHECK(arcxe_agdc_attribute(&a, 1, NULL, 0, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0x40, 0xa5));
    size = ARCXE_AGDC_VENDOR_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 1, NULL, 0, NULL, &size) == ARCXE_KIO_UNSUPPORTED);
    CHECK(arcxe_agdc_attribute(&a, 1, NULL, 0, out, NULL) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0x40, 0xa5));
    CHECK(a.asked_vendor == 5 && a.bad_sizes == 4);

    /* attribute 0x980: the framebuffers. In the kernel the answer names objects; four masks with bit 1, five
     * counts of 1, the PCI device, the one framebuffer, nineteen empty places */
    memset(out, 0xa5, sizeof(out));
    size = ARCXE_AGDC_FBS_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x980, NULL, 0, out, &size) == ARCXE_KIO_OK);
    CHECK(arcxe_rd64(out, 0) == 2 && arcxe_rd64(out, 8) == 2 && arcxe_rd64(out, 0x10) == 2 && arcxe_rd64(out, 0x18) == 2);
    CHECK(arcxe_rd32(out, 0x20) == 1 && arcxe_rd32(out, 0x24) == 1 && arcxe_rd32(out, 0x28) == 1 && arcxe_rd32(out, 0x2c) == 1 &&
          arcxe_rd32(out, 0x30) == 1);
    CHECK(arcxe_rd64(out, 0x34) == os->pipe_pci_object && arcxe_rd64(out, 0x3c) == os->pipe_fb_object);
    CHECK(pipe_all(out, 0x44, 0xdc, 0) && pipe_all(out, 0xdc, 0xf0, 0xa5));
    /* ... and as it leaves the kernel, registry IDs, with no address left in it */
    arcxe_agdc_fbs_ids(out, mock_registry_id, os);
    CHECK(arcxe_rd64(out, 0x34) == os->pipe_pci_id && arcxe_rd64(out, 0x3c) == os->pipe_fb_id && pipe_all(out, 0x44, 0xdc, 0));
    CHECK(arcxe_rd32(out, 0x30) == 1 && arcxe_rd64(out, 0) == 2);
    {
        /* an entry beyond the count, and one beyond the eight the base class converts, never leaves as it is */
        uint8_t odd[ARCXE_AGDC_FBS_BYTES];
        size_t i;

        memset(odd, 0, sizeof(odd));
        arcxe_wr32(odd, 0x30, 12);
        for (i = 0; i < 20; i++)
            arcxe_wr64(odd, 0x3c + 8 * i, os->pipe_fb_object);
        arcxe_agdc_fbs_ids(odd, mock_registry_id, os);
        for (i = 0; i < 20; i++)
            CHECK(arcxe_rd64(odd, 0x3c + 8 * i) == (i < 8 ? os->pipe_fb_id : 0));
        /* an object the registry does not know becomes 0, not an address */
        arcxe_wr32(odd, 0x30, 1);
        arcxe_wr64(odd, 0x34, 0xffffff8012345678ull);
        arcxe_wr64(odd, 0x3c, 0xffffff8012345679ull);
        arcxe_agdc_fbs_ids(odd, mock_registry_id, os);
        CHECK(arcxe_rd64(odd, 0x34) == 0 && arcxe_rd64(odd, 0x3c) == 0);
    }
    memset(out, 0xa5, sizeof(out));
    size = 0xd8;
    CHECK(arcxe_agdc_attribute(&a, 0x980, NULL, 0, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0xf0, 0xa5));

    /* attribute 0x921: the end point. The mode's width and height where user space reads them (+0x44, +0x54),
     * no pixel clock (+0x2c: user space then takes 60 Hz), no blanking (+0x48, +0x58) */
    memset(out, 0xa5, sizeof(out));
    memset(in, 0, sizeof(in));
    size = ARCXE_AGDC_ENDPOINT_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
    CHECK(arcxe_rd32(out, 0x44) == 2560 && arcxe_rd32(out, 0x54) == 1440 && arcxe_rd32(out, 0x1c) == 2560 && arcxe_rd32(out, 0x20) == 1440);
    CHECK(arcxe_rd64(out, 0x2c) == 0 && arcxe_rd32(out, 0x48) == 0 && arcxe_rd32(out, 0x58) == 0);
    CHECK(arcxe_rd64(out, 0x08) == 1 && arcxe_rd64(out, 0x84) == 1 && arcxe_rd64(out, 0) == 0);
    CHECK(pipe_all(out, 0x10, 0x1c, 0) && pipe_all(out, 0x24, 0x44, 0) && pipe_all(out, 0x58, 0x84, 0) && pipe_all(out, 0x8c, 0xb0, 0));
    CHECK(pipe_all(out, 0xb0, 0xc0, 0xa5));
    /* in and out are one buffer when user space asks: the index is read before the answer is written */
    memset(out, 0, sizeof(out));
    size = ARCXE_AGDC_ENDPOINT_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x921, out, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK && arcxe_rd32(out, 0x44) == 2560);
    /* there is one framebuffer: no end point for a second */
    arcxe_wr32(in, 0, 1);
    memset(out, 0xa5, sizeof(out));
    CHECK(arcxe_agdc_attribute(&a, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0xc0, 0xa5));
    size = ARCXE_AGDC_ENDPOINT_BYTES - 8;
    arcxe_wr32(in, 0, 0);
    CHECK(arcxe_agdc_attribute(&a, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 0xc0, 0xa5));
    /* without bytes in (the kernel's own callers send none) the answer is the one framebuffer's */
    size = ARCXE_AGDC_ENDPOINT_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x921, NULL, 0, out, &size) == ARCXE_KIO_OK && arcxe_rd32(out, 0x54) == 1440);

    /* attribute 0x711: sixteen kinds are asked, one is there: the planes. One plane, no flags, no blending, one
     * record in each of its two lists: the mode's height, width, height, width, and the format bit for BGRA */
    for (kind = 1; kind; kind = kind << 1 & 0xffff) {
        const size_t before = a.asked_other_kinds;
        uint32_t r;

        memset(in, 0, sizeof(in));
        memset(out, 0xa5, sizeof(out));
        arcxe_wr32(in, 0, 0);
        arcxe_wr32(in, 4, kind);
        arcxe_wr32(in, 8, 8);
        size = ARCXE_AGDC_PIPELINE_BYTES;
        r = arcxe_agdc_attribute(&a, 0x711, in, ARCXE_AGDC_PIPELINE_BYTES, out, &size);
        if (kind != ARCXE_AGDC_KIND_PLANE) {
            CHECK(r == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, sizeof(out), 0xa5) && a.asked_other_kinds == before + 1);
            continue;
        }
        CHECK(r == ARCXE_KIO_OK && arcxe_rd32(out, 8) == 1);
        CHECK(pipe_all(out, 0, 8, 0xa5));                           /* the two words the caller sent stay the caller's */
        CHECK(arcxe_rd32(out, 0x0c) == 0 && arcxe_rd32(out, 0x10) == 0 && pipe_all(out, 0x14, 0x0c + 0x1c, 0));
        CHECK(arcxe_rd32(out, 0x0c + 0x1c) == 1 && arcxe_rd32(out, 0x0c + 0x20) == 0);
        CHECK(arcxe_rd32(out, 0x30) == 1440 && arcxe_rd32(out, 0x34) == 2560 && arcxe_rd32(out, 0x38) == 1440 &&
              arcxe_rd32(out, 0x3c) == 2560 && arcxe_rd32(out, 0x40) == 0x10000);
        CHECK(pipe_all(out, 0x44, 0x0c + 0x1a4, 0));
        CHECK(arcxe_rd32(out, 0x0c + 0x1a4) == 1 && arcxe_rd32(out, 0x0c + 0x1a8) == 0);
        CHECK(arcxe_rd32(out, 0x1b8) == 1440 && arcxe_rd32(out, 0x1bc) == 2560 && arcxe_rd32(out, 0x1c0) == 1440 &&
              arcxe_rd32(out, 0x1c4) == 2560 && arcxe_rd32(out, 0x1c8) == 0x10000);
        CHECK(pipe_all(out, 0x1cc, 0x0c + ARCXE_AGDC_PLANE_BYTES, 0));
        CHECK(pipe_all(out, 0x0c + ARCXE_AGDC_PLANE_BYTES, sizeof(out), 0xa5));    /* one entry, nothing behind it */
    }
    CHECK(a.asked_planes == 1 && a.asked_other_kinds == 15);
    /* one buffer for both, as user space sends it */
    memset(in, 0, sizeof(in));
    arcxe_wr32(in, 4, ARCXE_AGDC_KIND_PLANE);
    arcxe_wr32(in, 8, 8);
    size = ARCXE_AGDC_PIPELINE_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x711, in, ARCXE_AGDC_PIPELINE_BYTES, in, &size) == ARCXE_KIO_OK && arcxe_rd32(in, 8) == 1 &&
          arcxe_rd32(in, 0x40) == 0x10000 && arcxe_rd32(in, 4) == ARCXE_AGDC_KIND_PLANE);
    /* the second framebuffer has no planes; wrong sizes; nothing in */
    memset(in, 0, sizeof(in));
    arcxe_wr32(in, 0, 1);
    arcxe_wr32(in, 4, ARCXE_AGDC_KIND_PLANE);
    memset(out, 0xa5, sizeof(out));
    CHECK(arcxe_agdc_attribute(&a, 0x711, in, ARCXE_AGDC_PIPELINE_BYTES, out, &size) == ARCXE_KIO_BAD_ARGUMENT && pipe_all(out, 0, sizeof(out), 0xa5));
    arcxe_wr32(in, 0, 0);
    CHECK(arcxe_agdc_attribute(&a, 0x711, in, ARCXE_AGDC_PIPELINE_BYTES - 4, out, &size) == ARCXE_KIO_UNSUPPORTED);
    size = ARCXE_AGDC_PIPELINE_BYTES - 4;
    CHECK(arcxe_agdc_attribute(&a, 0x711, in, ARCXE_AGDC_PIPELINE_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED);
    size = ARCXE_AGDC_PIPELINE_BYTES;
    CHECK(arcxe_agdc_attribute(&a, 0x711, NULL, 0, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, sizeof(out), 0xa5));

    /* everything else the class's callers ask is "unsupported": the wrangler's start signal, the link's
     * capabilities, the display policy, the packet for HDR, power */
    {
        static const uint32_t others[] = { 0, 2, 3, 0x10, 0x20, 0x80, 0x300, 0x704, 0x712, 0x713, 0x920, 0x922, 0x925,
                                           0x981, 0x986, 0x988, 0x1000, 0x1200, 0x2001, 0x4100, 0xffffffff };
        unsigned i;
        const uint32_t unknown0 = a.asked_unknown, init0 = a.asked_init;

        for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            uint32_t flags = 7;

            memset(out, 0xa5, sizeof(out));
            size = sizeof(out);
            CHECK(arcxe_agdc_attribute(&a, others[i], &flags, 4, out, &size) == ARCXE_KIO_UNSUPPORTED);
            CHECK(pipe_all(out, 0, sizeof(out), 0xa5) && flags == 7);
            size = 4;
            CHECK(arcxe_agdc_attribute(&a, others[i], NULL, 0, out, &size) == ARCXE_KIO_UNSUPPORTED && pipe_all(out, 0, 16, 0xa5));
        }
        CHECK(a.asked_init == init0 + 2 && a.asked_unknown == unknown0 + 2 * (sizeof(others) / sizeof(others[0]) - 1));
        CHECK(a.last_unknown == 0xffffffff);
    }

    /* an object is made only for a card with a framebuffer and a mode */
    {
        struct arcxe_agdc b = a;

        b.fb_object = 0;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.pci_object = 0;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.vendor = 0x10de;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.width = 0;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.height = 100;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.width = 20000;
        CHECK(!arcxe_agdc_valid(&b));
        b = a; b.width = 640; b.height = 480;
        CHECK(arcxe_agdc_valid(&b));
        b = a; b.width = 16384; b.height = 16384;
        CHECK(arcxe_agdc_valid(&b));
    }

    /* a second framebuffer (a second monitor's): the second entry of the list, framebuffer 1 to the two
     * attributes that are asked for a framebuffer by its place there, with a mode of its own */
    {
        struct arcxe_agdc b = a;
        const uint64_t second = os->pipe_fb_object + 0x1000;

        CHECK(arcxe_agdc_fbs(&b) == 1 && arcxe_agdc_fb_width(&b, 1) == 2560);
        arcxe_agdc_extra(&b, 1, second, 0, 0);
        CHECK(arcxe_agdc_valid(&b) && arcxe_agdc_fbs(&b) == 2);
        memset(out, 0xa5, sizeof(out));
        size = ARCXE_AGDC_FBS_BYTES;
        CHECK(arcxe_agdc_attribute(&b, 0x980, NULL, 0, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd64(out, 0) == 6 && arcxe_rd64(out, 8) == 6 && arcxe_rd64(out, 0x10) == 6 && arcxe_rd64(out, 0x18) == 6);
        CHECK(arcxe_rd32(out, 0x20) == 2 && arcxe_rd32(out, 0x24) == 2 && arcxe_rd32(out, 0x28) == 2 && arcxe_rd32(out, 0x2c) == 2 &&
              arcxe_rd32(out, 0x30) == 2);
        CHECK(arcxe_rd64(out, 0x34) == os->pipe_pci_object && arcxe_rd64(out, 0x3c) == os->pipe_fb_object &&
              arcxe_rd64(out, 0x44) == second && pipe_all(out, 0x4c, 0xdc, 0) && pipe_all(out, 0xdc, 0xf0, 0xa5));
        /* until it is lit its end point has the first one's size; then its own. The first one's is not changed by it */
        memset(in, 0, sizeof(in));
        arcxe_wr32(in, 0, 1);
        size = ARCXE_AGDC_ENDPOINT_BYTES;
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd32(out, 0x44) == 2560 && arcxe_rd32(out, 0x54) == 1440);
        arcxe_agdc_extra(&b, 1, second, 1920, 1080);
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd32(out, 0x44) == 1920 && arcxe_rd32(out, 0x54) == 1080 && arcxe_rd32(out, 0x1c) == 1920);
        arcxe_wr32(in, 0, 0);
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd32(out, 0x44) == 2560 && arcxe_rd32(out, 0x54) == 1440);
        arcxe_wr32(in, 0, 2);
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED);
        /* its plane: the same one kind, with its own mode's size */
        {
            static uint8_t pin[ARCXE_AGDC_PIPELINE_BYTES], pout[ARCXE_AGDC_PIPELINE_BYTES];
            size_t psize = ARCXE_AGDC_PIPELINE_BYTES;

            memset(pin, 0, sizeof(pin));
            arcxe_wr32(pin, 0, 1);
            arcxe_wr32(pin, 4, ARCXE_AGDC_KIND_PLANE);
            CHECK(arcxe_agdc_attribute(&b, 0x711, pin, sizeof(pin), pout, &psize) == ARCXE_KIO_OK);
            CHECK(arcxe_rd32(pout, 8) == 1 && arcxe_rd32(pout, 0x0c + 0x24) == 1080 && arcxe_rd32(pout, 0x0c + 0x24 + 4) == 1920);
            CHECK(arcxe_rd32(pout, 0x0c + 0x1ac) == 1080 && arcxe_rd32(pout, 0x0c + 0x1ac + 4) == 1920);
            arcxe_wr32(pin, 0, 0);
            CHECK(arcxe_agdc_attribute(&b, 0x711, pin, sizeof(pin), pout, &psize) == ARCXE_KIO_OK);
            CHECK(arcxe_rd32(pout, 0x0c + 0x24) == 1440 && arcxe_rd32(pout, 0x0c + 0x24 + 4) == 2560);
            arcxe_wr32(pin, 0, 2);
            CHECK(arcxe_agdc_attribute(&b, 0x711, pin, sizeof(pin), pout, &psize) == ARCXE_KIO_BAD_ARGUMENT);
        }
    }

    /* a third (a third monitor's, 0.23.0): the third entry, framebuffer 2; and none counted after a gap */
    {
        struct arcxe_agdc b = a;
        const uint64_t second = os->pipe_fb_object + 0x1000, third = os->pipe_fb_object + 0x2000;

        arcxe_agdc_extra(&b, 2, third, 1920, 1080);
        CHECK(arcxe_agdc_fbs(&b) == 1);                             /* (no second: the third is not counted) */
        arcxe_agdc_extra(&b, 1, second, 0, 0);
        arcxe_agdc_extra(&b, 4, second, 0, 0);                      /* (no fifth place: nothing) */
        CHECK(arcxe_agdc_valid(&b) && arcxe_agdc_fbs(&b) == 3);
        memset(out, 0xa5, sizeof(out));
        size = ARCXE_AGDC_FBS_BYTES;
        CHECK(arcxe_agdc_attribute(&b, 0x980, NULL, 0, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd64(out, 0) == 14 && arcxe_rd64(out, 8) == 14 && arcxe_rd64(out, 0x10) == 14 && arcxe_rd64(out, 0x18) == 14);
        CHECK(arcxe_rd32(out, 0x20) == 3 && arcxe_rd32(out, 0x30) == 3);
        CHECK(arcxe_rd64(out, 0x3c) == os->pipe_fb_object && arcxe_rd64(out, 0x44) == second && arcxe_rd64(out, 0x4c) == third &&
              pipe_all(out, 0x54, 0xdc, 0));
        memset(in, 0, sizeof(in));
        arcxe_wr32(in, 0, 2);
        size = ARCXE_AGDC_ENDPOINT_BYTES;
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd32(out, 0x44) == 1920 && arcxe_rd32(out, 0x54) == 1080);
        arcxe_wr32(in, 0, 1);
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd32(out, 0x44) == 2560 && arcxe_rd32(out, 0x54) == 1440);
        arcxe_wr32(in, 0, 3);
        CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED);
        /* a client chooses among the three pipes */
        {
            struct arcxe_pipe_client c;
            uint64_t id = 9;

            arcxe_pipe_client_init(&c, 7);
            c.pipes = arcxe_agdc_fbs(&b);
            CHECK(arcxe_pipe_set_index(&c, 2, &id) == ARCXE_KIO_OK && c.index == 2 && id == 0);
            CHECK(arcxe_pipe_set_index(&c, 3, &id) == ARCXE_KIO_BAD_ARGUMENT && c.index == 2);
        }
        /* a fourth (a fourth monitor's, 0.30.0): the fourth entry, framebuffer 3 and pipe 3 */
        {
            const uint64_t fourth = os->pipe_fb_object + 0x3000;
            struct arcxe_pipe_client c;
            uint64_t id = 9;

            arcxe_agdc_extra(&b, 3, fourth, 3840, 2160);
            CHECK(arcxe_agdc_valid(&b) && arcxe_agdc_fbs(&b) == 4);
            memset(out, 0xa5, sizeof(out));
            size = ARCXE_AGDC_FBS_BYTES;
            CHECK(arcxe_agdc_attribute(&b, 0x980, NULL, 0, out, &size) == ARCXE_KIO_OK);
            CHECK(arcxe_rd64(out, 0) == 30 && arcxe_rd64(out, 0x18) == 30 && arcxe_rd32(out, 0x20) == 4 && arcxe_rd32(out, 0x30) == 4);
            CHECK(arcxe_rd64(out, 0x4c) == third && arcxe_rd64(out, 0x54) == fourth && pipe_all(out, 0x5c, 0xdc, 0));
            memset(in, 0, sizeof(in));
            arcxe_wr32(in, 0, 3);
            size = ARCXE_AGDC_ENDPOINT_BYTES;
            CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_OK);
            CHECK(arcxe_rd32(out, 0x44) == 3840 && arcxe_rd32(out, 0x54) == 2160);
            arcxe_wr32(in, 0, 4);
            CHECK(arcxe_agdc_attribute(&b, 0x921, in, ARCXE_AGDC_ENDPOINT_BYTES, out, &size) == ARCXE_KIO_UNSUPPORTED);
            arcxe_pipe_client_init(&c, 7);
            c.pipes = arcxe_agdc_fbs(&b);
            CHECK(arcxe_pipe_set_index(&c, 3, &id) == ARCXE_KIO_OK && c.index == 3 && id == 0);
            CHECK(arcxe_pipe_set_index(&c, 4, &id) == ARCXE_KIO_BAD_ARGUMENT && c.index == 3);
        }
    }
    mock_destroy(os);
}

#define PS(n) ((u64)(n) * 1000000u)

static void test_pipe_switch(void)
{
    struct xe_os *os = mock_create();
    const struct arcxe_metal_ops *ops = &mock_agdc_ops;
    struct arcxe_metal m;
    struct arcxe_agdc a;

    memset(&m, 0, sizeof(m));
    pipe_agdc_setup(os, &a);

    /* nothing brought up: no object, whatever is asked */
    CHECK(arcxe_metal_request(&m, ops, os, 30, PS(1)) == ARCXE_METAL_NOT_ALLOWED && !os->agdc_svc.present && !m.published);
    /* the boot's own run allows nothing, pipe=1 or not; a run by hand without pipe=1 neither; nor one that does not serve */
    arcxe_metal_bringup_done(&m, 0, 1, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 30, PS(1)) == ARCXE_METAL_BOOT_RUN && !os->agdc_svc.present);
    arcxe_metal_bringup_done(&m, 1, 0, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 30, PS(1)) == ARCXE_METAL_NOT_ALLOWED && !os->agdc_svc.present);
    arcxe_metal_bringup_done(&m, 1, 1, 0);
    CHECK(arcxe_metal_request(&m, ops, os, 30, PS(1)) == ARCXE_METAL_NOT_SERVING && !os->agdc_svc.present);
    CHECK(a.asked_vendor == 0 && a.asked_fbs == 0 && os->agdc_publishes == 0);

    /* by hand, pipe=1, serving: made on request, for the time asked. The base class has asked its two questions */
    arcxe_metal_bringup_done(&m, 1, 1, 1);
    CHECK(!os->agdc_svc.present);
    CHECK(arcxe_metal_request(&m, ops, os, 30, PS(10)) == ARCXE_METAL_OK && m.published && os->agdc_svc.present);
    CHECK(!strcmp(os->agdc_svc.super_name, "AppleGraphicsDeviceControl") && !strcmp(os->agdc_svc.parent_class, "ArcXe"));
    CHECK(a.asked_vendor == 1 && a.asked_fbs == 1 && a.asked_endpoint == 0 && a.asked_planes == 0 && a.bad_sizes == 0);
    CHECK(os->agdc_svc.table_index == 0 && os->agdc_timer_armed && os->agdc_timer_when == PS(40));
    CHECK(arcxe_metal_seconds_left(&m, PS(10)) == 30);
    /* asked again: kept, not made twice */
    CHECK(arcxe_metal_request(&m, ops, os, 5, PS(20)) == ARCXE_METAL_OK && os->agdc_publishes == 1 && os->agdc_double_publishes == 0);
    CHECK(os->agdc_timer_when == PS(25) && a.asked_vendor == 1);
    /* the timer takes it away */
    CHECK(!mock_agdc_timer_run(os, &m, PS(24)) && os->agdc_svc.present);
    CHECK(mock_agdc_timer_run(os, &m, PS(25)) && !os->agdc_svc.present && !m.published && m.expiries == 1);
    /* 0 takes it away at once */
    CHECK(arcxe_metal_request(&m, ops, os, 60, PS(30)) == ARCXE_METAL_OK && os->agdc_svc.present && os->agdc_publishes == 2);
    CHECK(arcxe_metal_request(&m, ops, os, 0, PS(31)) == ARCXE_METAL_OK && !os->agdc_svc.present && os->agdc_withdrawals == 2);
    CHECK(os->agdc_bad_withdrawals == 0);
    /* a bring-up takes it away and the permission with it */
    CHECK(arcxe_metal_request(&m, ops, os, 60, PS(40)) == ARCXE_METAL_OK && os->agdc_svc.present);
    arcxe_metal_reset(&m, ops, os);
    CHECK(!os->agdc_svc.present && !m.published && os->agdc_withdrawals == 3);
    CHECK(arcxe_metal_request(&m, ops, os, 60, PS(41)) == ARCXE_METAL_NOT_ALLOWED && !os->agdc_svc.present);
    /* longer than an hour is not given */
    arcxe_metal_bringup_done(&m, 1, 1, 1);
    CHECK(arcxe_metal_request(&m, ops, os, ARCXE_METAL_MAX_SECONDS + 1, PS(50)) == ARCXE_METAL_TOO_LONG && !os->agdc_svc.present);

    /* an object that cannot answer the base class's two questions is not started: no mode, no framebuffer */
    {
        struct arcxe_agdc bad = a;
        const int before = os->agdc_publishes;

        bad.vendor = 0;
        os->agdc = &bad;
        CHECK(!arcxe_agdc_valid(&bad));
        /* (the driver does not even try: arcxe_agdc_valid; the model's base class would take the answers) */
        os->agdc = NULL;
        CHECK(arcxe_metal_request(&m, ops, os, 10, PS(60)) == ARCXE_METAL_FAILED && !os->agdc_svc.present && m.failed == 1);
        CHECK(os->agdc_publishes == before);
        os->agdc = &a;
    }
    /* the registry does not take it */
    os->agdc_no_registry = true;
    CHECK(arcxe_metal_request(&m, ops, os, 10, PS(61)) == ARCXE_METAL_FAILED && !os->agdc_svc.present && !m.published);
    os->agdc_no_registry = false;
    /* the base class's table is full of other drivers' objects: started all the same, without a place in it */
    os->agdc_table_others = 16;
    CHECK(arcxe_metal_request(&m, ops, os, 10, PS(62)) == ARCXE_METAL_OK && os->agdc_svc.present && os->agdc_svc.table_index == -1);
    arcxe_metal_reset(&m, ops, os);
    os->agdc_table_others = 3;
    arcxe_metal_bringup_done(&m, 1, 1, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 10, PS(63)) == ARCXE_METAL_OK && os->agdc_svc.table_index == 3);
    arcxe_metal_reset(&m, ops, os);
    CHECK(os->agdc_bad_withdrawals == 0 && os->agdc_double_publishes == 0);
    mock_destroy(os);
}

static void test_pipe_presentment(void)
{
    struct xe_os *os = mock_create();
    struct arcxe_metal m;
    struct arcxe_agdc a;

    memset(&m, 0, sizeof(m));
    pipe_agdc_setup(os, &a);
    arcxe_metal_bringup_done(&m, 1, 1, 1);

    /* as the machine is today: no object of the class for a GPU, no pipe */
    CHECK(mock_presentment(os, os->pipe_fb_id, false, true, false) == MOCK_PRESENTMENT_NO_AGDC);
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_NO_AGDC);

    /* the object alone. WindowServer (entitled, not root) asks through the class's user client and is not let in:
     * to it this is a machine without a pipe. The door gets further and finds no accelerator */
    CHECK(arcxe_metal_request(&m, &mock_agdc_ops, os, 60, PS(1)) == ARCXE_METAL_OK);
    CHECK(mock_presentment(os, os->pipe_fb_id, false, true, false) == MOCK_PRESENTMENT_AGDC_CLOSED);
    CHECK(mock_presentment(os, os->pipe_fb_id, false, false, true) == MOCK_PRESENTMENT_AGDC_CLOSED);
    CHECK(os->agdc_client_refusals == 2);
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_NO_ACCEL);
    /* the accelerator there, the pipe not allowed: no type 4 */
    os->pipe_accel_present = true;
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_NO_CLIENT);
    /* allowed: root's test program has a pipe; a process that is not root's has none, door or not */
    os->pipe_accel_allows = true;
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_PIPE);
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, false) == MOCK_PRESENTMENT_NO_CLIENT);
    CHECK(mock_presentment(os, os->pipe_fb_id, false, true, false) == MOCK_PRESENTMENT_AGDC_CLOSED);
    /* another framebuffer (the processor's own GPU's) has none */
    CHECK(mock_presentment(os, os->pipe_fb_id + 1, true, false, true) == MOCK_PRESENTMENT_NO_FB);
    CHECK(mock_presentment(os, 0, true, false, true) == MOCK_PRESENTMENT_NO_FB);
    /* the object says it is no GPU: no pipe */
    {
        struct arcxe_agdc other = a;

        other.asked_vendor = 0;
        os->agdc = &other;
        CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_PIPE && other.asked_vendor == 1);
        os->agdc = &a;
    }

    /* the object lets the task in, as it does the boot session's process (arcxe_boot.h). Then the class's user
     * client gives the same answers the door gives, with registry IDs; a task without the entitlement stays out */
    os->agdc_lets_tasks_in = true;
    CHECK(mock_presentment(os, os->pipe_fb_id, false, true, true) == MOCK_PRESENTMENT_PIPE);
    CHECK(mock_presentment(os, os->pipe_fb_id, false, false, true) == MOCK_PRESENTMENT_AGDC_CLOSED);
    {
        uint8_t fbs[ARCXE_AGDC_FBS_BYTES];
        size_t size = sizeof(fbs);

        CHECK(mock_agdc_user_attribute(os, true, 0x980, NULL, 0, fbs, &size) == ARCXE_KIO_OK);
        CHECK(arcxe_rd64(fbs, 0x3c) == os->pipe_fb_id && arcxe_rd64(fbs, 0x34) == os->pipe_pci_id);
        size = sizeof(fbs) - 1;
        CHECK(mock_agdc_user_attribute(os, true, 0x980, NULL, 0, fbs, &size) == ARCXE_KIO_BAD_ARGUMENT);
    }
    os->agdc_lets_tasks_in = false;

    /* the object goes */
    arcxe_metal_reset(&m, &mock_agdc_ops, os);
    CHECK(mock_presentment(os, os->pipe_fb_id, true, false, true) == MOCK_PRESENTMENT_NO_AGDC);

    /* who may open a pipe client */
    CHECK(arcxe_pipe_may_open(1, 1, 4, 0) == ARCXE_KIO_OK && arcxe_pipe_may_open(1, 1, 4, ARCXE_PIPE_MAX_CLIENTS - 1) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_may_open(1, 1, 4, ARCXE_PIPE_MAX_CLIENTS) == ARCXE_KIO_BUSY);
    CHECK(arcxe_pipe_may_open(0, 1, 4, 0) == ARCXE_KIO_UNSUPPORTED && arcxe_pipe_may_open(1, 0, 4, 0) == ARCXE_KIO_NOT_PRIVILEGED);
    CHECK(arcxe_pipe_may_open(0, 0, 4, 0) == ARCXE_KIO_UNSUPPORTED);
    CHECK(arcxe_pipe_may_open(1, 1, 0, 0) == ARCXE_KIO_UNSUPPORTED && arcxe_pipe_may_open(1, 1, 5, 0) == ARCXE_KIO_UNSUPPORTED &&
          arcxe_pipe_may_open(1, 1, 0x41584531, 0) == ARCXE_KIO_UNSUPPORTED);
    mock_destroy(os);
}

/* a picture every pixel of which says where it is and whose it is */
static void pipe_fill(struct mock_surface *s, uint32_t seed)
{
    uint32_t x, y;

    for (y = 0; y < s->height; y++)
        for (x = 0; x < s->width; x++) {
            const uint32_t v = seed ^ (y << 16) ^ x ^ 0xff000000u;

            memcpy(s->mem + (size_t)y * s->bytes_per_row + (size_t)x * 4, &v, 4);
        }
    /* the bytes of a row beyond its pixels are not the picture's */
    for (y = 0; y < s->height; y++)
        memset(s->mem + (size_t)y * s->bytes_per_row + (size_t)s->width * 4, 0x5a, s->bytes_per_row - s->width * 4);
}

static uint32_t pipe_px(const struct mock_surface *s, uint32_t x, uint32_t y)
{
    uint32_t v;

    memcpy(&v, s->mem + (size_t)y * s->bytes_per_row + (size_t)x * 4, 4);
    return v;
}

/* how many pixels of d inside the rectangle (x, y, w, h) are s's pixels at (sx, sy) on, and how many outside it changed from `was` */
static bool pipe_copied(const struct mock_surface *s, const struct mock_surface *d, uint32_t seed, int sx, int sy, int x, int y,
                        int w, int h, uint32_t was)
{
    uint32_t px, py;

    for (py = 0; py < d->height; py++)
        for (px = 0; px < d->width; px++) {
            const bool in = (int)px >= x && (int)px < x + w && (int)py >= y && (int)py < y + h;
            const uint32_t want = in ? (seed ^ ((uint32_t)(sy + ((int)py - y)) << 16) ^ (uint32_t)(sx + ((int)px - x)) ^ 0xff000000u) : was;

            if (pipe_px(d, px, py) != want)
                return false;
        }
    for (py = 0; py < d->height; py++)
        for (px = d->width * 4; px < d->bytes_per_row; px++)
            if (d->mem[(size_t)py * d->bytes_per_row + px] != 0x5a)
                return false;                               /* the padding of the destination's rows was written */
    (void)s;
    return true;
}

static void pipe_image(const struct mock_surface *s, struct arcxe_pipe_image *im)
{
    memset(im, 0, sizeof(*im));
    im->base = s->mem;
    im->bytes = s->bytes;
    im->width = s->width;
    im->height = s->height;
    im->bytes_per_row = s->bytes_per_row;
    im->format = s->format;
    im->id = s->id;
}

static void pipe_clear(struct mock_surface *s, uint32_t v)
{
    uint32_t x, y;

    for (y = 0; y < s->height; y++) {
        for (x = 0; x < s->width; x++)
            memcpy(s->mem + (size_t)y * s->bytes_per_row + (size_t)x * 4, &v, 4);
        memset(s->mem + (size_t)y * s->bytes_per_row + (size_t)s->width * 4, 0x5a, s->bytes_per_row - s->width * 4);
    }
}

static void test_pipe_copy(void)
{
    struct xe_os *os = mock_create();
    const uint32_t a = mock_surface_create(os, PIPE_TASK_A, 64, 48, 64 * 4 + 32, PIPE_BGRA);
    const uint32_t b = mock_surface_create(os, PIPE_TASK_A, 64, 48, 64 * 4, PIPE_BGRA);
    const uint32_t big = mock_surface_create(os, PIPE_TASK_A, 100, 80, 100 * 4 + 12, PIPE_BGRA);
    struct mock_surface *sa = mock_surface(os, a), *sb = mock_surface(os, b), *sg = mock_surface(os, big);
    struct arcxe_pipe_image ia, ib, ig, bad;
    struct arcxe_pipe_rect full = { 0, 0, 64, 48 }, r1, r2, dirty;
    uint64_t pixels = 99;

    CHECK(a && b && big && sa && sb && sg);
    pipe_fill(sa, 0x00aa0000);
    pipe_clear(sb, 0x11111111);
    pipe_clear(sg, 0x22222222);
    pipe_image(sa, &ia);
    pipe_image(sb, &ib);
    pipe_image(sg, &ig);

    /* the whole of one into the whole of another, rows of different lengths */
    CHECK(arcxe_pipe_copy(&ia, &ib, &full, &full, NULL, &pixels) == 0 && pixels == 64 * 48);
    CHECK(pipe_copied(sa, sb, 0x00aa0000, 0, 0, 0, 0, 64, 48, 0x11111111));
    /* a part of one to a place in a larger one; nothing outside the place is touched */
    r1 = (struct arcxe_pipe_rect){ 10, 5, 30, 20 };
    r2 = (struct arcxe_pipe_rect){ 60, 50, 30, 20 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 0 && pixels == 600);
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 10, 5, 60, 50, 30, 20, 0x22222222));
    /* to the last pixel of both */
    pipe_clear(sg, 0x22222222);
    r1 = (struct arcxe_pipe_rect){ 63, 47, 1, 1 };
    r2 = (struct arcxe_pipe_rect){ 99, 79, 1, 1 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 0 && pixels == 1);
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 63, 47, 99, 79, 1, 1, 0x22222222));

    /* the dirty rectangle narrows what is written, in the destination's coordinates */
    pipe_clear(sb, 0x11111111);
    dirty = (struct arcxe_pipe_rect){ 8, 4, 16, 10 };
    CHECK(arcxe_pipe_copy(&ia, &ib, &full, &full, &dirty, &pixels) == 0 && pixels == 160);
    CHECK(pipe_copied(sa, sb, 0x00aa0000, 8, 4, 8, 4, 16, 10, 0x11111111));
    /* ... one that reaches outside the destination rectangle is cut to it */
    pipe_clear(sg, 0x22222222);
    r1 = (struct arcxe_pipe_rect){ 0, 0, 20, 20 };
    r2 = (struct arcxe_pipe_rect){ 40, 30, 20, 20 };
    dirty = (struct arcxe_pipe_rect){ 50, 20, 100, 20 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 100);
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 10, 0, 50, 30, 10, 10, 0x22222222));
    /* ... one that misses it, or is empty, writes nothing and is no error */
    pipe_clear(sg, 0x22222222);
    dirty = (struct arcxe_pipe_rect){ 0, 0, 10, 10 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 0);
    dirty = (struct arcxe_pipe_rect){ 45, 35, 0, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 0);
    dirty = (struct arcxe_pipe_rect){ -100, -100, 50, 50 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 0);
    CHECK(pipe_copied(sa, sg, 0, 0, 0, 0, 0, 0, 0, 0x22222222));
    /* ... one with a negative corner that still overlaps */
    dirty = (struct arcxe_pipe_rect){ -5, -5, 50, 40 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 25);
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 0, 0, 40, 30, 5, 5, 0x22222222));

    /* what is refused, and that nothing is written then */
    pipe_clear(sg, 0x22222222);
    pixels = 99;
    r1 = (struct arcxe_pipe_rect){ 0, 0, 20, 20 };
    r2 = (struct arcxe_pipe_rect){ 0, 0, 40, 40 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 3 && pixels == 0);     /* scaling */
    r2 = (struct arcxe_pipe_rect){ 0, 0, 20, 21 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 3);
    r1 = (struct arcxe_pipe_rect){ 60, 0, 5, 5 };                                       /* one pixel over the source's right edge */
    r2 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 0, 44, 5, 5 };                                       /* ... its bottom */
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    r2 = (struct arcxe_pipe_rect){ 96, 0, 5, 5 };                                       /* the destination's */
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r2 = (struct arcxe_pipe_rect){ 0, 76, 5, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r2 = (struct arcxe_pipe_rect){ -1, 0, 5, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 0, -1, 5, 5 };
    r2 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 0, 0, 0, 5 };
    r2 = (struct arcxe_pipe_rect){ 0, 0, 0, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);                     /* empty */
    r1 = (struct arcxe_pipe_rect){ 0, 0, -5, 5 };
    r2 = r1;
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    /* numbers chosen to wrap */
    r1 = (struct arcxe_pipe_rect){ 0x7fffffffffffffffll, 0, 5, 5 };
    r2 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 1, 0, 0x7fffffffffffffffll, 5 };
    r2 = r1;
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, &pixels) == 2);
    r1 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    r2 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    dirty = (struct arcxe_pipe_rect){ 0x7ffffffffffffff0ll, 0, 0x7ffffffffffffff0ll, 5 };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 0);
    CHECK(pipe_copied(sa, sg, 0, 0, 0, 0, 0, 0, 0, 0x22222222));
    /* a dirty rectangle that begins inside and whose length is beyond counting: everything from there on (its
     * far edge may not wrap to the other side of 0) */
    pipe_clear(sg, 0x22222222);
    r1 = (struct arcxe_pipe_rect){ 0, 0, 20, 20 };
    r2 = (struct arcxe_pipe_rect){ 40, 30, 20, 20 };
    dirty = (struct arcxe_pipe_rect){ 50, 35, 0x7fffffffffffffffll, 0x7fffffffffffffffll };
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, &dirty, &pixels) == 0 && pixels == 150);
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 10, 5, 50, 35, 10, 15, 0x22222222));
    CHECK(arcxe_pipe_far(5, 7) == 12 && arcxe_pipe_far(-5, 3) == -2 && arcxe_pipe_far(1, 0x7fffffffffffffffll) == 0x7fffffffffffffffll &&
          arcxe_pipe_far(-2, (-0x7fffffffffffffffll - 1)) == (-0x7fffffffffffffffll - 1));
    pipe_clear(sg, 0x22222222);
    /* images that are none */
    r1 = r2 = (struct arcxe_pipe_rect){ 0, 0, 5, 5 };
    bad = ia; bad.format = 0x6c313072;                                                   /* 'l10r': ten bits, not this pipe's */
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1 && arcxe_pipe_copy(&ig, &bad, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.base = NULL;
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.bytes_per_row = 64 * 4 - 1;                                            /* rows shorter than the width */
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.bytes -= 33;                                                           /* less memory than its rows: one byte short */
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.bytes -= 32;                                                           /* (the last row needs no padding) */
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 0);
    bad = ia; bad.width = 0;
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.height = 0;
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.width = 16385; bad.bytes_per_row = 16385 * 4; bad.bytes = ~0ull;
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    bad = ia; bad.width = 0x40000001; bad.height = 2;                                    /* width * 4 wraps in 32 bits */
    CHECK(arcxe_pipe_copy(&bad, &ig, &r1, &r2, NULL, &pixels) == 1);
    /* one surface onto itself */
    CHECK(arcxe_pipe_copy(&ia, &ia, &r1, &r2, NULL, &pixels) == 4);
    pipe_clear(sg, 0x22222222);
    CHECK(arcxe_pipe_copy(&ia, &ig, &r1, &r2, NULL, NULL) == 0);                         /* (no count asked for) */
    CHECK(pipe_copied(sa, sg, 0x00aa0000, 0, 0, 0, 0, 5, 5, 0x22222222));

    mock_surface_free(os, a);
    mock_surface_free(os, b);
    mock_surface_free(os, big);
    CHECK(os->surface_frees == 3);
    mock_destroy(os);
}

/* the block of selector 8, as user space fills it */
static void pipe_block(uint8_t *blk, uint32_t id, uint64_t set, uint32_t kind, uint32_t surface, const float *src, const float *dst,
                       const float *dirty, uint64_t token)
{
    static const float none[4] = { 0, 0, 0, 0 };

    memset(blk, 0, ARCXE_PIPE_BLOCK_BYTES);
    arcxe_wr64(blk, 0x00, set);
    arcxe_wr64(blk, 0x08, 0x123456789ull);
    arcxe_wr32(blk, 0x10, id);
    arcxe_wr32(blk, 0x18, kind);
    arcxe_wr32(blk, 0x18 + 8, surface);
    memcpy(blk + 0x18 + 0x10, src ? src : none, 16);
    memcpy(blk + 0x18 + 0x20, dst ? dst : none, 16);
    memcpy(blk + 0x18 + 0x30, dirty ? dirty : none, 16);
    arcxe_wr64(blk, 0x100, token);
}

/* one whole transaction of a client: begin, end, the work. Returns the ID. */
static uint32_t pipe_txn(struct xe_os *os, struct arcxe_pipe_client *c, uint32_t surface, uint64_t token, u64 now)
{
    uint8_t blk[ARCXE_PIPE_BLOCK_BYTES];
    uint32_t again;
    uint64_t id = 0;

    if (arcxe_pipe_begin(c, &id) != ARCXE_KIO_OK)
        return 0;
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_TIME, ARCXE_PIPE_PLANE_IOSURFACE, surface, NULL, NULL, NULL, token);
    if (arcxe_pipe_end(c, blk, sizeof(blk), now) != ARCXE_KIO_OK)
        return 0;
    arcxe_pipe_work(c, &mock_pipe_ops, os, NULL, now, now * 7, &again);
    return (uint32_t)id;
}

static void test_pipe_transactions(void)
{
    struct xe_os *os = mock_create();
    const uint64_t owner = PIPE_OWNER(PIPE_TASK_A);
    const uint32_t src = mock_surface_create(os, PIPE_TASK_A, 96, 64, 96 * 4 + 64, PIPE_BGRA);
    const uint32_t dst = mock_surface_create(os, PIPE_TASK_A, 96, 64, 96 * 4, PIPE_BGRA);
    struct mock_surface *ss = mock_surface(os, src), *sd = mock_surface(os, dst);
    struct arcxe_pipe_client c;
    uint8_t blk[ARCXE_PIPE_BLOCK_BYTES], note[ARCXE_PIPE_NOTIFY_BYTES], wait[ARCXE_PIPE_WAIT_BYTES];
    char caps[256];
    uint64_t id = 77;
    uint32_t again, wid, wms;
    size_t len;
    int kind = 9, i;

    pipe_fill(ss, 0x00c10000);
    pipe_clear(sd, 0x33333333);
    arcxe_pipe_client_init(&c, owner);

    /* before the pipe's index is set nothing begins */
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_NOT_READY);
    /* selector 0: one pipe, number 0; the ID that comes back is 0 */
    CHECK(arcxe_pipe_set_index(&c, 1, &id) == ARCXE_KIO_BAD_ARGUMENT && !c.index_set);
    /* ... or two, where there is a second framebuffer: the pipe is the framebuffer's place in the AGDC object's list */
    c.pipes = 2;
    CHECK(arcxe_pipe_set_index(&c, 2, &id) == ARCXE_KIO_BAD_ARGUMENT && !c.index_set);
    CHECK(arcxe_pipe_set_index(&c, 1, &id) == ARCXE_KIO_OK && id == 0 && c.index_set && c.index == 1);
    c.pipes = 1;
    c.index_set = 0;
    CHECK(arcxe_pipe_set_index(&c, 0, &id) == ARCXE_KIO_OK && id == 0 && c.index_set && c.index == 0);
    /* selector 2: the two keys, as text that ends in a zero */
    CHECK(arcxe_pipe_caps(&c, caps, sizeof(caps), &len) == ARCXE_KIO_OK && len == strlen(caps) + 1);
    CHECK(strstr(caps, "<key>DisplayPipeSupported</key><true/>") && strstr(caps, "<key>TransactionsSupported</key><true/>"));
    CHECK(!strncmp(caps, "<dict>", 6) && !strcmp(caps + len - 8, "</dict>"));
    CHECK(arcxe_pipe_caps(&c, caps, len - 1, &len) == ARCXE_KIO_NO_MEMORY && len == 0);
    CHECK(arcxe_pipe_caps(&c, NULL, 256, &len) == ARCXE_KIO_NO_MEMORY);
    /* selector 3: the port is for transactions (the word at +0x10 is not 0); one for the blank is not taken */
    memset(note, 0xee, sizeof(note));                                           /* (user space sets one word of it) */
    arcxe_wr32(note, 0x10, 0);
    CHECK(arcxe_pipe_notify(&c, note, sizeof(note), &kind) == ARCXE_KIO_UNSUPPORTED && kind == 0 && !c.notify_set);
    CHECK(arcxe_pipe_notify(&c, note, sizeof(note) - 1, &kind) == ARCXE_KIO_BAD_ARGUMENT);
    CHECK(arcxe_pipe_notify(&c, NULL, sizeof(note), &kind) == ARCXE_KIO_BAD_ARGUMENT);
    arcxe_wr32(note, 0x10, 1);
    CHECK(arcxe_pipe_notify(&c, note, sizeof(note), &kind) == ARCXE_KIO_OK && kind == 1 && c.notify_set);
    CHECK(arcxe_pipe_set_destination(&c, dst) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_set_destination(&c, 0x100000000ull) == ARCXE_KIO_BAD_ARGUMENT && c.destination == dst);

    /* an end without a begin is no transaction, whatever ID its block names (0 is what an untouched block holds) */
    pipe_block(blk, 0, ARCXE_PIPE_SET_PLANE0, ARCXE_PIPE_PLANE_IOSURFACE, src, NULL, NULL, NULL, 0xbad0);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 900) == ARCXE_KIO_BAD_ARGUMENT && c.queued == 0 && c.s.ended == 0);
    /* a plain frame: begin, end, and from the pipe's work the copy and the message */
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == 1);
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_BUSY && id == 1);              /* a second begin before the end */
    pipe_block(blk, 1, ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_TIME, ARCXE_PIPE_PLANE_IOSURFACE, src, NULL, NULL, NULL, 0xb10c0001ull);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk) - 8, 1000) == ARCXE_KIO_BAD_ARGUMENT);
    CHECK(arcxe_pipe_end(&c, NULL, sizeof(blk), 1000) == ARCXE_KIO_BAD_ARGUMENT);
    arcxe_wr32(blk, 0x10, 2);                                                   /* another transaction's ID */
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 1000) == ARCXE_KIO_BAD_ARGUMENT && c.open.state == ARCXE_PIPE_TXN_OPEN);
    arcxe_wr32(blk, 0x10, 1);
    arcxe_wr32(wait, 0, 1); arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE); arcxe_wr32(wait, 8, 250);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_NOT_READY && wid == 1);    /* begun, not ended */
    arcxe_wr32(wait, 0, 2);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_BAD_ARGUMENT);              /* never handed out */
    arcxe_wr32(wait, 0, 0);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_BAD_ARGUMENT);
    arcxe_wr32(wait, 0, 1);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 1000) == ARCXE_KIO_OK && c.queued == 1);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 1000) == ARCXE_KIO_BAD_ARGUMENT);                /* ended twice */
    arcxe_wr32(blk, 0x10, 0);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 1000) == ARCXE_KIO_BAD_ARGUMENT && c.queued == 1);
    arcxe_wr32(blk, 0x10, 1);
    /* nothing is copied and no message is sent inside selector 8 */
    CHECK(os->pipe_message_count == 0 && os->surface_lookups == 0 && pipe_copied(ss, sd, 0, 0, 0, 0, 0, 0, 0, 0x33333333));
    /* ended and not done: not active yet. The caller may sleep for the time the client named, a second at most;
     * a client that polls is told at once; a query says "queued" */
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 250);
    arcxe_wr32(wait, 8, 60000);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 1000);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE | ARCXE_PIPE_WAIT_POLL);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 0);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_QUERY);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_QUEUED && wms == 0);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE); arcxe_wr32(wait, 8, 250);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 1500, 0xabc000, &again) == 1 && again == 0);
    CHECK(pipe_copied(ss, sd, 0x00c10000, 0, 0, 0, 0, 96, 64, 0x33333333));
    CHECK(os->surface_lookups == 2 && os->surface_releases == 2 && os->surface_bad_releases == 0);
    CHECK(ss->kernel_refs == 0 && sd->kernel_refs == 0);
    /* the message: eleven words, the token first, the ID in the high half of the second, type 1 */
    CHECK(os->pipe_message_count == 1 && os->pipe_messages[0].owner == owner);
    CHECK(os->pipe_messages[0].words[0] == 0xb10c0001ull && os->pipe_messages[0].words[1] == ((uint64_t)1 << 32));
    CHECK(os->pipe_messages[0].words[2] == 0xabc000 && os->pipe_messages[0].words[3] == 0xabc000);
    CHECK(os->pipe_messages[0].words[4] == 0 && os->pipe_messages[0].words[5] == 0 && os->pipe_messages[0].words[6] == 0 &&
          os->pipe_messages[0].words[7] == 0 && os->pipe_messages[0].words[9] == 0 && os->pipe_messages[0].words[10] == 0);
    CHECK(os->pipe_messages[0].words[8] == ARCXE_PIPE_DONE);
    /* done: it is the frame shown, "active"; "complete" it is only when a later one has taken its place */
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_OK && wid == 1 && wms == 0);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_COMPLETE);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 250);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_COMPLETE | ARCXE_PIPE_WAIT_POLL);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 0);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_QUERY);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_LIVE);
    arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE);
    CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait) + 1, &wid, &wms) == ARCXE_KIO_BAD_ARGUMENT);
    CHECK(c.s.begun == 1 && c.s.ended == 1 && c.s.completed == 1 && c.s.failed == 0 && c.s.messages == 1 && c.s.pixels == 96 * 64);
    CHECK(c.s.last_id == 1 && c.s.last_done_id == 1 && c.s.last_why == 0 && c.s.queued == 0);
    {   /* the one transaction is counted as copied, and nothing as failed for any reason; each reason has a word */
        unsigned w, others = 0;
        for (w = 1; w < ARCXE_PIPE_WHY_COUNT; w++) others += c.why_count[w];
        CHECK(c.why_count[ARCXE_PIPE_WHY_NONE] == 1 && others == 0);
        for (w = 0; w < ARCXE_PIPE_WHY_COUNT; w++) CHECK(arcxe_pipe_why_word(w)[0] && arcxe_pipe_why_word(w)[0] != '?');
        CHECK(arcxe_pipe_why_word(ARCXE_PIPE_WHY_COUNT)[0] == '?');
    }
    /* nothing to do: no work, no second message */
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 1600, 1, &again) == 0 && os->pipe_message_count == 1);

    /* rectangles: a part of the source to a place in the destination, and a dirty rectangle inside it */
    {
        const float fs[4] = { 16, 8, 40, 30 }, fd[4] = { 50, 20, 40, 30 }, fdirty[4] = { 60, 25, 10, 5 };

        pipe_clear(sd, 0x33333333);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == 2);
        pipe_block(blk, 2, ARCXE_PIPE_SET_PLANE0, ARCXE_PIPE_PLANE_IOSURFACE, src, fs, fd, NULL, 0xb10c0002ull);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 2000) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 2000, 2, &again) == 1);
        CHECK(pipe_copied(ss, sd, 0x00c10000, 16, 8, 50, 20, 40, 30, 0x33333333));
        CHECK(os->pipe_messages[1].words[8] == ARCXE_PIPE_DONE && os->pipe_messages[1].words[1] == ((uint64_t)2 << 32));
        /* the first frame is complete now, and a query calls it retired; the second is the live one */
        arcxe_wr32(wait, 0, 1); arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_COMPLETE);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_OK);
        arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_QUERY);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_RETIRED);
        arcxe_wr32(wait, 0, 2);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_LIVE);
        arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE);
        pipe_clear(sd, 0x33333333);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == 3);
        pipe_block(blk, 3, ARCXE_PIPE_SET_PLANE0, ARCXE_PIPE_PLANE_IOSURFACE, src, fs, fd, fdirty, 0xb10c0003ull);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 2100) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 2100, 3, &again) == 1);
        CHECK(pipe_copied(ss, sd, 0x00c10000, 26, 13, 60, 25, 10, 5, 0x33333333));
        CHECK(c.s.pixels == 96 * 64 + 1200 + 50);
    }

    /* what this pipe cannot do is told by the transaction's message: type 8, with why in the low half of word 1 */
    {
        static const struct { uint64_t set; uint32_t kind; int surface; float src[4], dst[4]; uint32_t plane1; uint32_t why; } cases[] = {
            { ARCXE_PIPE_SET_PLANE0 | (1ull << 4), 1, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_UNKNOWN_SET },  /* a pipe scaler */
            { ARCXE_PIPE_SET_PLANE0 | (1ull << 11), 1, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_UNKNOWN_SET }, /* rotation */
            { ARCXE_PIPE_SET_PLANE0 | (1ull << 16), 1, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_UNKNOWN_SET }, /* blanking */
            { ARCXE_PIPE_SET_PLANE0 | (1ull << 63), 1, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_UNKNOWN_SET },
            { ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_PLANE1, 1, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 1, ARCXE_PIPE_WHY_PLANE }, /* a second plane */
            { ARCXE_PIPE_SET_PLANE0, 2, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_PLANE },                       /* an older surface */
            { ARCXE_PIPE_SET_PLANE0, 3, 1, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_PLANE },
            { ARCXE_PIPE_SET_PLANE0, 1, 0, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_NO_SURFACE },                  /* surface 0 */
            { ARCXE_PIPE_SET_PLANE0, 1, 2, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, 0, ARCXE_PIPE_WHY_NO_SURFACE },                  /* no such surface */
            { ARCXE_PIPE_SET_PLANE0, 1, 1, { 0, 0, 48, 32 }, { 0, 0, 96, 64 }, 0, ARCXE_PIPE_WHY_SCALE },                   /* scaling */
            { ARCXE_PIPE_SET_PLANE0, 1, 1, { 90, 0, 10, 10 }, { 0, 0, 10, 10 }, 0, ARCXE_PIPE_WHY_RECT },                   /* over the edge */
            { ARCXE_PIPE_SET_PLANE0, 1, 1, { 0.5f, 0, 10, 10 }, { 0, 0, 10, 10 }, 0, ARCXE_PIPE_WHY_RECT },                 /* half a pixel */
            { ARCXE_PIPE_SET_PLANE0, 1, 1, { 0, 0, 10, 10 }, { 0, 0, 1e30f, 10 }, 0, ARCXE_PIPE_WHY_RECT },
            { ARCXE_PIPE_SET_PLANE0, 1, 1, { 0, 0, 10, 10 }, { 0, 0, 10, -3 }, 0, ARCXE_PIPE_WHY_RECT },
        };
        unsigned n;

        for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
            const int before = os->pipe_message_count;
            const uint32_t surface = cases[n].surface == 1 ? src : cases[n].surface == 2 ? 0x7777 : 0;
            const uint32_t failed = c.s.failed;
            const uint32_t thisWhy = c.why_count[cases[n].why], copied = c.why_count[ARCXE_PIPE_WHY_NONE];

            pipe_clear(sd, 0x33333333);
            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, cases[n].set, cases[n].kind, surface, cases[n].src, cases[n].dst, NULL, 0xfa110000ull + n);
            arcxe_wr32(blk, 0x18 + 0x40, cases[n].plane1);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 3000) == ARCXE_KIO_OK);
            CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 3000, 5, &again) == 1);
            CHECK(os->pipe_message_count == before + 1 && c.s.failed == failed + 1);
            /* counted under its own reason and under no other (0.15.1: the driver's report says why) */
            CHECK(cases[n].why > 0 && cases[n].why < ARCXE_PIPE_WHY_COUNT && c.why_count[cases[n].why] == thisWhy + 1 &&
                  c.why_count[ARCXE_PIPE_WHY_NONE] == copied && c.s.last_why == cases[n].why);
            CHECK(os->pipe_messages[before].words[0] == 0xfa110000ull + n && os->pipe_messages[before].words[8] == ARCXE_PIPE_FAILED);
            CHECK(os->pipe_messages[before].words[1] == (((uint64_t)id << 32) | cases[n].why));
            CHECK(pipe_copied(ss, sd, 0, 0, 0, 0, 0, 0, 0, 0x33333333));         /* nothing written */
            CHECK(ss->kernel_refs == 0 && sd->kernel_refs == 0);
        }
        /* a colour matrix (bit 6) is accepted and counted without failing the transaction */
        {
            const uint32_t copied = c.why_count[ARCXE_PIPE_WHY_NONE];
            const uint32_t cm_before = c.color_matrix_sets;

            pipe_clear(sd, 0x33333333);
            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_COLOR_MATRIX,
                       ARCXE_PIPE_PLANE_IOSURFACE, src, NULL, NULL, NULL, 0xc0100001ull);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 3100) == ARCXE_KIO_OK);
            CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 3100, 5, &again) == 1);
            CHECK(c.why_count[ARCXE_PIPE_WHY_NONE] == copied + 1 && c.color_matrix_sets == cm_before + 1);
        }
        /* a float that is not a number */
        {
            float nan[4] = { 0, 0, 10, 10 };
            uint32_t bits = 0x7fc00000;
            const int before = os->pipe_message_count;

            memcpy(&nan[1], &bits, 4);
            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, nan, NULL, NULL, 0xfa11ffffull);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 3000) == ARCXE_KIO_OK);
            CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 3000, 5, &again) == 1);
            CHECK((uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_RECT);
        }
    }

    /* an empty plane, or a transaction that sets no plane: nothing to copy, and it completes */
    {
        const int before = os->pipe_message_count;
        const uint32_t lookups = (uint32_t)os->surface_lookups;

        pipe_clear(sd, 0x33333333);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, ARCXE_PIPE_PLANE_EMPTY, 0, NULL, NULL, NULL, 0xe0ull);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 3100) == ARCXE_KIO_OK && arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 3100, 5, &again) == 1);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_TIME, ARCXE_PIPE_PLANE_IOSURFACE, src, NULL, NULL, NULL, 0xe1ull);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 3100) == ARCXE_KIO_OK && arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 3100, 5, &again) == 1);
        CHECK(os->pipe_message_count == before + 2 && os->pipe_messages[before].words[8] == ARCXE_PIPE_DONE &&
              os->pipe_messages[before + 1].words[8] == ARCXE_PIPE_DONE);
        CHECK((uint32_t)os->surface_lookups == lookups && pipe_copied(ss, sd, 0, 0, 0, 0, 0, 0, 0, 0x33333333));
    }
    /* a transaction without a token gets no message, and is copied all the same */
    {
        const int before = os->pipe_message_count;

        pipe_clear(sd, 0x33333333);
        CHECK(pipe_txn(os, &c, src, 0, 3200) != 0 && os->pipe_message_count == before);
        CHECK(pipe_copied(ss, sd, 0x00c10000, 0, 0, 0, 0, 96, 64, 0x33333333));
    }
    /* no destination named: every transaction fails, and says why */
    {
        const int before = os->pipe_message_count;

        CHECK(arcxe_pipe_set_destination(&c, 0) == ARCXE_KIO_OK);
        CHECK(pipe_txn(os, &c, src, 0xd0ull, 3300) != 0);
        CHECK(os->pipe_messages[before].words[8] == ARCXE_PIPE_FAILED && (uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_NO_DESTINATION);
        /* a destination that is not there; one that is another format; the source itself */
        CHECK(arcxe_pipe_set_destination(&c, 0x9999) == ARCXE_KIO_OK && pipe_txn(os, &c, src, 0xd1ull, 3300) != 0);
        CHECK((uint32_t)os->pipe_messages[before + 1].words[1] == ARCXE_PIPE_WHY_NO_DESTINATION && ss->kernel_refs == 0);
        sd->format = 0x52476841;                                                /* 'RGhA' */
        CHECK(arcxe_pipe_set_destination(&c, dst) == ARCXE_KIO_OK && pipe_txn(os, &c, src, 0xd2ull, 3300) != 0);
        CHECK((uint32_t)os->pipe_messages[before + 2].words[1] == ARCXE_PIPE_WHY_FORMAT);
        sd->format = PIPE_BGRA;
        CHECK(arcxe_pipe_set_destination(&c, src) == ARCXE_KIO_OK && pipe_txn(os, &c, src, 0xd3ull, 3300) != 0);
        CHECK((uint32_t)os->pipe_messages[before + 3].words[1] == ARCXE_PIPE_WHY_FORMAT);
        CHECK(arcxe_pipe_set_destination(&c, dst) == ARCXE_KIO_OK);
        CHECK(ss->kernel_refs == 0 && sd->kernel_refs == 0 && os->surface_bad_releases == 0);
    }
    /* a surface that is another size than the destination, whole to whole: scaling, refused */
    {
        const uint32_t small = mock_surface_create(os, PIPE_TASK_A, 32, 32, 128, PIPE_BGRA);
        const int before = os->pipe_message_count;

        CHECK(small && pipe_txn(os, &c, small, 0xd4ull, 3400) != 0);
        CHECK((uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_SCALE);
        mock_surface_free(os, small);
    }

    /* many: the queue holds eight; the ninth begin is "busy" until the pipe has worked; messages come in order */
    {
        const int before = os->pipe_message_count;
        const uint32_t first = c.next_id;

        os->pipe_message_count = 0;
        for (i = 0; i < 8; i++) {
            CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == first + (uint32_t)i);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, NULL, NULL, NULL, 0x9000 + (uint64_t)i);
            CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 4000 + (u64)i) == ARCXE_KIO_OK);
        }
        CHECK(c.queued == 8 && arcxe_pipe_begin(&c, &id) == ARCXE_KIO_BUSY);
        arcxe_wr32(wait, 0, first + 7); arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_ACTIVE); arcxe_wr32(wait, 8, 5);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_TIMEOUT && wms == 5);
        CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 4100, 9, &again) == 8 && c.queued == 0 && again == 0);
        CHECK(os->pipe_message_count == 8);
        for (i = 0; i < 8; i++)
            CHECK(os->pipe_messages[i].words[0] == 0x9000 + (uint64_t)i && os->pipe_messages[i].words[1] >> 32 == first + (uint32_t)i);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == first + 8);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, NULL, NULL, NULL, 0);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 4200) == ARCXE_KIO_OK && arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 4200, 9, &again) == 1);
        (void)before;
    }
    /* IDs never are 0, also when they wrap */
    c.next_id = 0xffffffffu;
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK && id == 0xffffffffu && c.next_id == 1);
    pipe_block(blk, 0xffffffffu, 0, 0, 0, NULL, NULL, NULL, 0);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 4300) == ARCXE_KIO_OK && arcxe_pipe_work(&c, &mock_pipe_ops, os, NULL, 4300, 9, &again) == 1);

    /* a client that never named a port: copies happen, no message is sent, none is lost */
    {
        struct arcxe_pipe_client quiet;
        const int before = os->pipe_message_count;

        arcxe_pipe_client_init(&quiet, owner);
        CHECK(arcxe_pipe_set_index(&quiet, 0, &id) == ARCXE_KIO_OK && arcxe_pipe_set_destination(&quiet, dst) == ARCXE_KIO_OK);
        pipe_clear(sd, 0x33333333);
        CHECK(pipe_txn(os, &quiet, src, 0x5151ull, 4400) == 1);
        CHECK(os->pipe_message_count == before && quiet.s.completed == 1 && quiet.s.messages == 0 && quiet.s.dropped == 0);
        CHECK(pipe_copied(ss, sd, 0x00c10000, 0, 0, 0, 0, 96, 64, 0x33333333));
    }
    CHECK(os->surface_bad_releases == 0 && os->pipe_messages_lost == 0);
    mock_surface_free(os, src);
    mock_surface_free(os, dst);
    mock_destroy(os);
}

static void test_pipe_marks(void)
{
    struct xe_os *os = mock_create();
    const uint64_t owner = PIPE_OWNER(PIPE_TASK_A), other = PIPE_OWNER(PIPE_TASK_B);
    const uint32_t src = mock_surface_create(os, PIPE_TASK_A, 40, 30, 160, PIPE_BGRA);
    const uint32_t src2 = mock_surface_create(os, PIPE_TASK_A, 40, 30, 160, PIPE_BGRA);
    const uint32_t dst = mock_surface_create(os, PIPE_TASK_A, 40, 30, 160, PIPE_BGRA);
    struct mock_surface *ss = mock_surface(os, src), *s2 = mock_surface(os, src2), *sd = mock_surface(os, dst);
    struct arcxe_pipe_marks marks;
    struct arcxe_pipe_client c;
    uint8_t blk[ARCXE_PIPE_BLOCK_BYTES], note[ARCXE_PIPE_NOTIFY_BYTES];
    uint64_t id;
    uint32_t again;
    int kind, i;

    memset(&marks, 0, sizeof(marks));
    memset(note, 0, sizeof(note));
    arcxe_wr32(note, 0x10, 1);
    arcxe_pipe_client_init(&c, owner);
    CHECK(arcxe_pipe_set_index(&c, 0, &id) == ARCXE_KIO_OK && arcxe_pipe_notify(&c, note, sizeof(note), &kind) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_set_destination(&c, dst) == ARCXE_KIO_OK);

    /* marks: counted for each owner; what is not there cannot be taken off */
    CHECK(!arcxe_pipe_marked(&marks, src) && !arcxe_pipe_marked(&marks, 0));
    CHECK(arcxe_pipe_mark(&marks, owner, src, 1) == 0 && arcxe_pipe_marked(&marks, src) && !arcxe_pipe_marked(&marks, src2));
    CHECK(arcxe_pipe_mark(&marks, owner, src, 1) == 0 && arcxe_pipe_mark(&marks, owner, src, -1) == 0 && arcxe_pipe_marked(&marks, src));
    CHECK(arcxe_pipe_mark(&marks, owner, src, -1) == 0 && !arcxe_pipe_marked(&marks, src));
    CHECK(arcxe_pipe_mark(&marks, owner, src, -1) == 2 && arcxe_pipe_mark(&marks, owner, 0, 1) == 22 &&
          arcxe_pipe_mark(&marks, 0, src, 1) == 22 && arcxe_pipe_mark(&marks, owner, src, 2) == 22 && arcxe_pipe_mark(&marks, owner, src, 0) == 22);
    CHECK(marks.marked == 2 && marks.unmarked == 2 && marks.refused == 5);
    /* another process's mark is its own: this one cannot take it off, and it counts for the surface */
    CHECK(arcxe_pipe_mark(&marks, other, src, 1) == 0 && arcxe_pipe_mark(&marks, owner, src, -1) == 2 && arcxe_pipe_marked(&marks, src));
    CHECK(arcxe_pipe_mark(&marks, owner, src2, 1) == 0);
    arcxe_pipe_marks_drop(&marks, other);
    CHECK(!arcxe_pipe_marked(&marks, src) && marks.dropped == 1);
    /* ... and takes nobody else's marks with it */
    CHECK(arcxe_pipe_marked(&marks, src2) && arcxe_pipe_mark(&marks, owner, src2, -1) == 0 && !arcxe_pipe_marked(&marks, src2));
    /* the table is finite: a mark that finds no room is refused (the pipe then does not wait for it) */
    for (i = 0; i < ARCXE_PIPE_MARKS; i++)
        CHECK(arcxe_pipe_mark(&marks, owner, 0x1000 + (uint32_t)i, 1) == 0);
    CHECK(arcxe_pipe_mark(&marks, owner, 0x5000, 1) == 28 && !arcxe_pipe_marked(&marks, 0x5000));
    CHECK(arcxe_pipe_mark(&marks, owner, 0x1000, 1) == 0);                      /* (one that is there counts up) */
    arcxe_pipe_marks_drop(&marks, owner);
    for (i = 0; i < ARCXE_PIPE_MARKS; i++)
        CHECK(!arcxe_pipe_marked(&marks, 0x1000 + (uint32_t)i));

    /* a transaction while the card is still writing its surface: it waits where it is, and so does the one behind */
    pipe_fill(ss, 0x00d10000);
    pipe_fill(s2, 0x00d20000);
    pipe_clear(sd, 0x44444444);
    CHECK(arcxe_pipe_mark(&marks, owner, src, 1) == 0);
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, NULL, NULL, NULL, 0xa1);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 10000) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src2, NULL, NULL, NULL, 0xa2);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 10100) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 10200, 1, &again) == 0 && again > 0 && c.queued == 2);
    CHECK(os->pipe_message_count == 0 && os->surface_lookups == 0 && pipe_copied(ss, sd, 0, 0, 0, 0, 0, 0, 0, 0x44444444));
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 10700, 1, &again) == 0 && again > 0 && c.s.waited_busy == 1);
    {
        uint8_t wait[ARCXE_PIPE_WAIT_BYTES];
        uint32_t wid, wms;

        arcxe_wr32(wait, 0, 1); arcxe_wr32(wait, 4, ARCXE_PIPE_WAIT_QUERY); arcxe_wr32(wait, 8, 0);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_WAITING);
        arcxe_wr32(wait, 0, 2);
        CHECK(arcxe_pipe_wait(&c, wait, sizeof(wait), &wid, &wms) == ARCXE_PIPE_STATE_QUEUED);
    }
    /* the driver has brought the frame back: both go, in order */
    CHECK(arcxe_pipe_mark(&marks, owner, src, -1) == 0);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 11000, 1, &again) == 2 && again == 0 && c.queued == 0);
    CHECK(os->pipe_message_count == 2 && os->pipe_messages[0].words[0] == 0xa1 && os->pipe_messages[1].words[0] == 0xa2);
    CHECK(os->pipe_messages[0].words[8] == ARCXE_PIPE_DONE && os->pipe_messages[1].words[8] == ARCXE_PIPE_DONE);
    CHECK(pipe_copied(s2, sd, 0x00d20000, 0, 0, 0, 0, 40, 30, 0x44444444) && c.s.gave_up_busy == 0);

    /* a mark that never goes (a driver that died with it, a job that never ends): the pipe waits its limit and
     * then shows what is there, rather than stand still */
    pipe_clear(sd, 0x44444444);
    CHECK(arcxe_pipe_mark(&marks, other, src, 1) == 0);
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, NULL, NULL, NULL, 0xa3);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 20000) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 20000 + ARCXE_PIPE_BUSY_LIMIT_US - 1, 1, &again) == 0 && again > 0);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 20000 + ARCXE_PIPE_BUSY_LIMIT_US, 1, &again) == 1 && again == 0);
    CHECK(c.s.gave_up_busy == 1 && os->pipe_messages[2].words[0] == 0xa3 && os->pipe_messages[2].words[8] == ARCXE_PIPE_DONE);
    CHECK(pipe_copied(ss, sd, 0x00d10000, 0, 0, 0, 0, 40, 30, 0x44444444));
    /* a transaction that fails anyway does not wait for a mark; nor does one whose plane is empty */
    {
        const float half[4] = { 0, 0, 20, 15 };

        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0 | (1ull << 5), 1, src, half, NULL, NULL, 0xa4);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 30000) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 30000, 1, &again) == 1 && os->pipe_messages[3].words[8] == ARCXE_PIPE_FAILED);
        CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, ARCXE_PIPE_PLANE_EMPTY, src, NULL, NULL, NULL, 0xa5);
        CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 30000) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 30000, 1, &again) == 1 && os->pipe_messages[4].words[8] == ARCXE_PIPE_DONE);
    }
    /* the process that held the mark dies: its marks go, and the next transaction does not wait */
    arcxe_pipe_marks_drop(&marks, other);
    CHECK(arcxe_pipe_begin(&c, &id) == ARCXE_KIO_OK);
    pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, src, NULL, NULL, NULL, 0xa6);
    CHECK(arcxe_pipe_end(&c, blk, sizeof(blk), 40000) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_work(&c, &mock_pipe_ops, os, &marks, 40000, 1, &again) == 1 && again == 0 && c.s.waited_busy == 2);
    CHECK(os->surface_bad_releases == 0);
    mock_surface_free(os, src);
    mock_surface_free(os, src2);
    mock_surface_free(os, dst);
    mock_destroy(os);
}

static void test_pipe_clients(void)
{
    struct xe_os *os = mock_create();
    const uint64_t oa = PIPE_OWNER(PIPE_TASK_A), ob = PIPE_OWNER(PIPE_TASK_B);
    const uint32_t sa = mock_surface_create(os, PIPE_TASK_A, 32, 24, 128, PIPE_BGRA), da = mock_surface_create(os, PIPE_TASK_A, 32, 24, 128, PIPE_BGRA);
    const uint32_t sb = mock_surface_create(os, PIPE_TASK_B, 32, 24, 128, PIPE_BGRA), db = mock_surface_create(os, PIPE_TASK_B, 32, 24, 128, PIPE_BGRA);
    struct arcxe_pipe_client a, b;
    uint8_t blk[ARCXE_PIPE_BLOCK_BYTES], note[ARCXE_PIPE_NOTIFY_BYTES];
    uint64_t id;
    uint32_t again;
    int kind, i, na = 0, nb = 0;

    memset(note, 0, sizeof(note));
    arcxe_wr32(note, 0x10, 1);
    arcxe_pipe_client_init(&a, oa);
    arcxe_pipe_client_init(&b, ob);
    CHECK(arcxe_pipe_set_index(&a, 0, &id) == ARCXE_KIO_OK && arcxe_pipe_notify(&a, note, sizeof(note), &kind) == ARCXE_KIO_OK &&
          arcxe_pipe_set_destination(&a, da) == ARCXE_KIO_OK);
    CHECK(arcxe_pipe_set_index(&b, 0, &id) == ARCXE_KIO_OK && arcxe_pipe_notify(&b, note, sizeof(note), &kind) == ARCXE_KIO_OK &&
          arcxe_pipe_set_destination(&b, db) == ARCXE_KIO_OK);
    pipe_fill(mock_surface(os, sa), 0x00a00000);
    pipe_fill(mock_surface(os, sb), 0x00b00000);
    pipe_clear(mock_surface(os, da), 0x55555555);
    pipe_clear(mock_surface(os, db), 0x66666666);

    /* two clients, their transactions interleaved: each has its own IDs, its own copies, its own messages */
    for (i = 0; i < 6; i++) {
        CHECK(pipe_txn(os, &a, sa, 0xaa00 + (uint64_t)i, 100 + (u64)i) == (uint32_t)i + 1);
        CHECK(pipe_txn(os, &b, sb, 0xbb00 + (uint64_t)i, 100 + (u64)i) == (uint32_t)i + 1);
    }
    CHECK(os->pipe_message_count == 12);
    for (i = 0; i < 12; i++) {
        if (os->pipe_messages[i].owner == oa)
            CHECK(os->pipe_messages[i].words[0] == 0xaa00 + (uint64_t)na++);
        else if (os->pipe_messages[i].owner == ob)
            CHECK(os->pipe_messages[i].words[0] == 0xbb00 + (uint64_t)nb++);
    }
    CHECK(na == 6 && nb == 6);
    CHECK(pipe_copied(NULL, mock_surface(os, da), 0x00a00000, 0, 0, 0, 0, 32, 24, 0x55555555));
    CHECK(pipe_copied(NULL, mock_surface(os, db), 0x00b00000, 0, 0, 0, 0, 32, 24, 0x66666666));

    /* a surface is its task's: a client cannot have another task's surface copied, by naming its ID */
    {
        const int before = os->pipe_message_count;

        pipe_clear(mock_surface(os, da), 0x55555555);
        CHECK(pipe_txn(os, &a, sb, 0xaa99, 200) != 0);
        CHECK(os->pipe_messages[before].words[8] == ARCXE_PIPE_FAILED && (uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_NO_SURFACE);
        CHECK(pipe_copied(NULL, mock_surface(os, da), 0, 0, 0, 0, 0, 0, 0, 0x55555555));
        /* ... nor copied onto */
        CHECK(arcxe_pipe_set_destination(&a, db) == ARCXE_KIO_OK && pipe_txn(os, &a, sa, 0xaa98, 200) != 0);
        CHECK((uint32_t)os->pipe_messages[before + 1].words[1] == ARCXE_PIPE_WHY_NO_DESTINATION);
        CHECK(pipe_copied(NULL, mock_surface(os, db), 0x00b00000, 0, 0, 0, 0, 32, 24, 0x66666666));
        CHECK(arcxe_pipe_set_destination(&a, da) == ARCXE_KIO_OK);
    }

    /* a surface freed before its transaction ends: the transaction fails, nothing is read from freed memory */
    {
        const uint32_t gone = mock_surface_create(os, PIPE_TASK_A, 32, 24, 128, PIPE_BGRA);
        const int before = os->pipe_message_count, frees = os->surface_frees;

        pipe_fill(mock_surface(os, gone), 0x00e00000);
        pipe_clear(mock_surface(os, da), 0x55555555);
        CHECK(arcxe_pipe_begin(&a, &id) == ARCXE_KIO_OK);
        pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, gone, NULL, NULL, NULL, 0x60e);
        CHECK(arcxe_pipe_end(&a, blk, sizeof(blk), 300) == ARCXE_KIO_OK);
        mock_surface_free(os, gone);                                            /* between selector 8 and the pipe's work */
        CHECK(os->surface_frees == frees + 1 && !mock_surface(os, gone));
        CHECK(arcxe_pipe_work(&a, &mock_pipe_ops, os, NULL, 300, 1, &again) == 1);
        CHECK(os->pipe_messages[before].words[0] == 0x60e && os->pipe_messages[before].words[8] == ARCXE_PIPE_FAILED &&
              (uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_NO_SURFACE);
        CHECK(pipe_copied(NULL, mock_surface(os, da), 0, 0, 0, 0, 0, 0, 0, 0x55555555));
        /* the pipe goes on */
        CHECK(pipe_txn(os, &a, sa, 0x60f, 301) != 0 && os->pipe_messages[before + 1].words[8] == ARCXE_PIPE_DONE);
    }
    /* a surface whose memory cannot be wired (its task's memory has gone), and one with protected content */
    {
        const int before = os->pipe_message_count;

        mock_surface(os, sa)->no_memory = true;
        CHECK(pipe_txn(os, &a, sa, 0x701, 400) != 0 && (uint32_t)os->pipe_messages[before].words[1] == ARCXE_PIPE_WHY_NO_SURFACE);
        mock_surface(os, sa)->no_memory = false;
        mock_surface(os, sa)->is_protected = true;
        CHECK(pipe_txn(os, &a, sa, 0x702, 400) != 0 && (uint32_t)os->pipe_messages[before + 1].words[1] == ARCXE_PIPE_WHY_NO_SURFACE);
        mock_surface(os, sa)->is_protected = false;
    }
    /* a surface the client lets go of while the kernel holds it for the copy: the memory stays until the release */
    {
        struct arcxe_pipe_image im;
        const uint32_t held = mock_surface_create(os, PIPE_TASK_A, 8, 8, 32, PIPE_BGRA);
        const int frees = os->surface_frees;

        CHECK(mock_pipe_ops.surface(os, oa, held, 0, &im) == 0 && im.width == 8);
        mock_surface_free(os, held);
        CHECK(os->surface_frees == frees && im.base[0] == 0);                    /* still memory, still the surface's */
        CHECK(mock_pipe_ops.surface(os, oa, held, 0, &im) != 0);                 /* its ID finds nothing any more */
        mock_pipe_ops.release(os, oa, &im);
        CHECK(os->surface_frees == frees + 1 && os->surface_bad_releases == 0);
    }

    /* a client killed in the middle: one transaction begun, three ended and waiting (their surface is marked) */
    {
        struct arcxe_pipe_marks marks;
        const int before = os->pipe_message_count;
        const uint32_t lookups = (uint32_t)os->surface_lookups;

        memset(&marks, 0, sizeof(marks));
        pipe_clear(mock_surface(os, db), 0x66666666);
        CHECK(arcxe_pipe_mark(&marks, ob, sb, 1) == 0);
        for (i = 0; i < 3; i++) {
            CHECK(arcxe_pipe_begin(&b, &id) == ARCXE_KIO_OK);
            pipe_block(blk, (uint32_t)id, ARCXE_PIPE_SET_PLANE0, 1, sb, NULL, NULL, NULL, 0xdead0 + (uint64_t)i);
            CHECK(arcxe_pipe_end(&b, blk, sizeof(blk), 500) == ARCXE_KIO_OK);
        }
        CHECK(arcxe_pipe_begin(&b, &id) == ARCXE_KIO_OK);
        CHECK(arcxe_pipe_work(&b, &mock_pipe_ops, os, &marks, 600, 1, &again) == 0 && b.queued == 3);
        /* the task dies: its port takes nothing, its client is closed, its marks go */
        os->pipe_dead_port = ob;
        arcxe_pipe_close(&b);
        arcxe_pipe_marks_drop(&marks, ob);
        CHECK(b.closed && b.queued == 0 && b.s.dropped == 4 && !arcxe_pipe_marked(&marks, sb));
        CHECK(arcxe_pipe_work(&b, &mock_pipe_ops, os, &marks, 700, 1, &again) == 0 && again == 0);
        CHECK(os->pipe_message_count == before && os->pipe_messages_lost == 0 && (uint32_t)os->surface_lookups == lookups);
        CHECK(pipe_copied(NULL, mock_surface(os, db), 0, 0, 0, 0, 0, 0, 0, 0x66666666));
        /* nothing is taken from a closed client */
        CHECK(arcxe_pipe_begin(&b, &id) == ARCXE_KIO_NOT_READY && arcxe_pipe_set_index(&b, 0, &id) == ARCXE_KIO_NOT_READY);
        CHECK(arcxe_pipe_end(&b, blk, sizeof(blk), 800) == ARCXE_KIO_NOT_READY && arcxe_pipe_set_destination(&b, db) == ARCXE_KIO_NOT_READY);
        CHECK(arcxe_pipe_notify(&b, note, sizeof(note), &kind) == ARCXE_KIO_NOT_READY);
        {
            uint8_t wait[ARCXE_PIPE_WAIT_BYTES] = { 1 };
            uint32_t wid, wms;
            char caps[256];
            size_t len;

            CHECK(arcxe_pipe_wait(&b, wait, sizeof(wait), &wid, &wms) == ARCXE_KIO_NOT_READY);
            CHECK(arcxe_pipe_caps(&b, caps, sizeof(caps), &len) == ARCXE_KIO_NOT_READY);
        }
        arcxe_pipe_close(&b);                                                   /* (closed twice: nothing more) */
        CHECK(b.s.dropped == 4);
        /* the other client never noticed */
        os->pipe_dead_port = 0;
        CHECK(pipe_txn(os, &a, sa, 0x1ce, 900) != 0 && os->pipe_messages[before].owner == oa && os->pipe_messages[before].words[8] == ARCXE_PIPE_DONE);
    }
    /* a port that takes no message (the task is going): the copy is done, the message counted as dropped */
    {
        const uint32_t dropped = a.s.dropped, completed = a.s.completed;

        os->pipe_dead_port = oa;
        CHECK(pipe_txn(os, &a, sa, 0x1cf, 1000) != 0 && a.s.dropped == dropped + 1 && a.s.completed == completed + 1);
        CHECK(os->pipe_messages_lost == 1);
        os->pipe_dead_port = 0;
    }
    CHECK(os->surface_bad_releases == 0);
    CHECK(mock_surface(os, sa)->kernel_refs == 0 && mock_surface(os, da)->kernel_refs == 0);
    mock_surface_free(os, sa);
    mock_surface_free(os, da);
    mock_surface_free(os, sb);
    mock_surface_free(os, db);
    mock_destroy(os);
}
