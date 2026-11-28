/* SPDX-License-Identifier: MIT */
/*
 * The part "pipe": the kext's display pipe (kexts/ArcXe/arcxe_pipe.h; docs/HOW-IT-WORKS.md section 9), with this
 * program in the part the system's presentation code has (IOPresentment and CoreDisplay inside WindowServer):
 *
 *   pipe.map       the questions by which user space decides that a framebuffer has a display pipe: the AGDC
 *                  object's four attributes (through the kext's door, because the object lets no task open it),
 *                  the accelerator's type-4 client, its index and its capabilities, closed and opened again
 *   pipe.frame     a frame the card drew through the Metal driver into an IOSurface, presented as a transaction:
 *                  the message that comes back, and the bytes where the pipe put them against what was drawn
 *   pipe.rects     parts of a surface, dirty rectangles, and everything the pipe says no to
 *   pipe.wait      selector 9
 *   pipe.busy      a transaction while the card is still drawing the surface
 *   pipe.many      many transactions, and what one costs
 *   pipe.two       two clients at once, in this process and in a second one
 *   pipe.kill      a second process killed in the middle of its transactions
 *   pipe.freed     a surface that is freed before its transaction ends
 *
 * Only on the card (there is no such pipe on a device of Apple's), as root, with the kext's pipe allowed, its AGDC
 * object made and its accelerator service published: tests/metal/run_pipe.sh does all that. Nothing is copied to
 * the screen: the pipe's destination is a surface of this program's own.
 */
#import "amt.h"

#import <IOKit/IOKitLib.h>
#import <IOKit/IOCFUnserialize.h>
#import <IOSurface/IOSurface.h>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* kexts/ArcXe/arcxe_pipe.h and arcxe_uapi.h, as far as a client needs them */
#define PIPE_TYPE           4u
#define SEL_INDEX           0u
#define SEL_CAPS            2u
#define SEL_NOTIFY          3u
#define SEL_BEGIN           4u
#define SEL_END             8u
#define SEL_WAIT            9u
#define SEL_DESTINATION     0x41580001u
#define SEL_STATE           0x41580002u
#define DOOR_AGDC           0x41580010u
#define DOOR_MARK           0x41580011u
#define DOOR_DIRECT         0x80000000u
#define ARCXE_CLIENT_TYPE   0x41584531u
#define BLOCK_BYTES         0x118u
#define WHY_NO_DESTINATION  1u
#define WHY_NO_SURFACE      2u
#define WHY_RECT            4u
#define WHY_SCALE           5u
#define WHY_PLANE           6u
#define WHY_UNKNOWN_SET     7u

struct pipe_state {     /* struct arcxe_pipe_state */
    uint32_t begun, ended, completed, failed, messages, waits, waited_busy, gave_up_busy, refused, dropped;
    uint32_t last_id, last_done_id, last_why, queued;
    uint64_t pixels;
};

struct door_head {
    uint32_t attribute, in_bytes, out_bytes, result;
};

/* one message of the pipe, as it arrived */
struct pipe_msg {
    uint64_t words[16];
    uint32_t count;
    IOReturn result;
};

@interface AMTPipe : NSObject {
@public
    io_connect_t conn;
    IONotificationPortRef port;
    dispatch_queue_t queue;
    dispatch_semaphore_t arrived;
    NSMutableArray<NSData *> *messages;
}
@end
@implementation AMTPipe
- (void)dealloc
{
    if (conn)
        IOServiceClose(conn);
    if (port)
        IONotificationPortDestroy(port);
}
@end

static void pipe_callback(void *refcon, IOReturn result, void **args, uint32_t count)
{
    AMTPipe *p = (__bridge AMTPipe *)refcon;
    struct pipe_msg m;

    memset(&m, 0, sizeof(m));
    m.result = result;
    m.count = count;
    for (uint32_t i = 0; i < count && i < 16; i++)
        m.words[i] = (uint64_t)(uintptr_t)args[i];
    @synchronized(p) {
        [p->messages addObject:[NSData dataWithBytes:&m length:sizeof(m)]];
    }
    dispatch_semaphore_signal(p->arrived);
}

static io_service_t pipe_service(const char *cls)
{
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(cls));
}

static uint64_t entry_id(io_registry_entry_t e)
{
    uint64_t id = 0;

    IORegistryEntryGetRegistryEntryID(e, &id);
    return id;
}

/* The key the presentation code files a service under: the registry ID of the first parent that is a display
 * device by its PCI class code (0x30000 for a VGA device). */
static uint64_t node_key(io_registry_entry_t service, char *name, size_t len)
{
    io_registry_entry_t e = service, parent;
    uint64_t key = 0;

    IOObjectRetain(e);
    while (e) {
        CFTypeRef code = IORegistryEntryCreateCFProperty(e, CFSTR("class-code"), kCFAllocatorDefault, 0);
        uint32_t v = 0;

        if (code && CFGetTypeID(code) == CFDataGetTypeID() && CFDataGetLength(code) >= 4)
            memcpy(&v, CFDataGetBytePtr(code), 4);
        if (code)
            CFRelease(code);
        if (v == 0x30000 || v == 0x30001 || v == 0x30100 || v == 0x30200 || v == 0x38000) {
            key = entry_id(e);
            if (name)
                IORegistryEntryGetName(e, name);
            (void)len;
            IOObjectRelease(e);
            return key;
        }
        if (IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent) != KERN_SUCCESS)
            parent = IO_OBJECT_NULL;
        IOObjectRelease(e);
        e = parent;
    }
    return 0;
}

/* an attribute of the AGDC object through the kext's door; the IOKit result of the call itself, and in *result
 * what the attribute call answered */
static kern_return_t door(io_connect_t arcxe, uint32_t attr, const void *in, uint32_t in_bytes, void *out, uint32_t out_bytes,
                          uint32_t *result, uint32_t *got)
{
    const size_t in_total = sizeof(struct door_head) + in_bytes;
    size_t out_total = sizeof(struct door_head) + out_bytes;
    NSMutableData *req = [NSMutableData dataWithLength:in_total], *ans = [NSMutableData dataWithLength:out_total];
    struct door_head *h = req.mutableBytes;
    kern_return_t kr;

    h->attribute = attr;
    h->in_bytes = in_bytes;
    h->out_bytes = out_bytes;
    if (in_bytes)
        memcpy(h + 1, in, in_bytes);
    kr = IOConnectCallStructMethod(arcxe, DOOR_AGDC, req.bytes, in_total, ans.mutableBytes, &out_total);
    h = ans.mutableBytes;
    *result = kr == KERN_SUCCESS ? h->result : 0xffffffffu;
    if (got)
        *got = kr == KERN_SUCCESS ? h->out_bytes : 0;
    if (kr == KERN_SUCCESS && out_bytes)
        memcpy(out, h + 1, out_bytes);
    return kr;
}

static uint32_t rd32(const void *p, size_t off) { uint32_t v; memcpy(&v, (const uint8_t *)p + off, 4); return v; }
static uint64_t rd64(const void *p, size_t off) { uint64_t v; memcpy(&v, (const uint8_t *)p + off, 8); return v; }
static void wr32(void *p, size_t off, uint32_t v) { memcpy((uint8_t *)p + off, &v, 4); }
static void wr64(void *p, size_t off, uint64_t v) { memcpy((uint8_t *)p + off, &v, 8); }

/* closes a client now (not when the object happens to be let go of) */
static void pipe_close(AMTPipe *p)
{
    if (p && p->conn) {
        IOServiceClose(p->conn);
        p->conn = IO_OBJECT_NULL;
    }
}

/* a client of the pipe, opened as the presentation code opens it: type 4, the index, and (with notify) a port */
static AMTPipe *pipe_open(io_service_t accel, bool notify, kern_return_t *why)
{
    AMTPipe *p = [AMTPipe new];
    uint64_t index = 0, id = 77;
    uint32_t outs = 1;
    kern_return_t kr = IOServiceOpen(accel, mach_task_self(), PIPE_TYPE, &p->conn);

    if (why)
        *why = kr;
    if (kr != KERN_SUCCESS)
        return nil;
    kr = IOConnectCallScalarMethod(p->conn, SEL_INDEX, &index, 1, &id, &outs);
    if (why)
        *why = kr;
    if (kr != KERN_SUCCESS || outs != 1 || id != 0) {
        pipe_close(p);
        return nil;
    }
    p->messages = [NSMutableArray new];
    p->arrived = dispatch_semaphore_create(0);
    if (notify) {
        uint64_t ref[kOSAsyncRef64Count] = { 0 };
        uint8_t in[0x18];

        /* (as the framework does: only the word at +0x10 is set, the rest is whatever was there) */
        memset(in, 0xee, sizeof(in));
        wr32(in, 0x10, 1);
        p->queue = dispatch_queue_create("arcxe.pipe.messages", DISPATCH_QUEUE_SERIAL);
        p->port = IONotificationPortCreate(kIOMainPortDefault);
        IONotificationPortSetDispatchQueue(p->port, p->queue);
        ref[kIOAsyncCalloutFuncIndex] = (uint64_t)(uintptr_t)&pipe_callback;
        ref[kIOAsyncCalloutRefconIndex] = (uint64_t)(uintptr_t)(__bridge void *)p;
        kr = IOConnectCallAsyncMethod(p->conn, SEL_NOTIFY, IONotificationPortGetMachPort(p->port), ref, 3, NULL, 0, in, sizeof(in), NULL,
                                      NULL, NULL, NULL);
        if (why)
            *why = kr;
        if (kr != KERN_SUCCESS) {
            pipe_close(p);
            return nil;
        }
    }
    return p;
}

