/* SPDX-License-Identifier: MIT */
/*
 * The one-shot boot experiment's session (kexts/ArcXe/arcxe_boot.h): who it belongs to, who is admitted to which
 * part, and which close is the process's end. Included by test_core.c.
 */

#include "arcxe_boot.h"

#define WS_TASK   0xffffff8012340000ull
#define WS_PID    205
#define WS2_TASK  0xffffff8056780000ull
#define WS2_PID   412

static void test_boot_session(void)
{
    struct arcxe_boot b;
    int i;

    memset(&b, 0, sizeof(b));
    /* no marks consumed at this boot: no part of anything is admitted, and nothing is counted */
    for (i = 0; i < ARCXE_BOOT_PARTS; i++)
        CHECK(arcxe_boot_admit(&b, (enum arcxe_boot_part)i, WS_TASK, WS_PID, 1) == ARCXE_BOOT_NO_SESSION);
    CHECK(!b.bound && b.refused[0] == 0 && b.refused[2] == 0);
    CHECK(!arcxe_boot_owns(&b, WS_TASK, WS_PID));
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0));
    CHECK(!arcxe_boot_end(&b));

    /* the grant without the pipe: the pipe's parts are not in the session */
    arcxe_boot_start(&b, 1, 0);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_NOT_IN_SESSION);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_NOT_IN_SESSION);
    CHECK(!b.bound);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(b.bound && b.granted && b.task == WS_TASK && b.pid == WS_PID);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_GRANT_GIVEN);
    /* the pipe without the grant: no device for anybody */
    arcxe_boot_start(&b, 0, 1);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_NOT_IN_SESSION);
    CHECK(!b.bound && b.refused[ARCXE_BOOT_GRANT] == 1);

    /* the whole experiment: only a process named WindowServer can be bound, and only with a task and a pid */
    arcxe_boot_start(&b, 1, 1);
    CHECK(b.refused[ARCXE_BOOT_GRANT] == 0);         /* a new session starts its counts anew */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, 0xffffff80aaaa0000ull, 150, 0) == ARCXE_BOOT_NOT_WINDOWSERVER);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, 0, WS_PID, 1) == ARCXE_BOOT_NOT_WINDOWSERVER);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS_TASK, 0, 1) == ARCXE_BOOT_NOT_WINDOWSERVER);
    CHECK(!b.bound && b.refused[ARCXE_BOOT_AGDC_CLIENT] == 3);
    /* a check alone binds nothing */
    CHECK(arcxe_boot_check(&b, ARCXE_BOOT_AGDC_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT && !b.bound);
    /* the first WindowServer to arrive (IOPresentment's map, before Metal is asked) is bound */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(b.bound && arcxe_boot_owns(&b, WS_TASK, WS_PID) && !b.granted);
    /* ... and then admitted to every part, more than once to the clients, once to the grant */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_GRANT_GIVEN);
    CHECK(b.admitted[ARCXE_BOOT_AGDC_CLIENT] == 2 && b.admitted[ARCXE_BOOT_PIPE_CLIENT] == 2 &&
          b.admitted[ARCXE_BOOT_GRANT] == 1);
    /* nobody else: another WindowServer, the same pid with another task (a reused address is not enough either
     * way round), or another process of any name */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS2_TASK, WS2_PID, 1) == ARCXE_BOOT_OTHER_PROCESS);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS2_TASK, WS_PID, 1) == ARCXE_BOOT_OTHER_PROCESS);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS2_PID, 1) == ARCXE_BOOT_OTHER_PROCESS);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, 0xffffff80aaaa0000ull, 150, 0) == ARCXE_BOOT_OTHER_PROCESS);
    CHECK(!arcxe_boot_owns(&b, WS2_TASK, WS_PID) && !arcxe_boot_owns(&b, WS_TASK, WS2_PID));

    /* closes that are not the process's end: an ordinary close of the grant's connection (the process lives),
     * a close the process asked for while exiting is still not "died", a reported death while the process
     * lives (a dropped send right), and any close of another process's connection */
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 0, 1));
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 0, 0));
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 1));
    CHECK(!arcxe_boot_holder_closed(&b, WS2_TASK, WS2_PID, 1, 0));
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS2_PID, 1, 0));
    CHECK(!b.over && b.holder_closes == 3 && b.holder_exits == 0 && arcxe_boot_owns(&b, WS_TASK, WS_PID));
    /* the process died: the session is over, once */
    CHECK(arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0));
    CHECK(b.over && b.holder_exits == 1 && !arcxe_boot_owns(&b, WS_TASK, WS_PID));
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0) && b.holder_exits == 1);
    CHECK(!arcxe_boot_end(&b));                       /* already over: nothing more to end */
    /* the WindowServer launchd starts next is admitted to nothing: no AGDC client, no pipe, no device */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_AGDC_CLIENT, WS2_TASK, WS2_PID, 1) == ARCXE_BOOT_OVER);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS2_TASK, WS2_PID, 1) == ARCXE_BOOT_OVER);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS2_TASK, WS2_PID, 1) == ARCXE_BOOT_OVER);
    /* ... nor the old one, should a late call of it arrive */
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_OVER);

    /* withdrawn by root (or a bring-up, or the driver's stop) while WindowServer lives: over as well, and a
     * later death of the holder changes nothing */
    arcxe_boot_start(&b, 1, 1);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_end(&b) && b.over && b.ends == 1);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_PIPE_CLIENT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_OVER);
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0) && b.holder_exits == 0);

    /* the grant first (no pipe asked for), the holder's death ends it */
    arcxe_boot_start(&b, 1, 0);
    CHECK(arcxe_boot_admit(&b, ARCXE_BOOT_GRANT, WS_TASK, WS_PID, 1) == ARCXE_BOOT_ADMIT);
    CHECK(arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0) && b.over);
    /* a session in which nobody was ever bound is ended by nobody's close */
    arcxe_boot_start(&b, 1, 1);
    CHECK(!arcxe_boot_holder_closed(&b, WS_TASK, WS_PID, 1, 0) && !b.over);
    CHECK(arcxe_boot_admit(&b, (enum arcxe_boot_part)ARCXE_BOOT_PARTS, WS_TASK, WS_PID, 1) == ARCXE_BOOT_NO_SESSION);
    for (i = 0; i <= ARCXE_BOOT_GRANT_GIVEN; i++)
        CHECK(arcxe_boot_words((enum arcxe_boot_answer)i)[0] != '?');
}

#undef WS_TASK
#undef WS_PID
#undef WS2_TASK
#undef WS2_PID
