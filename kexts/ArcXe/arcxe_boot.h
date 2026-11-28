/* SPDX-License-Identifier: MIT */
/*
 * The one-shot boot experiment's session: which WindowServer it belongs to, what that process may take part in,
 * and when it is over. Plain C, no kernel headers: ArcXe.cpp does with IOKit what this file decides, and the host
 * model (tests/host/test_boot.h) runs the same code.
 *
 * The marks metal-at-boot=1, windowserver-at-boot=1 and pipe-at-boot=1 are removed from /Library/ArcXe/config
 * and forced to disk before anything is published (ArcXe.cpp, bringUp). What they allow lives only in kernel
 * memory, as this session, for this boot:
 *
 *   - It belongs to one process: the first WindowServer that reaches any part of it (the AGDC object's client,
 *     which IOPresentment opens while CoreDisplay starts; the display pipe's client, IOServiceOpen type 4 on the
 *     accelerator; or the Metal device grant, ARCXE_DOOR_WS_ONCE). That process is bound by its task and its pid
 *     together, so neither a reused task address nor a reused pid is taken for it.
 *   - Once bound, only that task is admitted, to each part; the grant is given once.
 *   - Once that process has gone, nobody is admitted any more, and the caller withdraws what the session made
 *     (the AGDC object, the framebuffer mapping, the accelerator). The WindowServer that launchd starts next then
 *     finds no AGDC client it may open (no map, no display pipe) and no grant (no device): the ordinary software
 *     path, which is what this machine runs without the driver.
 *
 * A connection's close is not the process's end. ANV opens and closes connections of its own; a connection the
 * sandbox refuses is created and closed by IOKit at once; a withdrawal closes every client. None of those may end
 * the session (in 0.13.1 they did, and a live WindowServer lost its device). The bundle keeps the one connection
 * that consumed the grant open for the process's whole life (metal/ArcXeMTLDriver.m, g_windowserver_grant), so
 * only that connection's end can stand for the process's, and only when IOKit reports that it died (its last send
 * right went away, as at the process's exit) and the process is gone or exiting.
 */
#ifndef ARCXE_BOOT_H
#define ARCXE_BOOT_H

#include <stdint.h>

enum arcxe_boot_part {
    ARCXE_BOOT_AGDC_CLIENT = 0,     /* Apple's AGDC user client on the session's AGDC object */
    ARCXE_BOOT_PIPE_CLIENT,         /* the display pipe's client on the accelerator */
    ARCXE_BOOT_GRANT,               /* the one Metal device */
    ARCXE_BOOT_PARTS
};

enum arcxe_boot_answer {
    ARCXE_BOOT_ADMIT = 0,
    ARCXE_BOOT_NO_SESSION,          /* no marks were consumed at this boot */
    ARCXE_BOOT_NOT_IN_SESSION,      /* the marks did not ask for this part */
    ARCXE_BOOT_NOT_WINDOWSERVER,    /* only a process named WindowServer may be bound */
    ARCXE_BOOT_OTHER_PROCESS,       /* the session belongs to another process */
    ARCXE_BOOT_OVER,                /* its process has gone, or the session was withdrawn */
    ARCXE_BOOT_GRANT_GIVEN,         /* the one grant has been given already */
};

struct arcxe_boot {
    int active;                     /* marks were consumed at this boot */
    int grant;                      /* windowserver-at-boot=1 */
    int pipe;                       /* pipe-at-boot=1 */
    int over;                       /* nothing is admitted any more */
    int granted;                    /* the grant has been given */
    int bound;
    uint64_t task;                  /* the bound process's task: compared only, never dereferenced */
    int pid;                        /* ... and its pid */
    uint32_t admitted[ARCXE_BOOT_PARTS], refused[ARCXE_BOOT_PARTS];
    uint32_t holder_closes, holder_exits, ends;
};

/* The marks were consumed: a session for this boot. grant and pipe: what they asked for besides the service. */
static inline void arcxe_boot_start(struct arcxe_boot *b, int grant, int pipe)
{
    uint32_t i;

    b->active = 1;
    b->grant = grant != 0;
    b->pipe = pipe != 0;
    b->over = b->granted = b->bound = 0;
    b->task = 0;
    b->pid = 0;
    for (i = 0; i < ARCXE_BOOT_PARTS; i++)
        b->admitted[i] = b->refused[i] = 0;
    b->holder_closes = b->holder_exits = b->ends = 0;
}