static kern_return_t pipe_destination(AMTPipe *p, IOSurfaceRef surface)
{
    uint64_t id = surface ? IOSurfaceGetID(surface) : 0;

    return IOConnectCallScalarMethod(p->conn, SEL_DESTINATION, &id, 1, NULL, NULL);
}

static bool pipe_state(AMTPipe *p, struct pipe_state *s)
{
    size_t size = sizeof(*s);

    memset(s, 0, sizeof(*s));
    return IOConnectCallStructMethod(p->conn, SEL_STATE, NULL, 0, s, &size) == KERN_SUCCESS && size == sizeof(*s);
}

/* selector 4, then the block as the framework fills it for a frame, then selector 8. Returns the ID, or 0. */
static uint32_t pipe_submit(AMTPipe *p, uint64_t set, uint32_t kind, uint32_t surface, const float *src, const float *dst,
                            const float *dirty, uint64_t token, kern_return_t *begin_kr, kern_return_t *end_kr)
{
    uint8_t blk[BLOCK_BYTES];
    uint64_t id = 0;
    uint32_t outs = 1;
    kern_return_t kr = IOConnectCallScalarMethod(p->conn, SEL_BEGIN, NULL, 0, &id, &outs);

    if (begin_kr)
        *begin_kr = kr;
    if (end_kr)
        *end_kr = KERN_SUCCESS;
    if (kr != KERN_SUCCESS)
        return 0;
    memset(blk, 0, sizeof(blk));
    wr64(blk, 0x00, set);
    wr64(blk, 0x08, mach_absolute_time());
    wr32(blk, 0x10, (uint32_t)id);
    wr32(blk, 0x14, 1);
    wr32(blk, 0x18, kind);
    wr32(blk, 0x18 + 8, surface);
    if (src)
        memcpy(blk + 0x18 + 0x10, src, 16);
    if (dst)
        memcpy(blk + 0x18 + 0x20, dst, 16);
    if (dirty)
        memcpy(blk + 0x18 + 0x30, dirty, 16);
    wr64(blk, 0x100, token);
    kr = IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk), NULL, NULL);
    if (end_kr)
        *end_kr = kr;
    return kr == KERN_SUCCESS ? (uint32_t)id : 0;
}

/* a plain frame, as CoreDisplay's: mask 0x101, the whole surface to the whole end point */
static uint32_t pipe_frame(AMTPipe *p, IOSurfaceRef s, uint64_t token)
{
    const float whole[4] = { 0, 0, (float)IOSurfaceGetWidth(s), (float)IOSurfaceGetHeight(s) };

    return pipe_submit(p, 0x101, 1, IOSurfaceGetID(s), whole, whole, NULL, token, NULL, NULL);
}

/* the next message, within so many milliseconds */
static bool pipe_next(AMTPipe *p, struct pipe_msg *m, int ms)
{
    memset(m, 0, sizeof(*m));
    if (dispatch_semaphore_wait(p->arrived, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC)))
        return false;
    @synchronized(p) {
        [p->messages[0] getBytes:m length:sizeof(*m)];
        [p->messages removeObjectAtIndex:0];
    }
    return true;
}

/* is this message the one a transaction is answered with: eleven words, the token, the ID, the type, the status */
static bool msg_is(const struct pipe_msg *m, uint64_t token, uint32_t id, uint32_t type, uint32_t why)
{
    return m->result == KERN_SUCCESS && m->count == 11 && m->words[0] == token && (uint32_t)(m->words[1] >> 32) == id &&
           (uint32_t)m->words[1] == why && m->words[8] == type && m->words[6] == 0 && m->words[3] != 0;
}

static kern_return_t pipe_wait(AMTPipe *p, uint32_t id, uint32_t flags, uint32_t ms)
{
    uint8_t in[0xc];

    wr32(in, 0, id);
    wr32(in, 4, flags);
    wr32(in, 8, ms);
    return IOConnectCallStructMethod(p->conn, SEL_WAIT, in, sizeof(in), NULL, NULL);
}

