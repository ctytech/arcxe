/* SPDX-License-Identifier: MIT */
/*
 * Hot-plug: what a look at the card's hot-plug pins means for the driver's heads (ArcXe 0.20.0). Plain C, no
 * kernel headers: ArcXe.cpp looks at the pins (arcxe_core_display_hotplug_look), asks this file, and does what it
 * says; the host model (tests/host/test_display.h) runs the same code.
 *
 * The driver takes no display interrupt. It looks, every ARCXE_HOTPLUG_LOOK_MS, at three things the card keeps for
 * each port: where the pin is now, and whether it latched a long or a short pulse since the last look. From those
 * and from what each head shows, one of four things follows for a head:
 *
 *   GONE   the monitor a head shows was unplugged: its pin was low at ARCXE_HOTPLUG_GONE_LOOKS looks in a row, a
 *          second. (Less is not enough: a monitor that wants to be read anew, or one that is waking, takes its
 *          pin away for a moment.) The head goes dark and macOS is told that the display is disconnected.
 *   READ   the pin of a head's monitor was away for a moment and is back (seen low at fewer looks, or a long pulse
 *          latched with the pin up): the port is read anew. The same monitor: its link is checked. Another one:
 *          the head's monitor is gone, and the new one comes at a later look.
 *   LINK   a short pulse: the monitor asks to be looked at. Its link is checked and trained anew if it lost it.
 *   COME   a monitor on a port no head shows, its pin up at ARCXE_HOTPLUG_COME_LOOKS looks in a row, and a head
 *          that shows nothing: that head lights it and macOS is told that a display is connected. A head takes
 *          the port it showed last if that one has a monitor again (the same macOS display comes back), else the
 *          lowest free one, a "late" one (an HDMI port) only when no other is free. A monitor that could not be
 *          lit is tried again only after a wait that doubles.
 *
 * Only a head that is usable takes part: one whose framebuffer driver can be told (ArcXe.cpp says which).
 *
 * One thing macOS does not survive: having no display at all. With the last one gone, CoreDisplay puts a virtual
 * display in its place and SkyLight aborts WindowServer over it ("Incoherent display update!", macOS 26.7.3, seen
 * when two cables were pulled within a second). So the last display macOS has is never taken away
 * (arcxe_hotplug_is_last): its head goes dark like any other, and its framebuffer driver is told nothing until
 * another head shows a monitor, or until the monitor is back.
 */
#ifndef ARCXE_HOTPLUG_H
#define ARCXE_HOTPLUG_H

#include <stdint.h>
#include <string.h>

#define ARCXE_HOTPLUG_PORTS         5
#define ARCXE_HOTPLUG_HEADS         3           /* as ArcXe has (ArcXe.cpp checks) */
#define ARCXE_HOTPLUG_LOOK_MS       250u
#define ARCXE_HOTPLUG_GONE_LOOKS    4u          /* a second: monitors take their pin away for less to be read anew */
#define ARCXE_HOTPLUG_COME_LOOKS    2u
#define ARCXE_HOTPLUG_RETRY_LOOKS   20u         /* 5 s; doubled at each failure in a row ... */
#define ARCXE_HOTPLUG_RETRY_MOST    128u        /* ... up to this many times that (ten minutes) */
#define ARCXE_HOTPLUG_RELIGHT_BURST 3u          /* a head's link is trained anew this often ... */
#define ARCXE_HOTPLUG_RELIGHT_LOOKS 120u        /* ... within this many looks (30 s) of the last time, and no more */

enum arcxe_hotplug_do {
    ARCXE_HOTPLUG_NOTHING = 0,
    ARCXE_HOTPLUG_GONE,
    ARCXE_HOTPLUG_READ,
    ARCXE_HOTPLUG_LINK,
    ARCXE_HOTPLUG_COME,
};

struct arcxe_hotplug_head {         /* in: a head as it is now */
    int usable;                     /* its framebuffer driver can be told of a monitor coming and going */
    int lit;                        /* it shows a monitor (and, if usable, macOS has that display) */
    uint32_t port;                  /* ... on this port. A head that is lit and not usable is left alone, and so
                                       is its port: no other head is sent there */
};

struct arcxe_hotplug_step {         /* out: what to do for each head; for COME, on which port */
    int todo[ARCXE_HOTPLUG_HEADS];
    uint32_t port[ARCXE_HOTPLUG_HEADS];
};