/* Is the bound process this one? */
static inline int arcxe_boot_is(const struct arcxe_boot *b, uint64_t task, int pid)
{
    return b->bound && task && b->task == task && b->pid == pid;
}

/* Would this process be admitted to this part? (Nothing changes: arcxe_boot_admit() takes the step.) */
static inline enum arcxe_boot_answer arcxe_boot_check(const struct arcxe_boot *b, enum arcxe_boot_part part,
                                                      uint64_t task, int pid, int is_windowserver)
{
    if (!b->active || part >= ARCXE_BOOT_PARTS)
        return ARCXE_BOOT_NO_SESSION;
    if ((part == ARCXE_BOOT_GRANT && !b->grant) || (part != ARCXE_BOOT_GRANT && !b->pipe))
        return ARCXE_BOOT_NOT_IN_SESSION;
    if (b->over)
        return ARCXE_BOOT_OVER;
    if (b->bound && !arcxe_boot_is(b, task, pid))
        return ARCXE_BOOT_OTHER_PROCESS;
    if (!b->bound && (!is_windowserver || !task || pid <= 0))
        return ARCXE_BOOT_NOT_WINDOWSERVER;
    if (part == ARCXE_BOOT_GRANT && b->granted)
        return ARCXE_BOOT_GRANT_GIVEN;
    return ARCXE_BOOT_ADMIT;
}

/* Admit this process to this part, binding the session to it if nothing is bound yet. Counts either way. */
static inline enum arcxe_boot_answer arcxe_boot_admit(struct arcxe_boot *b, enum arcxe_boot_part part, uint64_t task,
                                                      int pid, int is_windowserver)
{
    const enum arcxe_boot_answer a = arcxe_boot_check(b, part, task, pid, is_windowserver);

    if (part >= ARCXE_BOOT_PARTS)
        return a;
    if (a != ARCXE_BOOT_ADMIT) {
        if (a != ARCXE_BOOT_NO_SESSION)
            b->refused[part]++;
        return a;
    }
    if (!b->bound) {
        b->bound = 1;
        b->task = task;
        b->pid = pid;
    }
    if (part == ARCXE_BOOT_GRANT)
        b->granted = 1;
    b->admitted[part]++;
    return a;
}

/* Does the session (not over) belong to this process? The pipe's destination and the copy ask this. */
static inline int arcxe_boot_owns(const struct arcxe_boot *b, uint64_t task, int pid)
{
    return b->active && !b->over && arcxe_boot_is(b, task, pid);
}

/*
 * The connection that consumed the grant has closed. died: IOKit reported its last send right gone (clientDied),
 * not a close the process asked for. alive: the process with that pid is there and not exiting. Returns 1 when
 * this is the bound process's end: the session is then over, and the caller withdraws what it made.
 */
static inline int arcxe_boot_holder_closed(struct arcxe_boot *b, uint64_t task, int pid, int died, int alive)
{
    if (!b->active || !arcxe_boot_is(b, task, pid))
        return 0;
    b->holder_closes++;
    if (!died || alive || b->over)
        return 0;
    b->over = 1;
    b->holder_exits++;
    return 1;
}

/* The session is withdrawn (by root, by a bring-up, by the driver's stop): nothing is admitted from now on.
 * Returns 1 if it was going on. */
static inline int arcxe_boot_end(struct arcxe_boot *b)
{
    if (!b->active || b->over)
        return 0;
    b->over = 1;
    b->ends++;
    return 1;
}

static inline const char *arcxe_boot_words(enum arcxe_boot_answer a)
{
    switch (a) {
    case ARCXE_BOOT_ADMIT:              return "admitted";
    case ARCXE_BOOT_NO_SESSION:         return "no boot session";
    case ARCXE_BOOT_NOT_IN_SESSION:     return "not asked for by the boot marks";
    case ARCXE_BOOT_NOT_WINDOWSERVER:   return "not WindowServer";
    case ARCXE_BOOT_OTHER_PROCESS:      return "the session belongs to another process";
    case ARCXE_BOOT_OVER:               return "the session is over";
    case ARCXE_BOOT_GRANT_GIVEN:        return "the grant has been given";
    }
    return "?";
}

#endif