/* an IOSurface of BGRA pixels; its memory zeroed */
static IOSurfaceRef surface_new(size_t w, size_t h)
{
    NSDictionary *d = @{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4,
                         (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
    return IOSurfaceCreate((__bridge CFDictionaryRef)d);
}

static void surface_fill(IOSurfaceRef s, uint32_t v)
{
    IOSurfaceLock(s, 0, NULL);
    uint32_t *p = IOSurfaceGetBaseAddress(s);
    const size_t n = IOSurfaceGetAllocSize(s) / 4;
    for (size_t i = 0; i < n; i++)
        p[i] = v;
    IOSurfaceUnlock(s, 0, NULL);
}

/* How many pixels of the rectangle (dx, dy, w, h) of d differ from s's at (sx, sy) on, and (outside) how many of
 * d's other pixels are not `was`. */
static size_t surface_diff(IOSurfaceRef s, IOSurfaceRef d, size_t sx, size_t sy, size_t dx, size_t dy, size_t w, size_t h, uint32_t was,
                           size_t *outside)
{
    size_t bad = 0, out = 0;

    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceLock(d, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *sp = IOSurfaceGetBaseAddress(s), *dp = IOSurfaceGetBaseAddress(d);
    const size_t srow = IOSurfaceGetBytesPerRow(s), drow = IOSurfaceGetBytesPerRow(d);
    const size_t dw = IOSurfaceGetWidth(d), dh = IOSurfaceGetHeight(d);
    for (size_t y = 0; y < dh; y++) {
        const uint32_t *drowp = (const uint32_t *)(dp + y * drow);
        const bool in_y = y >= dy && y < dy + h;

        for (size_t x = 0; x < dw; x++) {
            if (in_y && x >= dx && x < dx + w) {
                uint32_t sv;

                memcpy(&sv, sp + (sy + (y - dy)) * srow + (sx + (x - dx)) * 4, 4);
                bad += drowp[x] != sv;
            } else {
                out += drowp[x] != was;
            }
        }
    }
    IOSurfaceUnlock(d, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    if (outside)
        *outside = out;
    return bad;
}

/* What the card is asked to draw into a surface: a picture every pixel of which says where it is, and which of
 * the pictures it is (seed). `work` makes the fragment shader do that many rounds of arithmetic first, for a
 * frame that takes the card a while. */
static NSString *const pipe_source = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct U { uint seed; uint work; };\n"
    "struct V { float4 pos [[position]]; };\n"
    "vertex V pipe_vs(uint vid [[vertex_id]]) {\n"
    "    V o; o.pos = float4(float((vid << 1) & 2) * 2.0 - 1.0, float(vid & 2) * 2.0 - 1.0, 0.0, 1.0); return o;\n"
    "}\n"
    "fragment float4 pipe_fs(V in [[stage_in]], constant U &u [[buffer(0)]]) {\n"
    "    uint x = uint(in.pos.x), y = uint(in.pos.y);\n"
    "    float burn = 0.0;\n"
    "    for (uint i = 0; i < u.work; i++) burn += sin(float(i ^ x) * 0.001 + burn);\n"
    "    uint never = burn > 1.0e30 ? 1u : 0u;\n"
    "    uint r = (x * 7u + y * 13u + u.seed + never) & 255u, g = (x ^ y ^ u.seed) & 255u, b = (x + y * 3u) & 255u;\n"
    "    return float4(float(r) / 255.0, float(g) / 255.0, float(b) / 255.0, 1.0);\n"
    "}\n";

/* the pixel the shader gives (x, y) for a seed, as the surface holds it (BGRA) */
static uint32_t pipe_pixel(uint32_t x, uint32_t y, uint32_t seed)
{
    const uint32_t r = (x * 7u + y * 13u + seed) & 255u, g = (x ^ y ^ seed) & 255u, b = (x + y * 3u) & 255u;

    return 0xff000000u | (r << 16) | (g << 8) | b;
}

/* how many of a surface's pixels are not the picture of this seed */
static size_t surface_not_picture(IOSurfaceRef s, uint32_t seed)
{
    size_t bad = 0;

    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *p = IOSurfaceGetBaseAddress(s);
    const size_t row = IOSurfaceGetBytesPerRow(s), w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    for (size_t y = 0; y < h; y++) {
        const uint32_t *q = (const uint32_t *)(p + y * row);

        for (size_t x = 0; x < w; x++)
            bad += q[x] != pipe_pixel((uint32_t)x, (uint32_t)y, seed);
    }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return bad;
}

struct pipe_draw {
    id<MTLRenderPipelineState> pso;
    id<MTLTexture> tex;
};

/* Encodes and commits a frame of this seed into the surface's texture. The command buffer comes back committed,
 * not waited for. */
static id<MTLCommandBuffer> pipe_draw(struct amt *t, struct pipe_draw *d, uint32_t seed, uint32_t work)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(d->tex, 0, 0, 0, 1)];
    const uint32_t u[2] = { seed, work };

    [e setRenderPipelineState:d->pso];
    [e setFragmentBytes:u length:sizeof(u) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    return cb;
}

static bool pipe_draw_setup(struct amt *t, struct pipe_draw *d, IOSurfaceRef s)
{
    id<MTLLibrary> lib = amt_library(t, pipe_source, "pipe: the shader of its pictures");
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:IOSurfaceGetWidth(s)
                                                                                 height:IOSurfaceGetHeight(s)
                                                                              mipmapped:NO];

    if (!lib)
        return false;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d->pso = amt_pipeline(t, lib, @"pipe_vs", @"pipe_fs", MTLPixelFormatBGRA8Unorm, nil, "pipe: its pipeline");
    d->tex = [t->dev newTextureWithDescriptor:td iosurface:s plane:0];
    return d->pso && d->tex;
}

/* --- pipe.map ------------------------------------------------------------------------------------------------- */

static bool test_map(io_connect_t arcxe, io_service_t accel, io_service_t agdc)
{
    uint8_t vendor[0x2c], fbs[0xdc], end[0xb0];
    static uint8_t caps_in[0x196c], caps_out[0x196c];
    char dev_a[128] = "", dev_b[128] = "";
    uint32_t r = 0, got = 0;
    uint64_t fb_id = 0, card_id = 0;
    io_service_t fb;

    /* the framebuffer the display runs on: the firmware framebuffer under the card the driver is on (a machine
     * has one for each GPU), and the card above it */
    {
        io_service_t drv = pipe_service("ArcXe");
        const uint64_t card = drv ? node_key(drv, NULL, 0) : 0;
        io_iterator_t it = IO_OBJECT_NULL;
        io_service_t f;

        fb = IO_OBJECT_NULL;
        if (drv)
            IOObjectRelease(drv);
        IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it);
        while (it && (f = IOIteratorNext(it))) {
            if (!fb && card && node_key(f, NULL, 0) == card)
                fb = f;
            else
                IOObjectRelease(f);
        }
        if (it)
            IOObjectRelease(it);
    }
    NEED(fb, "pipe.map: the card's framebuffer is in the registry");
    fb_id = entry_id(fb);
    card_id = node_key(fb, dev_a, sizeof(dev_a));
    CHECK(card_id != 0, "pipe.map: the framebuffer hangs under a display device (%s, %#llx)", dev_a, card_id);

    /* 1. the object is of the class user space looks for, and it and the accelerator are filed under the card */
    CHECK(IOObjectConformsTo(agdc, "AppleGraphicsDeviceControl"), "pipe.map: the kext's object is an AppleGraphicsDeviceControl");
    CHECK(node_key(agdc, dev_b, sizeof(dev_b)) == card_id, "pipe.map: the AGDC object is filed under the same device (%s)", dev_b);
    CHECK(IOObjectConformsTo(accel, "IOAccelerator") && node_key(accel, NULL, 0) == card_id,
          "pipe.map: the accelerator is an IOAccelerator under the same device");
    {
        CFTypeRef p = IORegistryEntryCreateCFProperty(agdc, CFSTR("NeedsPolicyDriver"), kCFAllocatorDefault, 0);
        io_registry_entry_t parent = IO_OBJECT_NULL;
        char pname[128] = "";

        CHECK(p == kCFBooleanFalse, "pipe.map: the object carries NeedsPolicyDriver = false");
        if (p)
            CFRelease(p);
        IORegistryEntryGetParentEntry(agdc, kIOServicePlane, &parent);
        if (parent) {
            IORegistryEntryGetName(parent, pname);
            IOObjectRelease(parent);
        }
        CHECK(!strcmp(pname, "ArcXe"), "pipe.map: its parent is ArcXe, not the card itself (%s)", pname);
    }
    /* 2. the class's own user client: nobody is let in in this stage, the test program neither */
    {
        io_connect_t c = IO_OBJECT_NULL;
        const kern_return_t kr = IOServiceOpen(agdc, mach_task_self(), 2, &c);

        CHECK(kr == kIOReturnNotPermitted && !c, "pipe.map: the object lets no task open it (%#x)", kr);
        if (c)
            IOServiceClose(c);
    }
    /* 3. attribute 1: a GPU (class 1 or 2), Intel's */
    memset(vendor, 0xa5, sizeof(vendor));
    CHECK(door(arcxe, 1, NULL, 0, vendor, sizeof(vendor), &r, &got) == KERN_SUCCESS && r == 0, "pipe.map: attribute 1 is answered (%#x)", r);
    CHECK(rd32(vendor, 0x28) == 2 && (rd32(vendor, 0x24) & 0xffff) == 0x8086 && rd32(vendor, 0) == 0x10000 &&
          !strcmp((const char *)vendor + 4, "ArcXe"),
          "pipe.map: it says a GPU of class 2, vendor 0x8086 (class %u, IDs %#x, name %.31s)", rd32(vendor, 0x28), rd32(vendor, 0x24),
          (const char *)vendor + 4);
    /* 4. attribute 0x980: the framebuffer the display runs on, by its registry ID; no kernel address in it */
    memset(fbs, 0xa5, sizeof(fbs));
    CHECK(door(arcxe, 0x980, NULL, 0, fbs, sizeof(fbs), &r, &got) == KERN_SUCCESS && r == 0, "pipe.map: attribute 0x980 is answered (%#x)", r);
    CHECK(rd32(fbs, 0x30) == 1 && rd64(fbs, 0x3c) == fb_id, "pipe.map: it lists one framebuffer, the firmware's (%u, %#llx, the registry says %#llx)",
          rd32(fbs, 0x30), rd64(fbs, 0x3c), fb_id);
    CHECK(rd64(fbs, 0x34) == card_id, "pipe.map: and names the card (%#llx)", rd64(fbs, 0x34));
    {
        bool address = false;

        for (size_t off = 0; off + 8 <= sizeof(fbs); off += 4)
            address |= (rd64(fbs, off) >> 40) == 0xffffff;
        CHECK(!address, "pipe.map: no kernel address in the answer");
        for (size_t off = 0x44; off < sizeof(fbs); off++)
            address |= fbs[off] != 0;
        CHECK(!address, "pipe.map: the nineteen other places are empty");
    }
    /* 5. attribute 0x921: the end point */
    memset(end, 0, sizeof(end));
    CHECK(door(arcxe, 0x921, end, sizeof(end), end, sizeof(end), &r, &got) == KERN_SUCCESS && r == 0, "pipe.map: attribute 0x921 is answered (%#x)", r);
    {
        const uint32_t w = rd32(end, 0x44), h = rd32(end, 0x54);
        const uint64_t total = (uint64_t)(w + rd32(end, 0x48)) * (h + rd32(end, 0x58));
        const double hz = rd32(end, 0x2c) && total ? (double)rd32(end, 0x2c) / (double)total : 60.0;

        CHECK(w >= 640 && h >= 480 && w == rd32(end, 0x1c) && h == rd32(end, 0x20), "pipe.map: the end point is %u x %u", w, h);
        CHECK(hz == 60.0, "pipe.map: user space would take %.0f Hz (no pixel clock given)", hz);
        amt_note("pipe.map: end point %u x %u", w, h);
        /* 6. attribute 0x711, the sixteen kinds user space asks: planes are there, one, taking BGRA */
        unsigned answered = 0, refused = 0;
        for (uint32_t kind = 1; kind <= 0x8000; kind <<= 1) {
            uint32_t direct = 0;

            memset(caps_in, 0, sizeof(caps_in));
            wr32(caps_in, 4, kind);
            wr32(caps_in, 8, 8);
            memset(caps_out, 0xa5, sizeof(caps_out));
            if (door(arcxe, 0x711, caps_in, sizeof(caps_in), caps_out, sizeof(caps_out), &r, &got) != KERN_SUCCESS)
                r = 0xffffffff;
            if (door(arcxe, 0x711 | DOOR_DIRECT, caps_in, sizeof(caps_in), caps_in, sizeof(caps_in), &direct, NULL) != KERN_SUCCESS)
                direct = 0xfffffffe;
            if (kind != 0x10) {
                refused += r == 0xe00002c7 && direct == r;
                continue;
            }
            answered += r == 0 && direct == 0;
            CHECK(r == 0 && rd32(caps_out, 8) == 1, "pipe.map: one plane (%#x, %u)", r, rd32(caps_out, 8));
            /* user space takes the union of the records' format bits: AGDC's bit 16 is its bit 48, which is BGRA */
            uint32_t formats = 0;
            for (uint32_t i = 0; i < rd32(caps_out, 0x0c + 0x1c) && i < 12; i++)
                formats |= rd32(caps_out, 0x0c + 0x24 + 0x20 * i + 0x10);
            for (uint32_t i = 0; i < rd32(caps_out, 0x0c + 0x1a4) && i < 12; i++)
                formats |= rd32(caps_out, 0x0c + 0x1ac + 0x20 * i + 0x10);
            CHECK((formats & 0x10001) != 0, "pipe.map: the plane takes BGRA (format bits %#x)", formats);
            CHECK(rd32(caps_out, 0x0c + 0x24) == h && rd32(caps_out, 0x0c + 0x28) == w, "pipe.map: its record is the mode's (%u, %u)",
                  rd32(caps_out, 0x0c + 0x24), rd32(caps_out, 0x0c + 0x28));
            /* through Apple's base class and from the object itself: the same bytes */
            CHECK(!memcmp(caps_out + 8, caps_in + 8, sizeof(caps_out) - 8), "pipe.map: the base class hands the object's answer on unchanged");
        }
        CHECK(answered == 1 && refused == 15, "pipe.map: of the sixteen kinds one is answered and fifteen are refused (%u, %u)", answered, refused);
    }
    /* 7. what the object has not: the wrangler's start signal, the link, the display policy, power */
    {
        static const uint32_t others[] = { 3, 0x10, 0x925, 0x988, 0x713, 0x941, 0x923, 0x2001 };
        unsigned no = 0;
        uint8_t buf[0x40];

        for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            memset(buf, 0, sizeof(buf));
            if (door(arcxe, others[i] | DOOR_DIRECT, buf, 4, buf, 4, &r, NULL) == KERN_SUCCESS && r == 0xe00002c7)
                no++;
        }
        CHECK(no == sizeof(others) / sizeof(others[0]), "pipe.map: attribute 3 and the seven others asked are refused (%u of 8)", no);
        /* a wrong size is not answered */
        CHECK(door(arcxe, 1 | DOOR_DIRECT, NULL, 0, buf, 0x28, &r, NULL) == KERN_SUCCESS && r != 0, "pipe.map: attribute 1 with a wrong size is not answered");
    }
    /* 8. the accelerator's client, as IOPresentment makes it: opened, asked, closed, and opened again */
    {
        kern_return_t why = 0;
        AMTPipe *p = pipe_open(accel, false, &why);
        char text[0x4000];
        size_t size = sizeof(text);

        NEED(p, "pipe.map: the accelerator answers type 4 and takes the index (%#x)", why);
        memset(text, 0x7f, sizeof(text));
        CHECK(IOConnectCallStructMethod(p->conn, SEL_CAPS, NULL, 0, text, &size) == KERN_SUCCESS, "pipe.map: selector 2 is answered");
        CHECK(memchr(text, 0, sizeof(text)) != NULL, "pipe.map: the text ends in a zero");
        text[sizeof(text) - 1] = 0;
        CFStringRef err = NULL;
        CFTypeRef dict = IOCFUnserialize(text, kCFAllocatorDefault, 0, &err);
        CHECK(dict && CFGetTypeID(dict) == CFDictionaryGetTypeID(), "pipe.map: it unserializes to a dictionary");
        if (dict && CFGetTypeID(dict) == CFDictionaryGetTypeID()) {
            CHECK(CFDictionaryGetValue(dict, CFSTR("DisplayPipeSupported")) == kCFBooleanTrue &&
                  CFDictionaryGetValue(dict, CFSTR("TransactionsSupported")) == kCFBooleanTrue,
                  "pipe.map: with DisplayPipeSupported and TransactionsSupported true");
            CHECK(CFDictionaryGetCount(dict) == 2, "pipe.map: and nothing else (%ld keys)", (long)CFDictionaryGetCount(dict));
        }
        if (dict)
            CFRelease(dict);
        if (err)
            CFRelease(err);
        pipe_close(p);
        p = pipe_open(accel, true, &why);
        CHECK(p != nil, "pipe.map: closed and opened again, with a port for its messages (%#x)", why);
        /* the selectors of Apple's client this pipe has not: nobody is to ask, and if somebody does it is "unsupported" */
        if (p) {
            unsigned no = 0;
            static const uint32_t sels[] = { 1, 5, 6, 7, 10, 11, 12, 13 };

            for (unsigned i = 0; i < 8; i++)
                no += IOConnectCallStructMethod(p->conn, sels[i], NULL, 0, NULL, NULL) == kIOReturnUnsupported;
            CHECK(no == 8, "pipe.map: the eight other selectors of Apple's client are unsupported (%u of 8)", no);
        }
        pipe_close(p);
    }
    /* 9. the same through Apple's own functions, if they are there: IOAccelDisplayPipeCreate and ...CopyCapabilities */
    {
        void *fw = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator", RTLD_NOW | RTLD_LOCAL);
        CFTypeRef (*create)(io_service_t, uint32_t) = fw ? dlsym(fw, "IOAccelDisplayPipeCreate") : NULL;
        CFDictionaryRef (*copy)(CFTypeRef) = fw ? dlsym(fw, "IOAccelDisplayPipeCopyCapabilities") : NULL;

        if (!create || !copy) {
            amt_skip("pipe.map: IOAccelerator.framework's display-pipe functions are not there");
        } else {
            CFTypeRef pipe = create(accel, 0);
            CFDictionaryRef caps = pipe ? copy(pipe) : NULL;

            CHECK(pipe != NULL, "pipe.map: IOAccelDisplayPipeCreate, the framework's own, makes a pipe on the accelerator");
            CHECK(caps && CFGetTypeID(caps) == CFDictionaryGetTypeID() && CFDictionaryGetValue(caps, CFSTR("DisplayPipeSupported")) == kCFBooleanTrue &&
                  CFDictionaryGetValue(caps, CFSTR("TransactionsSupported")) == kCFBooleanTrue,
                  "pipe.map: IOAccelDisplayPipeCopyCapabilities reads the two keys from it");
            if (caps)
                CFRelease(caps);
            if (pipe)
                CFRelease(pipe);
        }
    }
    IOObjectRelease(fb);
    return true;
}