struct arcxe_hotplug {
    uint8_t low[ARCXE_HOTPLUG_PORTS];       /* looks in a row that found a shown port's pin low */
    uint8_t high[ARCXE_HOTPLUG_PORTS];      /* looks in a row that found a port's pin up */
    uint16_t wait[ARCXE_HOTPLUG_PORTS];     /* looks until a monitor that could not be lit is tried again */
    uint16_t backoff[ARCXE_HOTPLUG_PORTS];  /* the wait it was last given */
    uint8_t home[ARCXE_HOTPLUG_HEADS];      /* 1 + the port a head showed last (0: none yet) */
    uint8_t again[ARCXE_HOTPLUG_HEADS];     /* the head's monitor is to be read at the next look whatever the pins say */
    uint8_t burst[ARCXE_HOTPLUG_HEADS];     /* how often its link was trained anew lately */
    uint8_t refused[ARCXE_HOTPLUG_HEADS];   /* ... and that one more was wanted and not allowed */
    uint16_t cool[ARCXE_HOTPLUG_HEADS];     /* looks until that count is forgotten */
    uint32_t held;                          /* ports whose pin is taken for low, by hand (the sysctl's "unplug") */
    uint32_t late;                          /* ports a head takes only when no other is free (HDMI-only ports:
                                               DisplayPort before HDMI, as at boot); the caller's to keep up to date */
    uint32_t looks, gone, read, link, come; /* how often each was decided */
};

/*
 * One look. `live`, `pulse_long` and `pulse_short` are a bit per port, as the card gave them. `now` makes one look
 * enough for GONE and COME (a look asked for by hand). What is decided is in *out; the caller does it and says
 * what came of it with the calls below.
 */
static inline void arcxe_hotplug_decide(struct arcxe_hotplug *s, uint32_t live, uint32_t pulse_long, uint32_t pulse_short,
                                        const struct arcxe_hotplug_head *heads, int now, struct arcxe_hotplug_step *out)
{
    const uint32_t gone_looks = now ? 1u : ARCXE_HOTPLUG_GONE_LOOKS, come_looks = now ? 1u : ARCXE_HOTPLUG_COME_LOOKS;
    uint32_t shown = 0, taken = 0, p;
    unsigned int h, pass;

    memset(out, 0, sizeof(*out));
    s->looks++;
    live &= ~s->held;
    for (h = 0; h < ARCXE_HOTPLUG_HEADS; h++) {
        if (!heads[h].lit || heads[h].port >= ARCXE_HOTPLUG_PORTS)
            continue;
        taken |= 1u << heads[h].port;
        if (heads[h].usable)
            shown |= 1u << heads[h].port;
    }
    for (p = 0; p < ARCXE_HOTPLUG_PORTS; p++) {
        const int up = (live >> p) & 1;

        if (up) {
            if (s->high[p] < 255)
                s->high[p]++;
        } else {
            s->high[p] = 0;
            s->wait[p] = s->backoff[p] = 0;     /* (what could not be lit is gone: the next one is another try) */
        }
        if (!((shown >> p) & 1))
            s->low[p] = 0;
        else if (!up && s->low[p] < 255)
            s->low[p]++;
        if (s->wait[p])
            s->wait[p]--;
    }
    for (h = 0; h < ARCXE_HOTPLUG_HEADS; h++) {
        if (s->cool[h] && !--s->cool[h]) {
            /* (a link that was left lost meanwhile is looked at again now) */
            if (s->refused[h])
                s->again[h] = 1;
            s->burst[h] = s->refused[h] = 0;
        }
        if (!heads[h].usable || !heads[h].lit || heads[h].port >= ARCXE_HOTPLUG_PORTS)
            continue;
        p = heads[h].port;
        if (!((live >> p) & 1)) {
            if (s->low[p] >= gone_looks) {
                out->todo[h] = ARCXE_HOTPLUG_GONE;
                s->low[p] = 0;
                s->again[h] = 0;
                s->gone++;
            }
        } else if (s->low[p] || ((pulse_long >> p) & 1) || s->again[h]) {
            out->todo[h] = ARCXE_HOTPLUG_READ;
            s->low[p] = 0;
            s->again[h] = 0;
            s->read++;
        } else if ((pulse_short >> p) & 1) {
            out->todo[h] = ARCXE_HOTPLUG_LINK;
            s->link++;
        }
    }
    /* heads that show nothing: first each one's own last port, then the lowest port that is left, the late ones
     * last */
    for (pass = 0; pass < 3; pass++) {
        for (h = 0; h < ARCXE_HOTPLUG_HEADS; h++) {
            if (!heads[h].usable || heads[h].lit || out->todo[h] != ARCXE_HOTPLUG_NOTHING)
                continue;
            for (p = 0; p < ARCXE_HOTPLUG_PORTS; p++) {
                /* (a look by hand does not wait out a failure: nobody counts looks for it) */
                if (!((live >> p) & 1) || ((taken >> p) & 1) || s->high[p] < come_looks || (s->wait[p] && !now))
                    continue;
                if (pass == 0 && s->home[h] != p + 1)
                    continue;
                if (pass == 1 && ((s->late >> p) & 1))
                    continue;
                out->todo[h] = ARCXE_HOTPLUG_COME;
                out->port[h] = p;
                taken |= 1u << p;
                s->come++;
                break;
            }
        }
    }
}

