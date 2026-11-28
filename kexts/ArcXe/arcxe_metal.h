/* SPDX-License-Identifier: MIT */
/*
 * The service Metal looks for, and when it exists. Plain C, no kernel headers: ArcXe.cpp does with IOKit what
 * this file decides, and the host model (tests/host/mock_os.c) does the same with a registry of its own, on
 * which it then runs what Metal's loader does.
 *
 * What Metal does (Metal.framework of macOS 26.6.1, read on an A750 machine; docs/HOW-IT-WORKS.md, section 8):
 * every process that uses Metal asks IOKit for the services of class IOAccelerator, those there are and, by a
 * publish notification, those that appear later. Of each it reads the property MetalPluginName, looks for
 * <name>.bundle in /System/Library/Extensions and then in /Library/GPUBundles, loads it, takes the class the
 * property MetalPluginClassName names, and, if that is a subclass of Metal's own _MTLDevice, makes an object of
 * it with the service's port. That object is the Metal device.
 *
 * So the service is the switch: while it is in the registry, every process that starts Metal, and every one
 * that has, loads the bundle. WindowServer is such a process, and the display of a machine with one card runs
 * on that card. This stage therefore keeps the service out of the registry except on request and for a time:
 *
 *   - the config must say metal=1, and the bring-up that read it must have been asked for by hand
 *     (sysctl debug.arcxe_run=1) and must have ended with the device serving processes. A run at boot never
 *     allows it, whatever the config says;
 *   - root then writes a number of seconds to sysctl debug.arcxe_metal. The service is published and a timer
 *     takes it away when the time is up. Writing again sets the time anew; writing 0 takes it away at once;
 *   - every bring-up, and the driver's stop, take it away and with it the permission.
 *
 * The service is a child of the ArcXe service and has nothing of an accelerator but its class and the two
 * properties: no user client, nothing on the framebuffer. A Metal device talks to the card through
 * ArcXeUserClient, like every other client.
 */
#ifndef ARCXE_METAL_H
#define ARCXE_METAL_H

#include <stdint.h>

#define ARCXE_METAL_CLASS           "ArcXeAccelerator"
#define ARCXE_METAL_SUPERCLASS      "IOAccelerator"         /* what Metal matches: IOServiceMatching("IOAccelerator") */
#define ARCXE_METAL_KEY_PLUGIN      "MetalPluginName"
#define ARCXE_METAL_KEY_CLASS       "MetalPluginClassName"
#define ARCXE_METAL_PLUGIN          "ArcXeMTLDriver"        /* /Library/GPUBundles/ArcXeMTLDriver.bundle */
#define ARCXE_METAL_PLUGIN_CLASS    "ArcXeMTLDevice"
#define ARCXE_METAL_MAX_SECONDS     3600u
#define ARCXE_ACCEL_CLIENT_TYPE     0x41584532u /* "AXE2": ArcXeUserClient on ArcXeAccelerator (WindowServer) */
#define ARCXE_DOOR_WS_ONCE          0x41580012u /* scalar out: 0 if the kernel consumed WindowServer's one-shot mark */

enum arcxe_metal_result {
    ARCXE_METAL_OK = 0,
    ARCXE_METAL_NOT_ALLOWED,        /* the config of the last bring-up had no metal=1 */
    ARCXE_METAL_BOOT_RUN,           /* ... it had, but that bring-up was the boot's own, or there was none */
    ARCXE_METAL_NOT_SERVING,        /* the device does not serve processes */
    ARCXE_METAL_TOO_LONG,           /* more than ARCXE_METAL_MAX_SECONDS */
    ARCXE_METAL_FAILED,             /* the registry did not take the service */
};

struct arcxe_metal {
    int config;                     /* metal=1 in the config the last bring-up read */
    int manual;                     /* that bring-up was asked for by hand */
    int serving;                    /* ... and ended with the device serving processes */
    int published;                  /* the service is in the registry */
    int persistent;                 /* published by a one-shot boot mark: no timer; only a withdrawal ends it */
    uint64_t until_us;              /* when it is taken away, on the caller's clock (0 while persistent) */
    uint32_t publishes, withdrawals, expiries, refused, failed;
};

/* What arcxe_metal_seconds_left() answers for a persistent service: it has no time limit. */
#define ARCXE_METAL_SECONDS_PERSISTENT 0x7fffffffu

/* What the caller does to the registry and to its timer. One caller at a time (the caller's lock). */
struct arcxe_metal_ops {
    int  (*publish)(void *ctx);                     /* put the service in; nonzero if that cannot be done */
    void (*withdraw)(void *ctx);                    /* take it out */
    void (*timer_arm)(void *ctx, uint64_t when_us); /* call arcxe_metal_timer at or after when_us; replaces a time set */
    void (*timer_cancel)(void *ctx);
};

/* The service as both sides make it. */
struct arcxe_metal_service {
    const char *class_name;         /* the service's own class */
    const char *super_name;         /* the class it is a subclass of */
    const char *parent_class;       /* the service it hangs under */
    const char *keys[2];            /* its string properties */
    const char *values[2];
};