/* --- pipe.frame ----------------------------------------------------------------------------------------------- */

static bool test_frame(struct amt *t, io_service_t accel, size_t w, size_t h)
{
    IOSurfaceRef src = surface_new(w, h), dst = surface_new(w, h);
    struct pipe_draw d = { nil, nil };
    struct pipe_state s0, s1;
    struct pipe_msg m;
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    size_t outside = 0;

    NEED(src && dst && p, "pipe.frame: two surfaces of %zu x %zu and a client (%#x)", w, h, why);
    NEED(pipe_draw_setup(t, &d, src), "pipe.frame: a texture of the device on the surface");
    surface_fill(dst, 0x11223344);
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.frame: the destination is named");
    pipe_state(p, &s0);

    /* the card draws the frame; the surface holds it when the command buffer has completed */
    id<MTLCommandBuffer> cb = pipe_draw(t, &d, 0x5a, 0);
    [cb waitUntilCompleted];
    NEED(cb.status == MTLCommandBufferStatusCompleted, "pipe.frame: the frame is drawn");
    const size_t wrong = surface_not_picture(src, 0x5a);
    CHECK(wrong == 0, "pipe.frame: the surface holds the picture the shader computes, every pixel (%zu of %zu do not)", wrong, w * h);
    {
        NSData *tex = amt_read(t, d.tex, 0, 0, 4, "pipe.frame: the texture read back");
        size_t differ = 0;

        if (tex) {
            IOSurfaceLock(src, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *sp = IOSurfaceGetBaseAddress(src);
            const size_t row = IOSurfaceGetBytesPerRow(src);
            for (size_t y = 0; y < h; y++)
                differ += memcmp(sp + y * row, (const uint8_t *)tex.bytes + y * w * 4, w * 4) != 0;
            IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
        }
        CHECK(tex && differ == 0, "pipe.frame: and is what the texture reads back as (%zu rows differ)", differ);
    }

    /* presented: selector 4, selector 8, and one message back */
    const double t0 = amt_ms();
    const uint32_t id = pipe_frame(p, src, 0xfeed0001ull);
    CHECK(id != 0, "pipe.frame: the transaction is taken (ID %u)", id);
    const bool got = pipe_next(p, &m, 3000);
    const double ms = amt_ms() - t0;
    CHECK(got, "pipe.frame: a message comes back (%.2f ms)", ms);
    CHECK(got && m.count == 11, "pipe.frame: of eleven words (%u)", m.count);
    CHECK(got && msg_is(&m, 0xfeed0001ull, id, 1, 0), "pipe.frame: the token first, the ID, type 1, no blank times (%#llx, %#llx, type %llu)",
          m.words[0], m.words[1], m.words[8]);
    {
        const uint64_t now = mach_absolute_time();

        CHECK(got && m.words[3] <= now && now - m.words[3] < 5ull * 1000000000ull, "pipe.frame: its completion time is on the system's clock");
    }
    /* the bytes where the copy put them, against what was drawn */
    const size_t bad = surface_diff(src, dst, 0, 0, 0, 0, w, h, 0, &outside);
    CHECK(bad == 0, "pipe.frame: the destination holds the frame, pixel for pixel (%zu of %zu differ)", bad, w * h);
    CHECK(surface_not_picture(dst, 0x5a) == 0, "pipe.frame: which is the picture that was drawn");
    CHECK(pipe_state(p, &s1) && s1.completed == s0.completed + 1 && s1.failed == s0.failed && s1.messages == s0.messages + 1 &&
          s1.pixels == s0.pixels + (uint64_t)w * h && s1.last_done_id == id,
          "pipe.frame: the pipe counted one transaction, one message, %zu pixels", w * h);
    /* no second message */
    CHECK(!pipe_next(p, &m, 200), "pipe.frame: and no second message for it");
    /* a second frame, another picture, into the same surface */
    cb = pipe_draw(t, &d, 0xc3, 0);
    [cb waitUntilCompleted];
    const uint32_t id2 = pipe_frame(p, src, 0xfeed0002ull);
    CHECK(id2 == id + 1 && pipe_next(p, &m, 3000) && msg_is(&m, 0xfeed0002ull, id2, 1, 0), "pipe.frame: a second frame, its own ID and token");
    CHECK(surface_not_picture(dst, 0xc3) == 0, "pipe.frame: the destination holds the second picture");
    /* a transaction without a token is copied, and nothing is sent */
    cb = pipe_draw(t, &d, 0x77, 0);
    [cb waitUntilCompleted];
    const uint32_t id3 = pipe_frame(p, src, 0);
    CHECK(id3 == id2 + 1 && pipe_wait(p, id3, 1, 1000) == KERN_SUCCESS, "pipe.frame: one without a token is taken, and done within the wait");
    CHECK(!pipe_next(p, &m, 200) && surface_not_picture(dst, 0x77) == 0, "pipe.frame: no message for it, and the destination holds its picture");
    pipe_close(p);
    CFRelease(src);
    CFRelease(dst);
    return true;
}

/* --- pipe.rects ----------------------------------------------------------------------------------------------- */

static bool test_rects(io_service_t accel)
{
    const size_t w = 640, h = 480;
    IOSurfaceRef src = surface_new(w, h), dst = surface_new(w, h), small = surface_new(128, 96);
    kern_return_t why = 0, bk = 0, ek = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    size_t outside = 0;
    uint32_t id;

    NEED(src && dst && small && p, "pipe.rects: surfaces and a client (%#x)", why);
    /* a picture made on the CPU: this is about rectangles, not about the card */
    IOSurfaceLock(src, 0, NULL);
    for (size_t y = 0; y < h; y++) {
        uint32_t *q = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(src) + y * IOSurfaceGetBytesPerRow(src));
        for (size_t x = 0; x < w; x++)
            q[x] = pipe_pixel((uint32_t)x, (uint32_t)y, 0x31);
    }
    IOSurfaceUnlock(src, 0, NULL);
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.rects: the destination is named");

    /* a part of the source to a place in the destination */
    {
        const float fs[4] = { 100, 50, 200, 120 }, fd[4] = { 300, 200, 200, 120 };

        surface_fill(dst, 0xdeadbeef);
        id = pipe_submit(p, 1, 1, IOSurfaceGetID(src), fs, fd, NULL, 0xa001, NULL, NULL);
        CHECK(id && pipe_next(p, &m, 2000) && msg_is(&m, 0xa001, id, 1, 0), "pipe.rects: a part to a place is done");
        const size_t bad = surface_diff(src, dst, 100, 50, 300, 200, 200, 120, 0xdeadbeef, &outside);
        CHECK(bad == 0 && outside == 0, "pipe.rects: the place holds the part and nothing else was written (%zu wrong, %zu outside)", bad, outside);
    }
    /* a dirty rectangle narrows what is written */
    {
        const float whole[4] = { 0, 0, (float)w, (float)h }, dirty[4] = { 64, 32, 100, 40 };

        surface_fill(dst, 0xdeadbeef);
        id = pipe_submit(p, 1, 1, IOSurfaceGetID(src), whole, whole, dirty, 0xa002, NULL, NULL);
        CHECK(id && pipe_next(p, &m, 2000) && msg_is(&m, 0xa002, id, 1, 0), "pipe.rects: a frame with a dirty rectangle is done");
        const size_t bad = surface_diff(src, dst, 64, 32, 64, 32, 100, 40, 0xdeadbeef, &outside);
        CHECK(bad == 0 && outside == 0, "pipe.rects: only the dirty rectangle was written (%zu wrong, %zu outside)", bad, outside);
    }
    /* empty rectangles in the block: the whole of each surface */
    surface_fill(dst, 0xdeadbeef);
    id = pipe_submit(p, 0x101, 1, IOSurfaceGetID(src), NULL, NULL, NULL, 0xa003, NULL, NULL);
    CHECK(id && pipe_next(p, &m, 2000) && msg_is(&m, 0xa003, id, 1, 0) && surface_diff(src, dst, 0, 0, 0, 0, w, h, 0, NULL) == 0,
          "pipe.rects: rectangles left empty are the whole of each surface");

    /* what the pipe says no to: each is told by the transaction's own message, type 8, with why, and nothing is written */
    {
        const float whole[4] = { 0, 0, (float)w, (float)h }, half[4] = { 0, 0, 320, 240 }, over[4] = { 600, 0, 100, 100 },
                    there[4] = { 0, 0, 100, 100 }, frac[4] = { 0.5f, 0, 100, 100 };
        const struct { const char *what; uint64_t set; uint32_t kind, surface; const float *s, *d; uint32_t why; } no[] = {
            { "a pipe scaler", 1 | (1ull << 4), 1, IOSurfaceGetID(src), whole, whole, WHY_UNKNOWN_SET },
            { "a colour matrix", 1 | (1ull << 6), 1, IOSurfaceGetID(src), whole, whole, WHY_UNKNOWN_SET },
            { "rotation", 1 | (1ull << 11), 1, IOSurfaceGetID(src), whole, whole, WHY_UNKNOWN_SET },
            { "blanking extensions", 1 | (1ull << 16), 1, IOSurfaceGetID(src), whole, whole, WHY_UNKNOWN_SET },
            { "a surface of the older kind", 1, 2, IOSurfaceGetID(src), whole, whole, WHY_PLANE },
            { "surface 0", 1, 1, 0, whole, whole, WHY_NO_SURFACE },
            { "a surface that is not there", 1, 1, 0x7fff1234, whole, whole, WHY_NO_SURFACE },
            { "scaling", 1, 1, IOSurfaceGetID(src), half, whole, WHY_SCALE },
            { "a smaller surface, whole to whole", 0x101, 1, IOSurfaceGetID(small), NULL, NULL, WHY_SCALE },
            { "a rectangle over the surface's edge", 1, 1, IOSurfaceGetID(src), over, there, WHY_RECT },
            { "half a pixel", 1, 1, IOSurfaceGetID(src), frac, there, WHY_RECT },
        };
        unsigned right = 0;

        surface_fill(dst, 0xdeadbeef);
        for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
            id = pipe_submit(p, no[i].set, no[i].kind, no[i].surface, no[i].s, no[i].d, NULL, 0xb000 + i, NULL, NULL);
            const bool ok = id && pipe_next(p, &m, 2000) && msg_is(&m, 0xb000 + i, id, 8, no[i].why);

            if (!ok)
                amt_check(0, "pipe.rects: %s is refused by the transaction's message (type %llu, why %u, wanted %u)", no[i].what, m.words[8],
                          (uint32_t)m.words[1], no[i].why);
            right += ok;
        }
        CHECK(right == sizeof(no) / sizeof(no[0]), "pipe.rects: %u things the pipe has not are each refused by message, type 8, with why", right);
        surface_diff(src, dst, 0, 0, 0, 0, 0, 0, 0xdeadbeef, &outside);
        CHECK(outside == 0, "pipe.rects: and none of them wrote a pixel");
        /* a second plane */
        {
            uint8_t blk[BLOCK_BYTES];
            uint64_t tid = 0;
            uint32_t outs = 1;

            CHECK(IOConnectCallScalarMethod(p->conn, SEL_BEGIN, NULL, 0, &tid, &outs) == KERN_SUCCESS, "pipe.rects: begin");
            memset(blk, 0, sizeof(blk));
            wr64(blk, 0, 3);
            wr32(blk, 0x10, (uint32_t)tid);
            wr32(blk, 0x18, 1);
            wr32(blk, 0x18 + 8, IOSurfaceGetID(src));
            wr32(blk, 0x58, 1);
            wr32(blk, 0x58 + 8, IOSurfaceGetID(small));
            wr64(blk, 0x100, 0xb0ff);
            CHECK(IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk), NULL, NULL) == KERN_SUCCESS && pipe_next(p, &m, 2000) &&
                  msg_is(&m, 0xb0ff, (uint32_t)tid, 8, WHY_PLANE), "pipe.rects: a second plane is refused the same way");
        }
    }
    /* calls that are no transactions at all are refused at the call */
    {
        uint8_t blk[BLOCK_BYTES];
        uint64_t tid = 0;
        uint32_t outs = 1;

        memset(blk, 0, sizeof(blk));
        CHECK(IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk), NULL, NULL) == kIOReturnBadArgument, "pipe.rects: an end without a begin is refused");
        CHECK(IOConnectCallScalarMethod(p->conn, SEL_BEGIN, NULL, 0, &tid, &outs) == KERN_SUCCESS, "pipe.rects: begin");
        CHECK(pipe_submit(p, 1, 1, 1, NULL, NULL, NULL, 0, &bk, &ek) == 0 && bk == kIOReturnBusy, "pipe.rects: a second begin before the end is \"busy\" (%#x)", bk);
        wr32(blk, 0x10, (uint32_t)tid + 5);
        CHECK(IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk), NULL, NULL) == kIOReturnBadArgument, "pipe.rects: an end with another ID is refused");
        CHECK(IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk) - 8, NULL, NULL) == kIOReturnBadArgument, "pipe.rects: a block of another size is refused");
        wr32(blk, 0x10, (uint32_t)tid);
        CHECK(IOConnectCallStructMethod(p->conn, SEL_END, blk, sizeof(blk), NULL, NULL) == KERN_SUCCESS, "pipe.rects: the right end is taken (a transaction that sets nothing)");
        CHECK(pipe_wait(p, (uint32_t)tid, 1, 1000) == KERN_SUCCESS && !pipe_next(p, &m, 100), "pipe.rects: it completes, without a message (it had no token)");
    }
    /* no destination: the transaction says so */
    CHECK(pipe_destination(p, NULL) == KERN_SUCCESS, "pipe.rects: the destination is taken away");
    id = pipe_frame(p, src, 0xa0ff);
    CHECK(id && pipe_next(p, &m, 2000) && msg_is(&m, 0xa0ff, id, 8, WHY_NO_DESTINATION), "pipe.rects: without a destination a transaction fails and says why");
    pipe_close(p);
    CFRelease(src);
    CFRelease(dst);
    CFRelease(small);
    return true;
}