/*
 * Is `head` the only one that shows a monitor macOS has? Then its monitor going must not be told to macOS, which
 * would be left with no display.
 */
static inline int arcxe_hotplug_is_last(const struct arcxe_hotplug_head *heads, unsigned int head)
{
    unsigned int h;

    for (h = 0; h < ARCXE_HOTPLUG_HEADS; h++)
        if (h != head && heads[h].usable && heads[h].lit)
            return 0;
    return 1;
}

/* A head shows a monitor on that port now (at boot, or after COME): where it comes back to. */
static inline void arcxe_hotplug_lit(struct arcxe_hotplug *s, unsigned int head, uint32_t port)
{
    if (head >= ARCXE_HOTPLUG_HEADS || port >= ARCXE_HOTPLUG_PORTS)
        return;
    s->home[head] = (uint8_t)(port + 1);
    s->again[head] = 0;
    s->wait[port] = s->backoff[port] = 0;
}

/* What is on that port could not be lit: not tried again before a wait, twice as long each time in a row. It is
 * tried at once when the pin has been down in between (another monitor, or the same one plugged in again). */
static inline void arcxe_hotplug_failed(struct arcxe_hotplug *s, uint32_t port)
{
    uint32_t next;

    if (port >= ARCXE_HOTPLUG_PORTS)
        return;
    next = s->backoff[port] ? (uint32_t)s->backoff[port] * 2u : ARCXE_HOTPLUG_RETRY_LOOKS;
    if (next > ARCXE_HOTPLUG_RETRY_LOOKS * ARCXE_HOTPLUG_RETRY_MOST)
        next = ARCXE_HOTPLUG_RETRY_LOOKS * ARCXE_HOTPLUG_RETRY_MOST;
    s->backoff[port] = (uint16_t)next;
    s->wait[port] = (uint16_t)next;
}

/* A head's monitor did not answer when it was read: it is read again at the next look. */
static inline void arcxe_hotplug_read_again(struct arcxe_hotplug *s, unsigned int head)
{
    if (head < ARCXE_HOTPLUG_HEADS)
        s->again[head] = 1;
}

/* May a head's link be trained anew now? Counts it if so. A monitor that reports its link lost again and again is
 * left as it is after ARCXE_HOTPLUG_RELIGHT_BURST times; when that count is forgotten, ARCXE_HOTPLUG_RELIGHT_LOOKS
 * looks after the last time, the head's monitor is read again (and its link trained if it is still lost). */
static inline int arcxe_hotplug_may_relight(struct arcxe_hotplug *s, unsigned int head)
{
    if (head >= ARCXE_HOTPLUG_HEADS)
        return 0;
    if (s->burst[head] >= ARCXE_HOTPLUG_RELIGHT_BURST) {
        s->refused[head] = 1;
        return 0;
    }
    s->burst[head]++;
    s->cool[head] = ARCXE_HOTPLUG_RELIGHT_LOOKS;
    return 1;
}

/* By hand: a port's pin is taken for low (as if its cable were pulled) until arcxe_hotplug_release. */
static inline void arcxe_hotplug_hold(struct arcxe_hotplug *s, uint32_t port)
{
    if (port < ARCXE_HOTPLUG_PORTS)
        s->held |= 1u << port;
}

static inline void arcxe_hotplug_release(struct arcxe_hotplug *s)
{
    s->held = 0;
}

#endif