static inline void arcxe_metal_describe(struct arcxe_metal_service *s)
{
    s->class_name = ARCXE_METAL_CLASS;
    s->super_name = ARCXE_METAL_SUPERCLASS;
    s->parent_class = "ArcXe";
    s->keys[0] = ARCXE_METAL_KEY_PLUGIN;
    s->values[0] = ARCXE_METAL_PLUGIN;
    s->keys[1] = ARCXE_METAL_KEY_CLASS;
    s->values[1] = ARCXE_METAL_PLUGIN_CLASS;
}

static inline void arcxe_metal_take_away(struct arcxe_metal *m, const struct arcxe_metal_ops *ops, void *ctx)
{
    if (m->published) {
        ops->timer_cancel(ctx);
        ops->withdraw(ctx);
        m->published = 0;
        m->withdrawals++;
    }
    m->persistent = 0;
    m->until_us = 0;
}

/* A bring-up begins, or the driver stops: the service goes, and nothing allows a new one until a bring-up says so. */
static inline void arcxe_metal_reset(struct arcxe_metal *m, const struct arcxe_metal_ops *ops, void *ctx)
{
    arcxe_metal_take_away(m, ops, ctx);
    m->config = m->manual = m->serving = 0;
}

/* A bring-up has ended. It never publishes anything: that takes the request below. */
static inline void arcxe_metal_bringup_done(struct arcxe_metal *m, int manual, int config_metal, int serving)
{
    m->config = config_metal == 1;
    m->manual = manual != 0;
    m->serving = serving != 0;
}

/* Root asked for the service for so many seconds; 0 takes it away. */
static inline enum arcxe_metal_result arcxe_metal_request(struct arcxe_metal *m, const struct arcxe_metal_ops *ops,
                                                          void *ctx, uint32_t seconds, uint64_t now_us)
{
    if (!seconds) {
        arcxe_metal_take_away(m, ops, ctx);
        return ARCXE_METAL_OK;
    }
    if (!m->config || !m->manual || !m->serving || seconds > ARCXE_METAL_MAX_SECONDS || m->persistent) {
        m->refused++;
        return !m->config ? ARCXE_METAL_NOT_ALLOWED : !m->manual ? ARCXE_METAL_BOOT_RUN :
               !m->serving ? ARCXE_METAL_NOT_SERVING : m->persistent ? ARCXE_METAL_BOOT_RUN : ARCXE_METAL_TOO_LONG;
    }
    if (!m->published) {
        if (ops->publish(ctx)) {
            m->failed++;
            return ARCXE_METAL_FAILED;
        }
        m->published = 1;
        m->publishes++;
    }
    m->until_us = now_us + (uint64_t)seconds * 1000000u;
    ops->timer_arm(ctx, m->until_us);
    return ARCXE_METAL_OK;
}

/* A one-shot experiment at boot: publish the bare service without claiming that the card is serving processes. */
static inline enum arcxe_metal_result arcxe_metal_boot_request(struct arcxe_metal *m,
                                                               const struct arcxe_metal_ops *ops, void *ctx,
                                                               uint32_t seconds, uint64_t now_us)
{
    if (!seconds || seconds > ARCXE_METAL_MAX_SECONDS) {
        m->refused++;
        return ARCXE_METAL_TOO_LONG;
    }
    if (!m->published) {
        if (ops->publish(ctx)) {
            m->failed++;
            return ARCXE_METAL_FAILED;
        }
        m->published = 1;
        m->publishes++;
    }
    m->until_us = now_us + (uint64_t)seconds * 1000000u;
    ops->timer_arm(ctx, m->until_us);
    return ARCXE_METAL_OK;
}

/*
 * The one-shot boot experiment's service, for as long as the boot lasts: published without a bring-up, with no
 * timer, so that it cannot disappear under a working desktop. Only arcxe_metal_request(0), arcxe_metal_reset() (a
 * bring-up begins, the driver stops) or the caller's own withdrawal of a boot session take it away. A service that
 * is already there (timed) becomes persistent and its timer is cancelled.
 */
static inline enum arcxe_metal_result arcxe_metal_boot_keep(struct arcxe_metal *m, const struct arcxe_metal_ops *ops,
                                                            void *ctx)
{
    if (!m->published) {
        if (ops->publish(ctx)) {
            m->failed++;
            return ARCXE_METAL_FAILED;
        }
        m->published = 1;
        m->publishes++;
    }
    ops->timer_cancel(ctx);
    m->persistent = 1;
    m->until_us = 0;
    return ARCXE_METAL_OK;
}

/* The timer's time has come. One that was set for an earlier time than now holds is set again. */
static inline void arcxe_metal_timer(struct arcxe_metal *m, const struct arcxe_metal_ops *ops, void *ctx,
                                     uint64_t now_us)
{
    if (!m->published || m->persistent)
        return;
    if (now_us < m->until_us) {
        ops->timer_arm(ctx, m->until_us);
        return;
    }
    ops->withdraw(ctx);
    m->published = 0;
    m->until_us = 0;
    m->withdrawals++;
    m->expiries++;
}

/* Seconds until it is taken away, rounded up; 0 when it is not there. */
static inline uint32_t arcxe_metal_seconds_left(const struct arcxe_metal *m, uint64_t now_us)
{
    if (!m->published)
        return 0;
    if (m->persistent)
        return ARCXE_METAL_SECONDS_PERSISTENT;
    if (now_us >= m->until_us)
        return 1;
    return (uint32_t)((m->until_us - now_us + 999999u) / 1000000u);
}

#endif