/* --- pipe.wait ------------------------------------------------------------------------------------------------ */

static bool test_wait(io_connect_t arcxe, io_service_t accel)
{
    IOSurfaceRef src = surface_new(256, 256), dst = surface_new(256, 256);
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    uint64_t in[2], err = 0;
    uint32_t outs = 1;

    NEED(src && dst && p, "pipe.wait: surfaces and a client (%#x)", why);
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.wait: the destination is named");
    CHECK(pipe_wait(p, 1, 1, 0) == kIOReturnBadArgument, "pipe.wait: an ID that was never handed out is an error");
    /* a transaction that waits (its surface is marked as the driver marks one the card still writes) */
    in[0] = IOSurfaceGetID(src);
    in[1] = 1;
    CHECK(IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs) == KERN_SUCCESS && err == 0, "pipe.wait: the surface is marked (%llu)", err);
    const uint32_t id = pipe_frame(p, src, 0xc001);
    NEED(id, "pipe.wait: a transaction");
    CHECK(pipe_wait(p, id, 1 | 4, 0) == kIOReturnTimeout, "pipe.wait: polled, it is not active yet");
    CHECK(pipe_wait(p, id, 8, 0) == (kern_return_t)0xe0078005 || pipe_wait(p, id, 8, 0) == (kern_return_t)0xe0078007,
          "pipe.wait: a query says it is queued");
    {
        const double t0 = amt_ms();
        const kern_return_t kr = pipe_wait(p, id, 1, 60);
        const double ms = amt_ms() - t0;

        CHECK(kr == kIOReturnTimeout && ms >= 50 && ms < 400, "pipe.wait: a wait of 60 ms comes back \"not yet\" after about that (%.0f ms, %#x)", ms, kr);
    }
    CHECK(!pipe_next(p, &m, 50), "pipe.wait: no message while it waits");
    in[1] = 0;
    CHECK(IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs) == KERN_SUCCESS && err == 0, "pipe.wait: the mark is taken off");
    CHECK(pipe_wait(p, id, 1, 1000) == KERN_SUCCESS, "pipe.wait: and the wait for \"active\" comes back at once");
    CHECK(pipe_next(p, &m, 1000) && msg_is(&m, 0xc001, id, 1, 0), "pipe.wait: with its message");
    CHECK(pipe_wait(p, id, 8, 0) == (kern_return_t)0xe0078009, "pipe.wait: a query calls it the live one");
    CHECK(pipe_wait(p, id, 2 | 4, 0) == kIOReturnTimeout, "pipe.wait: it is not complete while it is the frame shown");
    const uint32_t id2 = pipe_frame(p, src, 0xc002);
    CHECK(id2 && pipe_next(p, &m, 1000) && pipe_wait(p, id, 2, 500) == KERN_SUCCESS && pipe_wait(p, id, 8, 0) == (kern_return_t)0xe007800a,
          "pipe.wait: after the next frame it is complete, and a query calls it retired");
    /* taking off a mark that is not there */
    CHECK(IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs) == KERN_SUCCESS && err == 2, "pipe.wait: a mark that is not there cannot be taken off (%llu)", err);
    pipe_close(p);
    CFRelease(src);
    CFRelease(dst);
    return true;
}

/* --- pipe.busy ------------------------------------------------------------------------------------------------ */

static bool test_busy(struct amt *t, io_service_t accel, size_t w, size_t h)
{
    IOSurfaceRef src = surface_new(w, h), dst = surface_new(w, h);
    struct pipe_draw d = { nil, nil };
    struct pipe_state s0, s1;
    struct pipe_msg m;
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    const char *work_env = getenv("AMT_PIPE_WORK"), *marks = getenv("ARCXE_METAL_PIPE_MARKS");
    const uint32_t work = work_env ? (uint32_t)atoi(work_env) : 400;
    const bool marked = !(marks && marks[0] == '0' && !marks[1]);

    NEED(src && dst && p, "pipe.busy: surfaces and a client (%#x)", why);
    NEED(pipe_draw_setup(t, &d, src), "pipe.busy: a texture of the device on the surface");
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.busy: the destination is named");
    /* an old frame in the surface */
    id<MTLCommandBuffer> cb = pipe_draw(t, &d, 0x10, 0);
    [cb waitUntilCompleted];
    CHECK(surface_not_picture(src, 0x10) == 0, "pipe.busy: the surface holds an old frame");
    pipe_state(p, &s0);
    /* a new frame that takes the card a while, presented as a compositor presents: when it is scheduled */
    const double t0 = amt_ms();
    cb = pipe_draw(t, &d, 0x20, work);
    [cb waitUntilScheduled];
    const double scheduled = amt_ms() - t0;
    const uint32_t id = pipe_frame(p, src, 0xb5b5);
    const bool got = id && pipe_next(p, &m, 10000);
    const double answered = amt_ms() - t0;
    [cb waitUntilCompleted];
    const double completed = amt_ms() - t0;
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "pipe.busy: the long frame is drawn (%.0f ms)", completed);
    CHECK(got && msg_is(&m, 0xb5b5, id, 1, 0), "pipe.busy: the transaction is answered");
    pipe_state(p, &s1);
    const size_t not_new = surface_not_picture(dst, 0x20), not_old = surface_not_picture(dst, 0x10);
    printf("pipe.busy: scheduled after %.1f ms, the pipe answered after %.1f ms, the card was done after %.1f ms; the pipe waited %u time(s), "
           "gave up %u; the destination: %zu pixels are not the new frame, %zu are not the old (marks %s, work %u)\n",
           scheduled, answered, completed, s1.waited_busy - s0.waited_busy, s1.gave_up_busy - s0.gave_up_busy, not_new, not_old,
           marked ? "on" : "OFF", work);
    if (marked) {
        CHECK(not_new == 0, "pipe.busy: the destination holds the new frame, every pixel (%zu do not)", not_new);
        CHECK(s1.gave_up_busy == s0.gave_up_busy, "pipe.busy: the pipe did not give up waiting");
        if (completed - scheduled > 20)
            CHECK(s1.waited_busy == s0.waited_busy + 1, "pipe.busy: the pipe waited for the card (the frame took %.0f ms after it was scheduled)",
                  completed - scheduled);
        else
            amt_note("pipe.busy: the frame took only %.1f ms after it was scheduled; whether the pipe had to wait is not asserted", completed - scheduled);
    } else {
        /* the control: without the driver's marks the pipe copies what the surface holds when the transaction comes */
        amt_note("pipe.busy: control without marks: %s", not_new ? "the destination does NOT hold the new frame" : "the destination holds the new frame anyway");
    }
    pipe_close(p);
    CFRelease(src);
    CFRelease(dst);
    return true;
}

/* --- pipe.many ------------------------------------------------------------------------------------------------ */

static bool test_many(struct amt *t, io_service_t accel, size_t w, size_t h)
{
    IOSurfaceRef a = surface_new(w, h), b = surface_new(w, h), dst = surface_new(w, h);
    struct pipe_draw da = { nil, nil }, db = { nil, nil };
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    struct pipe_state s;
    const char *n_env = getenv("AMT_PIPE_FRAMES");
    const int n = n_env ? atoi(n_env) : 300;
    int bad_msgs = 0, bad_pixels = 0, lost = 0;
    uint32_t last = 0;

    NEED(a && b && dst && p, "pipe.many: surfaces and a client (%#x)", why);
    NEED(pipe_draw_setup(t, &da, a) && pipe_draw_setup(t, &db, b), "pipe.many: textures on two surfaces");
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.many: the destination is named");
    [pipe_draw(t, &da, 0xa1, 0) waitUntilCompleted];
    [pipe_draw(t, &db, 0xb2, 0) waitUntilCompleted];
    /* presented in turn, one at a time: each message is its own, the IDs count up, and the destination holds the
     * frame that was presented (looked at in sixteen places each time, and whole at the end) */
    const double t0 = amt_ms();
    for (int i = 0; i < n; i++) {
        IOSurfaceRef s_ = i & 1 ? b : a;
        const uint32_t seed = i & 1 ? 0xb2 : 0xa1;
        const uint32_t id = pipe_frame(p, s_, 0x10000 + (uint64_t)i);

        if (!id || !pipe_next(p, &m, 3000)) {
            lost++;
            continue;
        }
        bad_msgs += !msg_is(&m, 0x10000 + (uint64_t)i, id, 1, 0) || id <= last;
        last = id;
        IOSurfaceLock(dst, kIOSurfaceLockReadOnly, NULL);
        for (int k = 0; k < 16; k++) {
            const uint32_t x = (uint32_t)((k * 2654435761u + (uint32_t)i * 40503u) % w), y = (uint32_t)((k * 40503u + (uint32_t)i * 2654435761u) % h);
            uint32_t v;

            memcpy(&v, (const uint8_t *)IOSurfaceGetBaseAddress(dst) + y * IOSurfaceGetBytesPerRow(dst) + x * 4, 4);
            bad_pixels += v != pipe_pixel(x, y, seed);
        }
        IOSurfaceUnlock(dst, kIOSurfaceLockReadOnly, NULL);
    }
    const double ms = amt_ms() - t0;
    CHECK(!lost && !bad_msgs, "pipe.many: %d transactions, each answered by its own message in order (%d lost, %d wrong)", n, lost, bad_msgs);
    CHECK(!bad_pixels, "pipe.many: after each the destination held the frame presented (%d of %d pixels looked at did not)", bad_pixels, n * 16);
    CHECK(surface_not_picture(dst, n & 1 ? 0xa1 : 0xb2) == 0, "pipe.many: and at the end it holds the last one, every pixel");
    printf("pipe.many: %d transactions of %zu x %zu in %.0f ms: %.2f ms each (selector 4, selector 8, the copy, the message)\n", n, w, h, ms, ms / n);
    /* eight at once: as many as the queue holds; the ninth begin is "busy" or finds room, and all are answered in order */
    {
        uint32_t ids[8];
        kern_return_t bk = 0;
        int in_order = 0;

        for (int i = 0; i < 8; i++)
            ids[i] = pipe_frame(p, i & 1 ? b : a, 0x20000 + (uint64_t)i);
        const uint32_t ninth = pipe_submit(p, 0x101, 1, IOSurfaceGetID(a), NULL, NULL, NULL, 0x20008, &bk, NULL);
        for (int i = 0; i < 8; i++)
            in_order += ids[i] && pipe_next(p, &m, 3000) && m.words[0] == 0x20000 + (uint64_t)i && (uint32_t)(m.words[1] >> 32) == ids[i];
        CHECK(in_order == 8, "pipe.many: eight at once are answered in the order they ended (%d of 8)", in_order);
        CHECK(ninth ? pipe_next(p, &m, 3000) && m.words[0] == 0x20008 : bk == kIOReturnBusy, "pipe.many: a ninth is \"busy\" or done (%#x)", bk);
    }
    CHECK(pipe_state(p, &s) && s.failed == 0 && s.dropped == 0 && s.queued == 0 && s.completed == s.ended, "pipe.many: nothing failed, dropped or left over");
    pipe_close(p);
    CFRelease(a);
    CFRelease(b);
    CFRelease(dst);
    return true;
}

/* --- a second process -------------------------------------------------------------------------------------------- */

/* Starts this program again as `pipe.child`: a client of its own that presents `frames` frames of a surface of its
 * own (AMT_PIPE_CHILD=frames[,hold]: with hold it marks its surface first, so that its transactions wait, and says
 * "holding" when eight are queued). Its output comes back through a pipe. */
static pid_t child_start(const char *mode, int *out_fd)
{
    char *argv[64];
    posix_spawn_file_actions_t fa;
    int fds[2], n = 0;
    bool sub = false;
    pid_t pid = 0;

    /* as this process was started (the same bundle, the same switches), but for the one case */
    for (int i = 0; g_amt_argv[i] && n < 60; i++) {
        argv[n++] = g_amt_argv[i];
        if (!strcmp(g_amt_argv[i], "--sub") && g_amt_argv[i + 1]) {
            argv[n++] = "pipe.child";
            sub = true;
            i++;
        }
    }
    if (!sub) {
        argv[n++] = "--sub";
        argv[n++] = "pipe.child";
    }
    argv[n] = NULL;
    if (pipe(fds))
        return 0;
    setenv("AMT_PIPE_CHILD", mode, 1);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    if (posix_spawn(&pid, g_amt_argv[0], &fa, NULL, argv, environ))
        pid = 0;
    posix_spawn_file_actions_destroy(&fa);
    unsetenv("AMT_PIPE_CHILD");
    close(fds[1]);
    *out_fd = fds[0];
    return pid;
}

/* reads the child's output until a line contains `word` (or the output ends, or `ms` are over) */
static bool child_until(int fd, const char *word, int ms, char *all, size_t cap)
{
    const double end = amt_ms() + ms;
    size_t n = strlen(all);

    while (amt_ms() < end) {
        fd_set set;
        struct timeval tv = { 0, 50000 };

        FD_ZERO(&set);
        FD_SET(fd, &set);
        if (select(fd + 1, &set, NULL, NULL, &tv) > 0) {
            const ssize_t got = read(fd, all + n, cap - 1 - n);

            if (got <= 0)
                return strstr(all, word) != NULL;
            n += (size_t)got;
            all[n] = 0;
        }
        if (strstr(all, word))
            return true;
    }
    return false;
}

static bool test_child(io_connect_t arcxe, io_service_t accel)
{
    const char *mode = getenv("AMT_PIPE_CHILD");
    const int frames = mode ? atoi(mode) : 0;
    const bool hold = mode && strstr(mode, ",hold");
    IOSurfaceRef src = surface_new(512, 384), dst = surface_new(512, 384);
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    int good = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!src || !dst || !p || pipe_destination(p, dst) != KERN_SUCCESS) {
        printf("child: no client (%#x)\n", why);
        return false;
    }
    surface_fill(src, 0xc0ffee00 | (uint32_t)(getpid() & 0xff));
    if (hold) {
        uint64_t in[2] = { IOSurfaceGetID(src), 1 }, err = 0;
        uint32_t outs = 1;
        int queued = 0;

        IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs);
        for (int i = 0; i < 8; i++)
            queued += pipe_frame(p, src, 0x30000 + (uint64_t)i) != 0;
        /* one more, begun and never ended */
        IOConnectCallScalarMethod(p->conn, SEL_BEGIN, NULL, 0, in, &outs);
        printf("child: holding %d transactions and one begun\n", queued);
        for (;;)
            pause();                                    /* until it is killed */
    }
    for (int i = 0; i < frames; i++) {
        const uint32_t id = pipe_frame(p, src, 0x40000 + (uint64_t)i);

        good += id && pipe_next(p, &m, 3000) && msg_is(&m, 0x40000 + (uint64_t)i, id, 1, 0);
    }
    printf("child: %d of %d transactions answered; destination %s\n", good, frames,
           surface_diff(src, dst, 0, 0, 0, 0, 512, 384, 0, NULL) == 0 ? "right" : "WRONG");
    CFRelease(src);
    CFRelease(dst);
    return true;
}

/* --- pipe.two ------------------------------------------------------------------------------------------------- */

static bool test_two(io_service_t accel)
{
    IOSurfaceRef sa = surface_new(512, 384), da = surface_new(512, 384), sb = surface_new(512, 384), db = surface_new(512, 384);
    kern_return_t why = 0;
    AMTPipe *a = pipe_open(accel, true, &why), *b = pipe_open(accel, true, &why);
    struct pipe_msg m;
    char out[4096] = "";
    int fd = -1, good_a = 0, good_b = 0, status = 0;

    NEED(sa && da && sb && db && a && b, "pipe.two: surfaces and two clients in this process (%#x)", why);
    surface_fill(sa, 0xaaaa0001);
    surface_fill(sb, 0xbbbb0002);
    CHECK(pipe_destination(a, da) == KERN_SUCCESS && pipe_destination(b, db) == KERN_SUCCESS, "pipe.two: each names its destination");
    /* a third client, in a second process, presenting meanwhile */
    const pid_t pid = child_start("200", &fd);
    CHECK(pid > 0, "pipe.two: a second process is started");
    for (int i = 0; i < 200; i++) {
        const uint32_t ia = pipe_frame(a, sa, 0x50000 + (uint64_t)i), ib = pipe_frame(b, sb, 0x60000 + (uint64_t)i);

        good_a += ia && pipe_next(a, &m, 3000) && msg_is(&m, 0x50000 + (uint64_t)i, ia, 1, 0);
        good_b += ib && pipe_next(b, &m, 3000) && msg_is(&m, 0x60000 + (uint64_t)i, ib, 1, 0);
    }
    CHECK(good_a == 200 && good_b == 200, "pipe.two: 200 transactions of each client, each answered to the client that made it (%d, %d)", good_a, good_b);
    CHECK(surface_diff(sa, da, 0, 0, 0, 0, 512, 384, 0, NULL) == 0 && surface_diff(sb, db, 0, 0, 0, 0, 512, 384, 0, NULL) == 0,
          "pipe.two: each destination holds its own client's frame");
    if (pid > 0) {
        const bool done = child_until(fd, "transactions answered", 20000, out, sizeof(out));

        waitpid(pid, &status, 0);
        CHECK(done && strstr(out, "child: 200 of 200 transactions answered; destination right") && WIFEXITED(status),
              "pipe.two: the second process's 200 were answered too, and its destination is right (%s)", out[0] ? out : "no output");
    }
    if (fd >= 0)
        close(fd);
    /* as many clients as the pipe takes, and one more */
    {
        AMTPipe *c = pipe_open(accel, false, &why), *d = pipe_open(accel, false, &why);
        kern_return_t fifth = 0;
        AMTPipe *e = pipe_open(accel, false, &fifth);

        CHECK(c && d && !e && fifth == kIOReturnBusy, "pipe.two: four clients are taken, a fifth is \"busy\" (%#x)", fifth);
        pipe_close(c);
        e = pipe_open(accel, false, &fifth);
        CHECK(e != nil, "pipe.two: and when one has closed there is room again");
        pipe_close(d);
        pipe_close(e);
    }
    pipe_close(a);
    pipe_close(b);
    CFRelease(sa); CFRelease(da); CFRelease(sb); CFRelease(db);
    return true;
}

/* --- pipe.kill ------------------------------------------------------------------------------------------------ */

static bool test_kill(io_service_t accel)
{
    IOSurfaceRef src = surface_new(512, 384), dst = surface_new(512, 384);
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    char out[4096] = "";
    int fd = -1, status = 0, good = 0;

    NEED(src && dst && p, "pipe.kill: surfaces and a client (%#x)", why);
    surface_fill(src, 0x12345678);
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.kill: the destination is named");
    for (int round = 0; round < 3; round++) {
        const pid_t pid = child_start("0,hold", &fd);
        const bool holding = pid > 0 && child_until(fd, "holding", 20000, out, sizeof(out));

        CHECK(holding && strstr(out, "holding 8 transactions"), "pipe.kill: a second process has eight transactions waiting and one begun (%s)",
              out[0] ? out : "no output");
        /* this client goes on meanwhile */
        const uint32_t id = pipe_frame(p, src, 0x70000 + (uint64_t)round);
        good += id && pipe_next(p, &m, 3000) && msg_is(&m, 0x70000 + (uint64_t)round, id, 1, 0);
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "pipe.kill: it is killed in the middle");
        }
        close(fd);
        out[0] = 0;
        /* and after */
        const uint32_t id2 = pipe_frame(p, src, 0x71000 + (uint64_t)round);
        good += id2 && pipe_next(p, &m, 3000) && msg_is(&m, 0x71000 + (uint64_t)round, id2, 1, 0);
    }
    CHECK(good == 6, "pipe.kill: this process's transactions were answered throughout (%d of 6)", good);
    CHECK(surface_diff(src, dst, 0, 0, 0, 0, 512, 384, 0, NULL) == 0, "pipe.kill: and its destination is right");
    /* the dead processes' clients are gone: there is room for three more */
    {
        AMTPipe *a = pipe_open(accel, false, &why), *b = pipe_open(accel, false, &why), *c = pipe_open(accel, false, &why);

        CHECK(a && b && c, "pipe.kill: the killed processes' clients were closed (three more can be opened: %#x)", why);
        pipe_close(a);
        pipe_close(b);
        pipe_close(c);
    }
    CHECK(!pipe_next(p, &m, 300), "pipe.kill: no message of a dead process's transactions reached this one");
    pipe_close(p);
    CFRelease(src);
    CFRelease(dst);
    return true;
}

/* --- pipe.freed ----------------------------------------------------------------------------------------------- */

static bool test_freed(io_connect_t arcxe, io_service_t accel)
{
    IOSurfaceRef dst = surface_new(256, 256), keep = surface_new(256, 256);
    kern_return_t why = 0;
    AMTPipe *p = pipe_open(accel, true, &why);
    struct pipe_msg m;
    uint64_t in[2], err = 0;
    uint32_t outs = 1;

    NEED(dst && keep && p, "pipe.freed: surfaces and a client (%#x)", why);
    surface_fill(dst, 0x0badf00d);
    surface_fill(keep, 0x600d600d);
    CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.freed: the destination is named");
    for (int i = 0; i < 20; i++) {
        /* freed between the begin and the end */
        IOSurfaceRef gone = surface_new(256, 256);
        const uint32_t sid = IOSurfaceGetID(gone);
        const float whole[4] = { 0, 0, 256, 256 };

        surface_fill(gone, 0x11110000 + (uint32_t)i);
        CFRelease(gone);
        const uint32_t id = pipe_submit(p, 0x101, 1, sid, whole, whole, NULL, 0x80000 + (uint64_t)i, NULL, NULL);
        const bool got = id && pipe_next(p, &m, 3000);

        if (!got || !msg_is(&m, 0x80000 + (uint64_t)i, id, 8, WHY_NO_SURFACE))
            amt_check(0, "pipe.freed: a transaction of a freed surface fails with \"no surface\" (type %llu, why %u)", m.words[8], (uint32_t)m.words[1]);
        /* freed between the end and the pipe's work: the transaction waits for a mark, the surface goes, the mark goes */
        gone = surface_new(256, 256);
        in[0] = IOSurfaceGetID(gone);
        in[1] = 1;
        IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs);
        const uint32_t id2 = pipe_submit(p, 0x101, 1, IOSurfaceGetID(gone), whole, whole, NULL, 0x81000 + (uint64_t)i, NULL, NULL);
        CFRelease(gone);
        in[1] = 0;
        IOConnectCallScalarMethod(arcxe, DOOR_MARK, in, 2, &err, &outs);
        const bool got2 = id2 && pipe_next(p, &m, 3000);
        if (!got2 || !msg_is(&m, 0x81000 + (uint64_t)i, id2, 8, WHY_NO_SURFACE))
            amt_check(0, "pipe.freed: one freed while its transaction waited fails the same way (type %llu, why %u)", m.words[8], (uint32_t)m.words[1]);
    }
    CHECK(true, "pipe.freed: 40 transactions whose surface was freed before they ended, or while they waited: each answered, type 8, \"no surface\"");
    {
        size_t outside = 0;

        surface_diff(keep, dst, 0, 0, 0, 0, 0, 0, 0x0badf00d, &outside);
        CHECK(outside == 0, "pipe.freed: nothing was written to the destination");
    }
    /* the destination freed: the transaction says so; and the pipe goes on with a new one */
    {
        const uint32_t dsid = IOSurfaceGetID(dst);

        (void)dsid;
        CFRelease(dst);
        const uint32_t id = pipe_frame(p, keep, 0x82000);
        CHECK(id && pipe_next(p, &m, 3000) && msg_is(&m, 0x82000, id, 8, WHY_NO_DESTINATION), "pipe.freed: with the destination freed a transaction fails and says why");
        dst = surface_new(256, 256);
        CHECK(pipe_destination(p, dst) == KERN_SUCCESS, "pipe.freed: a new destination is named");
        const uint32_t id2 = pipe_frame(p, keep, 0x82001);
        CHECK(id2 && pipe_next(p, &m, 3000) && msg_is(&m, 0x82001, id2, 1, 0) && surface_diff(keep, dst, 0, 0, 0, 0, 256, 256, 0, NULL) == 0,
              "pipe.freed: and the pipe goes on: the next frame is copied");
    }
    pipe_close(p);
    CFRelease(dst);
    CFRelease(keep);
    return true;
}

/* --- the part --------------------------------------------------------------------------------------------------- */

bool amt_part_pipe(struct amt *t)
{
    io_service_t accel = pipe_service("ArcXeAccelerator"), agdc = pipe_service("ArcXeGraphicsDeviceControl"), drv = pipe_service("ArcXe");
    io_connect_t arcxe = IO_OBJECT_NULL;
    const char *size = getenv("AMT_PIPE_SIZE");
    size_t w = 2560, h = 1440;

    if (size)
        sscanf(size, "%zux%zu", &w, &h);
    if (getenv("AMT_PIPE_CHILD")) {
        /* the second process of pipe.two and pipe.kill: no checks of its own, only what it prints */
        if (drv)
            IOServiceOpen(drv, mach_task_self(), ARCXE_CLIENT_TYPE, &arcxe);
        return accel ? test_child(arcxe, accel) : false;
    }
    /* what a run in this stage may find instead of a pipe, said in one line each (tests/metal/run_pipe.sh asks) */
    if (amt_want("pipe.open")) {
        io_connect_t c = IO_OBJECT_NULL;
        const kern_return_t kr = accel ? IOServiceOpen(accel, mach_task_self(), PIPE_TYPE, &c) : kIOReturnNoDevice;

        printf("pipe.open: uid %d, accelerator %s, AGDC object %s, IOServiceOpen type 4: %#x\n", (int)geteuid(), accel ? "there" : "not there",
               agdc ? "there" : "not there", kr);
        if (c)
            IOServiceClose(c);
        if (g_amt_filter && !strcmp(g_amt_filter, "pipe.open"))
            return true;
    }
    NEED(geteuid() == 0, "pipe: run as root (the pipe's client and the door are root's in this stage)");
    NEED(drv && accel && agdc, "pipe: the ArcXe service%s, its accelerator%s and its AGDC object%s are in the registry", drv ? "" : " (NOT)",
         accel ? "" : " (NOT)", agdc ? "" : " (NOT)");
    NEED(IOServiceOpen(drv, mach_task_self(), ARCXE_CLIENT_TYPE, &arcxe) == KERN_SUCCESS, "pipe: a connection to the driver for the door");
    if (amt_want("pipe.map"))
        test_map(arcxe, accel, agdc);
    if (amt_want("pipe.frame"))
        test_frame(t, accel, w, h);
    if (amt_want("pipe.rects"))
        test_rects(accel);
    if (amt_want("pipe.wait"))
        test_wait(arcxe, accel);
    if (amt_want("pipe.busy"))
        test_busy(t, accel, w, h);
    if (amt_want("pipe.many"))
        test_many(t, accel, w, h);
    if (amt_want("pipe.two"))
        test_two(accel);
    if (amt_want("pipe.kill"))
        test_kill(accel);
    if (amt_want("pipe.freed"))
        test_freed(arcxe, accel);
    IOServiceClose(arcxe);
    IOObjectRelease(accel);
    IOObjectRelease(agdc);
    IOObjectRelease(drv);
    return true;
}
