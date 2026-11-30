/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the plain C of the stage in which the bundle first ran inside Apple's processes
 * (docs/HOW-IT-WORKS.md section 9):
 *
 *   arcxe_mtl_gate.h           what the gate decides without touching a file, and how much of a list counts
 *   arcxe_mtl_gate_file.h      the list read from a file: never held up, never believed unless it is the wanted
 *                              owner's own regular file
 *   arcxe_gate_headless        what a device answers to isHeadless, and to whom
 *   axm_events.h               a command buffer's events: the parts in order, what a failed run leaves, the queue's order
 *   axm_surface.h              a surface that ends inside its last page; a surface whose seed has not moved
 *   axm_store.h                the store of translated shaders: what an entry is, and that nothing is believed of a
 *                              file that is cut short, changed, of another key, kind or version, or another's
 *
 * Included by test_core.c after test_metal5.h.
 */
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "arcxe_mtl_gate_file.h"
#include "axm_events.h"
#include "axm_store.h"

static void test_metal_gate_early(void)
{
    enum arcxe_gate_answer a;

    /* decided by the name: no list is needed, whatever the environment says */
    a = ARCXE_GATE_LISTED;
    CHECK(arcxe_gate_early(NULL, NULL, &a) == 1 && a == ARCXE_GATE_NO_NAME);
    a = ARCXE_GATE_LISTED;
    CHECK(arcxe_gate_early("", "1", &a) == 1 && a == ARCXE_GATE_NO_NAME);
    a = ARCXE_GATE_LISTED;
    CHECK(arcxe_gate_early("WindowServer", NULL, &a) == 1 && a == ARCXE_GATE_WINDOWSERVER);
    a = ARCXE_GATE_LISTED;
    CHECK(arcxe_gate_early("WindowServer", "1", &a) == 1 && a == ARCXE_GATE_WINDOWSERVER);
    a = ARCXE_GATE_LISTED;
    CHECK(arcxe_gate_early("WindowServer", "0", &a) == 1 && a == ARCXE_GATE_WINDOWSERVER);
    /* decided by the environment */
    a = ARCXE_GATE_NO_NAME;
    CHECK(arcxe_gate_early("Finder", "1", &a) == 1 && a == ARCXE_GATE_ENV_ON);
    a = ARCXE_GATE_NO_NAME;
    CHECK(arcxe_gate_early("arcxe-metal", "0", &a) == 1 && a == ARCXE_GATE_ENV_OFF);
    /* everything else: the list has to be asked, and the answer is left alone */
    a = ARCXE_GATE_NO_NAME;
    CHECK(arcxe_gate_early("Finder", NULL, &a) == 0 && a == ARCXE_GATE_NO_NAME);
    CHECK(arcxe_gate_early("Finder", "", &a) == 0 && arcxe_gate_early("Finder", "yes", &a) == 0 &&
          arcxe_gate_early("Finder", "10", &a) == 0 && arcxe_gate_early("Finder", "01", &a) == 0);
    /* one letter that is neither 0 nor 1 says nothing either */
    CHECK(arcxe_gate_early("Finder", "2", &a) == 0 && arcxe_gate_early("Finder", "y", &a) == 0 && arcxe_gate_early("Finder", " ", &a) == 0);
    CHECK(arcxe_gate_decide("Finder", "y", "arcxe-metal\n", 12) == ARCXE_GATE_NOT_ASKED);
    CHECK(arcxe_gate_early("WindowServerX", NULL, &a) == 0 && arcxe_gate_early("WindowServe", NULL, &a) == 0 &&
          arcxe_gate_early("windowserver", NULL, &a) == 0);
    /* the whole decision agrees with the early one wherever the early one decides, with any list */
    {
        static const char *const names[] = { NULL, "", "WindowServer", "Finder", "arcxe-metal", "WindowServerX" };
        static const char *const envs[] = { NULL, "", "0", "1", "2", "10" };
        static const char list[] = "WindowServer\nFinder\narcxe-metal\n";

        for (unsigned n = 0; n < sizeof(names) / sizeof(names[0]); n++)
            for (unsigned e = 0; e < sizeof(envs) / sizeof(envs[0]); e++) {
                enum arcxe_gate_answer early = ARCXE_GATE_NOT_ASKED;
                const int decided = arcxe_gate_early(names[n], envs[e], &early);

                if (decided) {
                    CHECK(arcxe_gate_decide(names[n], envs[e], list, sizeof(list) - 1) == early);
                    CHECK(arcxe_gate_decide(names[n], envs[e], NULL, 0) == early);
                } else {
                    CHECK(arcxe_gate_decide(names[n], envs[e], NULL, 0) == ARCXE_GATE_NOT_ASKED);
                    CHECK(arcxe_gate_decide(names[n], envs[e], list, sizeof(list) - 1) ==
                          (n == 5 ? ARCXE_GATE_NOT_ASKED : ARCXE_GATE_LISTED));
                }
            }
    }
    /* every answer has its words, and exactly the four affirmative answers give a device */
    for (int i = ARCXE_GATE_NO_NAME; i < ARCXE_GATE_ANSWERS; i++) {
        const char *w = arcxe_gate_words((enum arcxe_gate_answer)i);

        CHECK(w && w[0]);
        CHECK((strncmp(w, "a device", 8) == 0) == arcxe_gate_yes((enum arcxe_gate_answer)i));
        CHECK((strncmp(w, "no device", 9) == 0) == !arcxe_gate_yes((enum arcxe_gate_answer)i));
    }

    /* how much of a read counts */
    CHECK(arcxe_gate_list_whole("abc\ndef", 7, 8192) == 7);         /* the buffer was not filled: all of it */
    CHECK(arcxe_gate_list_whole("abc\ndef", 0, 8192) == 0);
    CHECK(arcxe_gate_list_whole("abc\ndef", 7, 7) == 4);            /* filled: as far as the last whole line */
    CHECK(arcxe_gate_list_whole("abc\ndef\n", 8, 8) == 8);
    CHECK(arcxe_gate_list_whole("abcdefg", 7, 7) == 0);             /* filled and no line ends: nothing */
    CHECK(arcxe_gate_list_whole("\nabcdef", 7, 7) == 1);
    CHECK(arcxe_gate_list_whole("abc", 9, 7) == 0);                 /* more than the buffer holds: nothing */
    CHECK(arcxe_gate_list_whole("abc\ndef\nxyz", 9, 7) == 0);       /* (also when a line ends beyond the buffer) */
    CHECK(arcxe_gate_list_whole(NULL, 3, 7) == 0);
    /* a name cut by the buffer's end does not become the name it starts with */
    {
        static const char cut[] = "arcxe-metal-helper";            /* the file goes on: "...-helper\n" */
        const size_t cap = 11;                                      /* the buffer ends after "arcxe-metal" */

        CHECK(arcxe_gate_decide("arcxe-metal", NULL, cut, cap) == ARCXE_GATE_LISTED);  /* what a careless reader would say */
        CHECK(arcxe_gate_decide("arcxe-metal", NULL, cut, arcxe_gate_list_whole(cut, cap, cap)) == ARCXE_GATE_NOT_ASKED);
    }
}

static void gate_file_alarm(int sig)
{
    (void)sig;
}

/* The list as a file. The wanted owner is this user, so that the test needs no root. */
static void test_metal_gate_file(void)
{
    const unsigned int me = (unsigned int)geteuid();
    char dir[] = "/tmp/arcxe-gate-XXXXXX", path[128], other[128], text[64];
    enum arcxe_gate_list_state st;
    size_t len;
    int err, fd;
    struct sigaction sa, old;
    struct itimerval it, off;

    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/metal-allow", dir);
    snprintf(other, sizeof(other), "%s/other", dir);

    /* not there */
    len = 99; err = 0;
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_NO_OPEN && len == 0 && err == ENOENT);

    /* a regular file of ours that nobody else can write: read */
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "# list\narcxe-metal\n", 19) == 19 && close(fd) == 0);
    CHECK(chmod(path, 0644) == 0);
    memset(text, 0, sizeof(text));
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_READ && len == 19 && err == 0 && !memcmp(text, "# list\narcxe-metal\n", 19));
    CHECK(arcxe_gate_decide("arcxe-metal", NULL, text, len) == ARCXE_GATE_LISTED);
    CHECK(arcxe_gate_decide("Finder", NULL, text, len) == ARCXE_GATE_NOT_ASKED);
    /* ... but not as another owner's (the bundle wants root's: this file is not root's) */
    if (me != 0) {
        st = arcxe_gate_read_list(path, 0, text, sizeof(text), &len, &err);
        CHECK(st == ARCXE_GATE_LIST_NOT_OURS && len == 0);
    }
    /* ... and not when the group or the others can write it */
    CHECK(chmod(path, 0664) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_NOT_OURS && len == 0);
    CHECK(chmod(path, 0646) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_NOT_OURS && len == 0);
    /* a file the process may not read (what a sandbox answers looks the same to the gate): no list, with the reason */
    CHECK(chmod(path, 0000) == 0);
    if (me != 0) {
        st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
        CHECK(st == ARCXE_GATE_LIST_NO_OPEN && len == 0 && err == EACCES);
    }
    CHECK(chmod(path, 0644) == 0);

    /* an empty file: read, nothing in it */
    fd = open(path, O_WRONLY | O_TRUNC);
    CHECK(fd >= 0 && close(fd) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_READ && len == 0);

    /* longer than the buffer: as far as the last whole line, and a cut name is no name */
    fd = open(path, O_WRONLY | O_TRUNC);
    CHECK(fd >= 0 && write(fd, "first\narcxe-metal-helper\nlast\n", 30) == 30 && close(fd) == 0);
    st = arcxe_gate_read_list(path, me, text, 17, &len, &err);      /* 17 bytes: "first\narcxe-metal" */
    CHECK(st == ARCXE_GATE_LIST_TOO_LONG && len == 6);      /* said to be too long: the caller believes none of it */
    CHECK(arcxe_gate_decide("first", NULL, text, len) == ARCXE_GATE_LISTED);
    CHECK(arcxe_gate_decide("arcxe-metal", NULL, text, len) == ARCXE_GATE_NOT_ASKED);
    st = arcxe_gate_read_list(path, me, text, 5, &len, &err);       /* not even one line fits */
    CHECK(st == ARCXE_GATE_LIST_TOO_LONG && len == 0);
    st = arcxe_gate_read_list(path, me, text, 30, &len, &err);      /* exactly as long as the buffer: there may be more */
    CHECK(st == ARCXE_GATE_LIST_TOO_LONG && len == 30);
    st = arcxe_gate_read_list(path, me, text, 31, &len, &err);      /* one byte to spare: all of it */
    CHECK(st == ARCXE_GATE_LIST_READ && len == 30);
    CHECK(arcxe_gate_list_words(ARCXE_GATE_LIST_TOO_LONG)[0] && arcxe_gate_list_words(ARCXE_GATE_LIST_READ)[0]);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_READ && len == 30);

    /* a link to a good list is not followed */
    CHECK(rename(path, other) == 0 && symlink(other, path) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_NO_OPEN && len == 0 && err == ELOOP);
    CHECK(unlink(path) == 0);

    /* a directory where the list should be */
    CHECK(mkdir(path, 0755) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(st == ARCXE_GATE_LIST_NOT_OURS && len == 0);
    CHECK(rmdir(path) == 0);

    /*
     * A fifo where the list should be. Opened for reading the ordinary way, this would wait for a writer for
     * ever, inside a process that is not ours. An alarm ends the test's wait after two seconds if it does: the
     * open is then interrupted and the check on the state fails.
     */
    CHECK(mkfifo(path, 0644) == 0);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = gate_file_alarm;                /* no SA_RESTART: a held open returns EINTR */
    CHECK(sigaction(SIGALRM, &sa, &old) == 0);
    memset(&it, 0, sizeof(it));
    memset(&off, 0, sizeof(off));
    it.it_value.tv_sec = 2;
    CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
    st = arcxe_gate_read_list(path, me, text, sizeof(text), &len, &err);
    CHECK(setitimer(ITIMER_REAL, &off, &it) == 0);
    CHECK(it.it_value.tv_sec >= 1);                 /* it came back at once, not when the alarm rang */
    CHECK(st == ARCXE_GATE_LIST_NOT_OURS && len == 0 && err == 0);
    CHECK(sigaction(SIGALRM, &old, NULL) == 0);
    CHECK(unlink(path) == 0);

    /* every state has its words */
    for (int i = ARCXE_GATE_LIST_READ; i <= ARCXE_GATE_LIST_NO_READ; i++)
        CHECK(arcxe_gate_list_words((enum arcxe_gate_list_state)i)[0] != 0);

    CHECK(unlink(other) == 0 && rmdir(dir) == 0);
}

/* isHeadless: non-headless only for the test program's own request and the gated WindowServer experiment. */
static void test_metal_headless(void)
{
    CHECK(arcxe_gate_headless("arcxe-metal", "0") == 0);
    CHECK(arcxe_gate_headless("arcxe-metal", NULL) == 1);
    CHECK(arcxe_gate_headless("arcxe-metal", "") == 1 && arcxe_gate_headless("arcxe-metal", "1") == 1);
    CHECK(arcxe_gate_headless("arcxe-metal", "00") == 1 && arcxe_gate_headless("arcxe-metal", "no") == 1);
    CHECK(arcxe_gate_headless("WindowServer", "0") == 0);           /* set only after the one-shot gate says yes */
    CHECK(arcxe_gate_headless("WindowServer", NULL) == 1 && arcxe_gate_headless("WindowServer", "1") == 1);
    CHECK(arcxe_gate_headless("Finder", "0") == 1 && arcxe_gate_headless("arcxe-metal2", "0") == 1 &&
          arcxe_gate_headless("arcxe-meta", "0") == 1 && arcxe_gate_headless("xarcxe-metal", "0") == 1);
    CHECK(arcxe_gate_headless(NULL, "0") == 1 && arcxe_gate_headless("", "0") == 1);
    CHECK(arcxe_gate_headless(NULL, NULL) == 1);
}

/* --- a command buffer's events (axm_events.h) --- */

struct plan_log {
    char text[512];
    int fail_run;                   /* the run of commands with this index fails (-1: none) */
    uint64_t event[4];              /* the events' values, as the signals leave them */
};

static int plan_test_run(void *ctx, uint32_t index)
{
    struct plan_log *l = ctx;
    char one[32];

    snprintf(one, sizeof(one), "R%u ", index);
    strlcat(l->text, one, sizeof(l->text));
    return (int)index == l->fail_run ? 7 : 0;
}

static void plan_test_signal(void *ctx, uint32_t index, uint64_t value)
{
    struct plan_log *l = ctx;
    char one[48];

    snprintf(one, sizeof(one), "S%u=%llu ", index, (unsigned long long)value);
    strlcat(l->text, one, sizeof(l->text));
    if (index < 4)
        l->event[index] = axm_event_signalled(l->event[index], value);
}

static void plan_test_wait(void *ctx, uint32_t index, uint64_t value, uint32_t timeout_ms)
{
    struct plan_log *l = ctx;
    char one[64];

    snprintf(one, sizeof(one), "W%u>=%llu/%u ", index, (unsigned long long)value, timeout_ms);
    strlcat(l->text, one, sizeof(l->text));
}

static void test_metal_events(void)
{
    static const struct axm_plan_ops ops = { plan_test_run, plan_test_signal, plan_test_wait };
    struct axm_part parts[AXM_PARTS_MAX + 2];
    struct plan_log l;
    uint32_t n = 0;

    /* an event has reached a value when it is at least that value; a signal raises it and never lowers it */
    CHECK(axm_event_reached(5, 5) && axm_event_reached(6, 5) && !axm_event_reached(4, 5) && axm_event_reached(0, 0));
    CHECK(axm_event_reached(UINT64_MAX, UINT64_MAX) && !axm_event_reached(UINT64_MAX - 1, UINT64_MAX));
    CHECK(axm_event_signalled(5, 7) == 7 && axm_event_signalled(5, 3) == 5 && axm_event_signalled(5, 5) == 5 &&
          axm_event_signalled(0, 0) == 0 && axm_event_signalled(0, UINT64_MAX) == UINT64_MAX);

    /* which command buffers go the ordered way: those with an event, and those behind one that is on that way */
    CHECK(!axm_queue_ordered(0, 0) && axm_queue_ordered(1, 0) && axm_queue_ordered(0, 1) && axm_queue_ordered(3, 2));

    /* the list as it grows */
    CHECK(axm_parts_add(parts, &n, AXM_PART_COMMANDS, 0, 0, 0) == 0 && n == 1);
    CHECK(axm_parts_add(parts, &n, AXM_PART_SIGNAL, 2, 9, 0) == 1 && n == 2);
    CHECK(axm_parts_add(parts, &n, AXM_PART_COMMANDS, 1, 0, 0) == 2);
    CHECK(axm_parts_add(parts, &n, AXM_PART_WAIT, 1, 4, 250) == 3);
    CHECK(axm_parts_add(parts, &n, AXM_PART_COMMANDS, 2, 0, 0) == 4);
    CHECK(axm_parts_add(parts, &n, AXM_PART_SIGNAL, 2, 3, 0) == 5 && n == 6);
    CHECK(parts[1].kind == AXM_PART_SIGNAL && parts[1].index == 2 && parts[1].value == 9 && parts[1].timeout_ms == 0);
    CHECK(parts[3].kind == AXM_PART_WAIT && parts[3].index == 1 && parts[3].value == 4 && parts[3].timeout_ms == 250);
    CHECK(axm_parts_events(parts, n) == 3 && axm_parts_events(parts, 1) == 0 && axm_parts_events(parts, 0) == 0);

    /* run in order: each run of commands before the event behind it, each signal after the run before it */
    memset(&l, 0, sizeof(l));
    l.fail_run = -1;
    CHECK(axm_plan_run(parts, n, &ops, &l) == 0);
    CHECK(!strcmp(l.text, "R0 S2=9 R1 W1>=4/250 R2 S2=3 "));
    CHECK(l.event[2] == 9);                         /* the lower signal that came later did not lower it */
    /* nothing to run: nothing is called */
    memset(&l, 0, sizeof(l));
    l.fail_run = -1;
    CHECK(axm_plan_run(parts, 0, &ops, &l) == 0 && !l.text[0]);

    /* a run that fails: what it returned is returned; no later run, no later wait, and EVERY later signal */
    memset(&l, 0, sizeof(l));
    l.fail_run = 1;
    CHECK(axm_plan_run(parts, n, &ops, &l) == 7);
    CHECK(!strcmp(l.text, "R0 S2=9 R1 S2=3 "));
    memset(&l, 0, sizeof(l));
    l.fail_run = 0;
    CHECK(axm_plan_run(parts, n, &ops, &l) == 7);
    CHECK(!strcmp(l.text, "R0 S2=9 S2=3 "));        /* the signal right behind the failed run too */
    memset(&l, 0, sizeof(l));
    l.fail_run = 2;
    CHECK(axm_plan_run(parts, n, &ops, &l) == 7);
    CHECK(!strcmp(l.text, "R0 S2=9 R1 W1>=4/250 R2 S2=3 "));

    /* a wait first, a signal last, events with nothing between them */
    n = 0;
    axm_parts_add(parts, &n, AXM_PART_WAIT, 0, 1, 0);
    axm_parts_add(parts, &n, AXM_PART_WAIT, 1, 2, 0);
    axm_parts_add(parts, &n, AXM_PART_SIGNAL, 0, 5, 0);
    axm_parts_add(parts, &n, AXM_PART_SIGNAL, 3, 6, 0);
    memset(&l, 0, sizeof(l));
    l.fail_run = -1;
    CHECK(axm_plan_run(parts, n, &ops, &l) == 0 && !strcmp(l.text, "W0>=1/0 W1>=2/0 S0=5 S3=6 "));
    CHECK(l.event[0] == 5 && l.event[3] == 6);

    /* the list is full at AXM_PARTS_MAX, and says so instead of writing beyond it */
    n = 0;
    memset(parts, 0xee, sizeof(parts));
    for (unsigned i = 0; i < AXM_PARTS_MAX; i++)
        CHECK(axm_parts_add(parts, &n, AXM_PART_SIGNAL, i, i, 0) == (int)i);
    CHECK(n == AXM_PARTS_MAX);
    CHECK(axm_parts_add(parts, &n, AXM_PART_SIGNAL, 1, 1, 0) == -1 && n == AXM_PARTS_MAX);
    CHECK(((const uint8_t *)&parts[AXM_PARTS_MAX])[0] == 0xee && parts[AXM_PARTS_MAX - 1].index == AXM_PARTS_MAX - 1);
    CHECK(axm_parts_events(parts, n) == AXM_PARTS_MAX);
}

/* --- a surface that ends inside its last page; a surface whose seed has not moved (axm_surface.h) --- */

static void test_metal_surface_more(void)
{
    enum { PAGE = 4096 };
    const uint64_t base = 0x10af5a000ull;
    struct axm_surface_place p;

    /* a plain IOSurfaceCreate of 800 x 600 BGRA: 1,920,000 bytes, which is 468.75 pages */
    const uint64_t size = 800ull * 600 * 4, whole = 469ull * PAGE;
    /* not known to be mapped beyond its own bytes: refused, as before */
    CHECK(axm_surface_plan(base, size, 0, base, 3200, 800, 600, 4, PAGE, &p) != NULL && p.bytes == 0);
    CHECK(strstr(axm_surface_plan(base, size, 0, base, 3200, 800, 600, 4, PAGE, &p), "last page is not known to be mapped") != NULL);
    CHECK(axm_surface_plan(base, size, size, base, 3200, 800, 600, 4, PAGE, &p) != NULL);          /* mapped as far as its bytes only */
    CHECK(axm_surface_plan(base, size, whole - 1, base, 3200, 800, 600, 4, PAGE, &p) != NULL);     /* one byte short of the page */
    /* mapped to the end of its last page, or further: the card is given the whole pages, and nothing else changes */
    memset(&p, 0xee, sizeof(p));
    CHECK(axm_surface_plan(base, size, whole, base, 3200, 800, 600, 4, PAGE, &p) == NULL);
    CHECK(p.bytes == whole && p.offset == 0 && p.row_pixels == 800);
    CHECK(axm_surface_plan(base, size, whole + 16 * PAGE, base, 3200, 800, 600, 4, PAGE, &p) == NULL && p.bytes == whole);
    /* what the copy touches is still measured against the surface's own bytes, not against the pages */
    CHECK(axm_surface_plan(base, size, whole, base, 3200, 800, 601, 4, PAGE, &p) != NULL && p.bytes == 0);
    CHECK(strstr(axm_surface_plan(base, size, whole, base, 3200, 800, 601, 4, PAGE, &p), "reaches beyond") != NULL);
    CHECK(axm_surface_plan(base, size, whole, base + size - 4, 3200, 1, 1, 4, PAGE, &p) == NULL && p.offset == size - 4);
    CHECK(axm_surface_plan(base, size, whole, base + size, 3200, 1, 1, 4, PAGE, &p) != NULL);      /* a plane in the page's rest */
    CHECK(strstr(axm_surface_plan(base, size, whole, base + size, 3200, 1, 1, 4, PAGE, &p), "the plane is not in") != NULL);
    CHECK(axm_surface_plan(base, size, whole, base + size + 4, 3200, 1, 1, 4, PAGE, &p) != NULL && p.bytes == 0);
    CHECK(strstr(axm_surface_plan(base, size, whole, base + size + 4, 3200, 1, 1, 4, PAGE, &p), "the plane is not in") != NULL);
    /* a picture of the surface's own size that begins four bytes in ends four bytes into the page's rest */
    CHECK(axm_surface_plan(base, size, whole, base + 4, 3200, 800, 600, 4, PAGE, &p) != NULL && p.bytes == 0);
    CHECK(strstr(axm_surface_plan(base, size, whole, base + 4, 3200, 800, 600, 4, PAGE, &p), "reaches beyond") != NULL);
    /* a surface of whole pages does not ask how far it is mapped */
    CHECK(axm_surface_plan(base, 2 * PAGE, 0, base, 1024, 256, 8, 4, PAGE, &p) == NULL && p.bytes == 2 * PAGE);
    CHECK(axm_surface_plan(base, 2 * PAGE, 1, base, 1024, 256, 8, 4, PAGE, &p) == NULL && p.bytes == 2 * PAGE);
    /* its base must still be on a page, whatever is mapped */
    CHECK(axm_surface_plan(base + 16, size, whole + PAGE, base + 16, 3200, 800, 600, 4, PAGE, &p) != NULL);
    /* sizes at the end of the address space do not wrap into small numbers */
    CHECK(axm_surface_plan(base, UINT64_MAX - 100, UINT64_MAX, base, 3200, 800, 600, 4, PAGE, &p) != NULL);
    CHECK(axm_surface_plan(UINT64_MAX - 3 * PAGE + 1, 2 * PAGE + 1, UINT64_MAX, UINT64_MAX - 3 * PAGE + 1, 1024, 16, 1, 4, PAGE, &p) != NULL);
    /* the card's page may be larger than the system's */
    CHECK(axm_surface_plan(0x10af5c000ull, 16384 + 100, 32768, 0x10af5c000ull, 1024, 256, 8, 4, 16384, &p) == NULL && p.bytes == 32768);
    CHECK(axm_surface_plan(0x10af5c000ull, 16384 + 100, 32767, 0x10af5c000ull, 1024, 256, 8, 4, 16384, &p) != NULL);

    /* the seed: a copy is needed unless seeds are gone by, the image's seed is known, and it is the surface's */
    CHECK(!axm_surface_in_needed(true, 41, 41, true));
    CHECK(axm_surface_in_needed(true, 41, 42, true));               /* the surface was written since */
    CHECK(axm_surface_in_needed(true, 42, 41, true));               /* (a seed is compared for equality, not order) */
    CHECK(axm_surface_in_needed(false, 41, 41, true));              /* not known: the driver wrote the surface itself */
    CHECK(axm_surface_in_needed(true, 41, 41, false));              /* seeds switched off */
    CHECK(axm_surface_in_needed(false, 0, 0, true) && !axm_surface_in_needed(true, 0, 0, true));
    CHECK(axm_surface_in_needed(true, UINT32_MAX, 0, true) && !axm_surface_in_needed(true, UINT32_MAX, UINT32_MAX, true));
}

/* --- the store of translated shaders (axm_store.h) --- */

static void test_metal_store(void)
{
    static const uint32_t spirv[] = { AXM_SPIRV_MAGIC, 0x00010600, 0, 9, 0, 0x00020011, 1, 0x0003000e, 0, 1 };
    static const char json[] = "{\"arguments\":[]}";
    uint8_t key[AXM_STORE_KEY], other[AXM_STORE_KEY], file[512], copy[512];
    const uint8_t *a, *b;
    uint32_t na, nb;
    char name[80];
    size_t len;

    for (int i = 0; i < AXM_STORE_KEY; i++) {
        key[i] = (uint8_t)(i * 7 + 1);
        other[i] = (uint8_t)(i * 7 + 1);
    }
    other[31] ^= 1;

    /* an entry packed and read back */
    memset(file, 0xee, sizeof(file));
    len = axm_store_pack(file, sizeof(file), key, AXM_STORE_TRANSLATION, spirv, sizeof(spirv), json, sizeof(json) - 1);
    CHECK(len == sizeof(struct axm_store_head) + sizeof(spirv) + sizeof(json) - 1 && len == axm_store_size(sizeof(spirv), sizeof(json) - 1));
    CHECK(file[len] == 0xee);                                       /* nothing written beyond it */
    CHECK(axm_store_check(file, len, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) == NULL);
    CHECK(na == sizeof(spirv) && nb == sizeof(json) - 1 && !memcmp(a, spirv, na) && !memcmp(b, json, nb));
    CHECK(a == file + sizeof(struct axm_store_head) && b == a + na);
    /* without a reflection */
    len = axm_store_pack(copy, sizeof(copy), key, AXM_STORE_TRANSLATION, spirv, sizeof(spirv), NULL, 0);
    CHECK(len == sizeof(struct axm_store_head) + sizeof(spirv));
    CHECK(axm_store_check(copy, len, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) == NULL && na == sizeof(spirv) && nb == 0);
    /* the facts of a function: one byte */
    {
        const uint8_t one = 1;

        len = axm_store_pack(copy, sizeof(copy), key, AXM_STORE_FACTS, &one, 1, NULL, 0);
        CHECK(len == sizeof(struct axm_store_head) + 1);
        CHECK(axm_store_check(copy, len, key, AXM_STORE_FACTS, &a, &na, &b, &nb) == NULL && na == 1 && *a == 1 && nb == 0);
        CHECK(axm_store_check(copy, len, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) != NULL);    /* not as a translation */
        CHECK(axm_store_pack(copy, sizeof(copy), key, AXM_STORE_FACTS, "ab", 2, NULL, 0) == 0);
        CHECK(axm_store_pack(copy, sizeof(copy), key, AXM_STORE_FACTS, &one, 1, "x", 1) == 0);
    }

    /* what is not kept at all */
    CHECK(axm_store_pack(copy, len - 1, key, AXM_STORE_TRANSLATION, spirv, sizeof(spirv), NULL, 0) == 0);      /* no room */
    CHECK(axm_store_pack(copy, sizeof(copy), key, AXM_STORE_TRANSLATION, spirv, 16, NULL, 0) == 0);            /* shorter than SPIR-V's head */
    CHECK(axm_store_pack(copy, sizeof(copy), key, AXM_STORE_TRANSLATION, spirv, 22, NULL, 0) == 0);            /* not whole words */
    CHECK(axm_store_pack(copy, sizeof(copy), key, AXM_STORE_TRANSLATION, json, 16, NULL, 0) == 0);             /* not SPIR-V */
    CHECK(axm_store_pack(copy, sizeof(copy), key, 3, spirv, sizeof(spirv), NULL, 0) == 0);                     /* no such kind */
    CHECK(axm_store_size(AXM_STORE_MAX, 0) == 0 && axm_store_size(0, AXM_STORE_MAX + 1) == 0 && axm_store_size((size_t)-1, (size_t)-1) == 0);
    CHECK(axm_store_size(AXM_STORE_MAX - sizeof(struct axm_store_head), 0) == AXM_STORE_MAX);
    CHECK(axm_store_size(AXM_STORE_MAX - sizeof(struct axm_store_head) + 1, 0) == 0);
    CHECK(axm_store_size(AXM_STORE_MAX / 2, AXM_STORE_MAX / 2) == 0);                                          /* over the limit by both together */
    CHECK(axm_store_size(0, AXM_STORE_MAX - sizeof(struct axm_store_head)) == AXM_STORE_MAX && axm_store_size(4, AXM_STORE_MAX - sizeof(struct axm_store_head)) == 0);

    /* a good entry again, then everything that can be wrong with a file, one thing at a time */
    len = axm_store_pack(file, sizeof(file), key, AXM_STORE_TRANSLATION, spirv, sizeof(spirv), json, sizeof(json) - 1);
#define BAD(text) do { const char *why_ = axm_store_check(copy, clen, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb); \
                       CHECK(why_ != NULL && strstr(why_, text) != NULL && a == NULL && b == NULL && na == 0 && nb == 0); } while (0)
    {
        size_t clen = len;
        struct axm_store_head h;

        memcpy(copy, file, len);
        CHECK(axm_store_check(copy, clen, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) == NULL);
        /* cut short: at every length below its own */
        for (clen = 0; clen < len; clen++)
            CHECK(axm_store_check(copy, clen, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) != NULL && a == NULL);
        clen = len - 1;
        BAD("lengths that are not the file's");
        clen = sizeof(struct axm_store_head) - 1;
        BAD("shorter than an entry's head");
        /* longer than it says */
        clen = len + 1;
        copy[len] = 0;
        BAD("lengths that are not the file's");
        clen = len;
        /* any one bit of it changed: never taken (the head's fields each have their own reason; the rest the sum) */
        for (size_t i = 0; i < len; i++) {
            copy[i] ^= 0x04;
            CHECK(axm_store_check(copy, len, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) != NULL && a == NULL);
            copy[i] ^= 0x04;
        }
        CHECK(axm_store_check(copy, len, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) == NULL);
        /* a byte of the SPIR-V changed, of the reflection changed */
        copy[sizeof(h) + 13] ^= 0x80;
        BAD("damaged");
        copy[sizeof(h) + 13] ^= 0x80;
        copy[len - 1] ^= 0x01;
        BAD("damaged");
        copy[len - 1] ^= 0x01;
        /* another key, another kind, another version, another magic */
        CHECK(strstr(axm_store_check(copy, len, other, AXM_STORE_TRANSLATION, &a, &na, &b, &nb), "another key") != NULL);
        CHECK(strstr(axm_store_check(copy, len, key, AXM_STORE_FACTS, &a, &na, &b, &nb), "another kind") != NULL);
        memcpy(&h, copy, sizeof(h));
        h.version++;
        memcpy(copy, &h, sizeof(h));
        BAD("another version");
        h.version--;
        h.magic ^= 1;
        memcpy(copy, &h, sizeof(h));
        BAD("not an entry of this store");
        h.magic ^= 1;
        /* four bytes moved from the second part to the first and nothing else changed: the same bytes in the same order, both
         * lengths still the file's and the first part still SPIR-V, so only a sum that covers the head finds it */
        memcpy(copy, file, len);
        memcpy(&h, copy, sizeof(h));
        h.a_bytes += 4;
        h.b_bytes -= 4;
        memcpy(copy, &h, sizeof(h));
        BAD("damaged");
        memcpy(copy, file, len);
        memcpy(&h, copy, sizeof(h));
        /* lengths that lie, with a sum made to fit them: the lengths are measured against the file first */
        h.a_bytes = 0xfffffff0u;
        h.sum = 0;
        memcpy(copy, &h, sizeof(h));
        BAD("lengths that are not the file's");
        h.a_bytes = (uint32_t)sizeof(spirv);
        h.b_bytes = 0xffffffffu;
        memcpy(copy, &h, sizeof(h));
        BAD("lengths that are not the file's");
        /* the two lengths swapped between the parts: the same file length, but the SPIR-V is cut short or not whole words */
        h.a_bytes = (uint32_t)sizeof(spirv) + 1;
        h.b_bytes = (uint32_t)sizeof(json) - 2;
        h.sum = axm_store_sum_of(&h, copy + sizeof(h), copy + sizeof(h) + h.a_bytes);
        memcpy(copy, &h, sizeof(h));
        BAD("no SPIR-V");
        /* a file of the right shape whose first part is not SPIR-V, sum and all */
        h.a_bytes = (uint32_t)sizeof(spirv);
        h.b_bytes = (uint32_t)sizeof(json) - 1;
        copy[sizeof(h)] ^= 0xff;
        h.sum = axm_store_sum_of(&h, copy + sizeof(h), copy + sizeof(h) + h.a_bytes);
        memcpy(copy, &h, sizeof(h));
        BAD("no SPIR-V");
        /* nothing, zeroes, and a file longer than an entry may be */
        CHECK(axm_store_check(NULL, 100, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb) != NULL);
        memset(copy, 0, sizeof(copy));
        clen = sizeof(copy);
        BAD("not an entry of this store");
        CHECK(strstr(axm_store_check(file, AXM_STORE_MAX + 1, key, AXM_STORE_TRANSLATION, &a, &na, &b, &nb), "longer than") != NULL);
    }
#undef BAD

    /* the sum: it depends on every byte and on their order */
    CHECK(axm_store_sum("ab", 2, AXM_STORE_SUM_START) != axm_store_sum("ba", 2, AXM_STORE_SUM_START));
    CHECK(axm_store_sum("", 0, AXM_STORE_SUM_START) == AXM_STORE_SUM_START);
    CHECK(axm_store_sum("a", 1, AXM_STORE_SUM_START) == 0xaf63dc4c8601ec8cull);     /* FNV-1a's own test value */

    /* names: 64 hexadecimal digits and ".axm", and nothing else is an entry's name */
    memset(name, 'x', sizeof(name));
    axm_store_name(key, name);
    CHECK(name[68] == 0 && name[69] == 'x');                        /* ended, and nothing written beyond its end */
    CHECK(strlen(name) == 68 && !strncmp(name, "01080f161d242b32", 16) && !strcmp(name + 64, ".axm") && axm_store_name_ok(name));
    CHECK(!axm_store_name_ok("") && !axm_store_name_ok(NULL) && !axm_store_name_ok(".") && !axm_store_name_ok("..") &&
          !axm_store_name_ok("../../../../../../../../../../../../../../../../../../../../etc/passwd.axm"));
    name[10] = 'G';
    CHECK(!axm_store_name_ok(name));
    name[10] = 'A';
    CHECK(!axm_store_name_ok(name));                                /* (lower case only: one name per key) */
    name[10] = '/';
    CHECK(!axm_store_name_ok(name));
    name[10] = 'a';
    name[67] = 'x';
    CHECK(!axm_store_name_ok(name));
    name[67] = 'm';
    name[68] = 'x';
    name[69] = 0;
    CHECK(!axm_store_name_ok(name));

    /* a short name at the very end of mapped memory is not read beyond its end */
    {
        const size_t pg = (size_t)sysconf(_SC_PAGESIZE);
        char *two = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

        CHECK(two != MAP_FAILED);
        if (two != MAP_FAILED) {
            CHECK(mprotect(two + pg, pg, PROT_NONE) == 0);
            memcpy(two + pg - 4, "abc", 4);
            CHECK(!axm_store_name_ok(two + pg - 4));
            memcpy(two + pg - 5, ".axm", 5);
            CHECK(!axm_store_name_ok(two + pg - 5));
            munmap(two, 2 * pg);
        }
    }

    /* whose directory and whose file: this user's own, nobody else's to write, and never root's process */
    CHECK(axm_store_dir_ok(1, 501, 0700, 501) && axm_store_dir_ok(1, 501, 0755, 501));
    CHECK(!axm_store_dir_ok(1, 501, 0770, 501) && !axm_store_dir_ok(1, 501, 0707, 501) && !axm_store_dir_ok(1, 501, 0777, 501));
    CHECK(!axm_store_dir_ok(0, 501, 0700, 501));                    /* not a directory (a link, a file) */
    CHECK(!axm_store_dir_ok(1, 502, 0700, 501) && !axm_store_dir_ok(1, 0, 0755, 501));      /* another user's, root's */
    CHECK(!axm_store_dir_ok(1, 0, 0700, 0) && !axm_store_dir_ok(1, 501, 0700, 0));          /* a process of root's: no store */
    CHECK(axm_store_file_ok(1, 501, 0600, 501) && axm_store_file_ok(1, 501, 0644, 501));
    CHECK(!axm_store_file_ok(1, 501, 0660, 501) && !axm_store_file_ok(1, 501, 0606, 501) && !axm_store_file_ok(0, 501, 0600, 501));
    CHECK(!axm_store_file_ok(1, 502, 0600, 501) && !axm_store_file_ok(1, 0, 0600, 501) && !axm_store_file_ok(1, 0, 0600, 0));

    /* where the store goes: the user's cache folder, or for a user without one the folder the system gives it */
    {
        struct axm_store_place p[AXM_STORE_PLACES];
        const struct axm_store_place home = { 1, 1, 501, 0700 }, sys = { 1, 1, 501, 0700 }, none = { 0, 0, 0, 0 };
        char name16[17];
        static const uint8_t d[8] = { 0x00, 0x01, 0x9a, 0xff, 0x10, 0xab, 0xcd, 0xef };

        p[AXM_STORE_PLACE_HOME] = home; p[AXM_STORE_PLACE_SYSTEM] = sys;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_HOME);
        CHECK(axm_store_pick(p, 0) == -1);                          /* root: nowhere, whatever there is */
        CHECK(axm_store_pick(p, 502) == -1);                        /* both are another user's */
        /* a home's cache folder is taken as it always was, whatever its mode (the store's own folder is 0700) */
        p[AXM_STORE_PLACE_HOME].mode = 0755;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_HOME);
        /* no home (WindowServer's user: /var/empty/Library/Caches is not there): the system's folder */
        p[AXM_STORE_PLACE_HOME] = none;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_SYSTEM);
        /* a home's cache folder that is a file, a link, or somebody else's does not count as one */
        p[AXM_STORE_PLACE_HOME] = home; p[AXM_STORE_PLACE_HOME].is_dir = 0;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_SYSTEM);
        p[AXM_STORE_PLACE_HOME] = home; p[AXM_STORE_PLACE_HOME].owner = 0;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_SYSTEM);
        /* the system's folder only if it is this user's and nobody else can write it */
        p[AXM_STORE_PLACE_HOME] = none;
        p[AXM_STORE_PLACE_SYSTEM].mode = 0770;
        CHECK(axm_store_pick(p, 501) == -1);
        p[AXM_STORE_PLACE_SYSTEM].mode = 0702;
        CHECK(axm_store_pick(p, 501) == -1);
        p[AXM_STORE_PLACE_SYSTEM] = sys; p[AXM_STORE_PLACE_SYSTEM].owner = 502;
        CHECK(axm_store_pick(p, 501) == -1);
        p[AXM_STORE_PLACE_SYSTEM] = sys; p[AXM_STORE_PLACE_SYSTEM].is_dir = 0;
        CHECK(axm_store_pick(p, 501) == -1);
        p[AXM_STORE_PLACE_SYSTEM] = sys; p[AXM_STORE_PLACE_SYSTEM].exists = 0;
        CHECK(axm_store_pick(p, 501) == -1);
        p[AXM_STORE_PLACE_SYSTEM] = sys;
        CHECK(axm_store_pick(p, 501) == AXM_STORE_PLACE_SYSTEM && axm_store_pick(p, 0) == -1);
        p[AXM_STORE_PLACE_SYSTEM] = none;
        CHECK(axm_store_pick(p, 501) == -1);

        /* a build's folder: sixteen lower-case hexadecimal digits, and only such a name is one */
        axm_store_build_name(d, name16);
        CHECK(!strcmp(name16, "00019aff10abcdef") && axm_store_build_name_ok(name16));
        CHECK(!axm_store_build_name_ok(NULL) && !axm_store_build_name_ok("") && !axm_store_build_name_ok("..") &&
              !axm_store_build_name_ok("00019aff10abcde") && !axm_store_build_name_ok("00019aff10abcdef0") &&
              !axm_store_build_name_ok("00019AFF10ABCDEF") && !axm_store_build_name_ok("../019aff10abcdef") &&
              !axm_store_build_name_ok("pipelines") && !axm_store_build_name_ok("shaders"));
    }
}

/* --- texture buffers: what the module declares, and the table of its set ---------------------------------------- */

static void test_metal_texels(void)
{
    static struct axm_reflection refl;
    static struct axm_bind_table t;
    struct axm_spv_info info;
    struct spv_made m;
    char err[200] = "";

    /* a module with a texel buffer of signed integers that is fetched (a game's terrain: binding 32), one of
     * unsigned integers that is written (480), one of floats (33), and a 2D texture of signed integers (34) */
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 32u);
    spv_op(&m, 71, 3, 21u, 34u, 0u); spv_op(&m, 71, 3, 21u, 33u, 480u);
    spv_op(&m, 71, 3, 22u, 34u, 0u); spv_op(&m, 71, 3, 22u, 33u, 33u);
    spv_op(&m, 71, 3, 23u, 34u, 0u); spv_op(&m, 71, 3, 23u, 33u, 34u);
    spv_op(&m, 22, 2, 2u, 32u);                                               /* %2 = float */
    spv_op(&m, 21, 3, 3u, 32u, 1u);                                           /* %3 = int */
    spv_op(&m, 21, 3, 4u, 32u, 0u);                                           /* %4 = uint */
    spv_op(&m, 25, 8, 5u, 3u, 5u, 0u, 0u, 0u, 1u, 0u);                        /* %5 = image of int, Buffer, sampled */
    spv_op(&m, 25, 8, 6u, 4u, 5u, 0u, 0u, 0u, 2u, 33u);                       /* %6 = image of uint, Buffer, storage */
    spv_op(&m, 25, 8, 7u, 2u, 5u, 0u, 0u, 0u, 1u, 0u);                        /* %7 = image of float, Buffer, sampled */
    spv_op(&m, 25, 8, 8u, 3u, 1u, 0u, 0u, 0u, 1u, 0u);                        /* %8 = image of int, 2D, sampled */
    spv_op(&m, 32, 3, 12u, 0u, 5u); spv_op(&m, 32, 3, 13u, 0u, 6u); spv_op(&m, 32, 3, 14u, 0u, 7u); spv_op(&m, 32, 3, 15u, 0u, 8u);
    spv_op(&m, 59, 3, 12u, 20u, 0u); spv_op(&m, 59, 3, 13u, 21u, 0u); spv_op(&m, 59, 3, 14u, 22u, 0u); spv_op(&m, 59, 3, 15u, 23u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 4);
    CHECK(spv_is(&info, 32, AXM_SPV_TEXEL_BUFFER, AXM_DIM_BUFFER, false, 1) && spv_var(&info, 0, 32)->comp == AXM_COMP_SINT);
    CHECK(spv_is(&info, 480, AXM_SPV_STORAGE_TEXEL_BUFFER, AXM_DIM_BUFFER, false, 1) && spv_var(&info, 0, 480)->comp == AXM_COMP_UINT);
    CHECK(spv_is(&info, 33, AXM_SPV_TEXEL_BUFFER, AXM_DIM_BUFFER, false, 1) && spv_var(&info, 0, 33)->comp == AXM_COMP_FLOAT);
    CHECK(spv_is(&info, 34, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, false, 1) && spv_var(&info, 0, 34)->comp == AXM_COMP_SINT);

    /* the reflection names a texture buffer as it names a texture: by its texture slot */
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl_add(&refl, AXM_RES_STORAGE_TEXTURE, 0, 480);
    refl_add(&refl, AXM_RES_TEXTURE, 1, 33);
    refl_add(&refl, AXM_RES_TEXTURE, 2, 34);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 4 && t.images == 1 && !t.heap);
    CHECK(bind_at(&t, 32) && bind_at(&t, 32)->res == AXM_RES_TEXEL_BUFFER && bind_at(&t, 32)->slot == 0 && bind_at(&t, 32)->comp == AXM_COMP_SINT);
    CHECK(bind_at(&t, 480) && bind_at(&t, 480)->res == AXM_RES_STORAGE_TEXEL_BUFFER && bind_at(&t, 480)->slot == 0 &&
          bind_at(&t, 480)->comp == AXM_COMP_UINT);
    CHECK(bind_at(&t, 33) && bind_at(&t, 33)->res == AXM_RES_TEXEL_BUFFER && bind_at(&t, 33)->slot == 1 && bind_at(&t, 33)->comp == AXM_COMP_FLOAT);
    CHECK(bind_at(&t, 34) && bind_at(&t, 34)->res == AXM_RES_TEXTURE && bind_at(&t, 34)->slot == 2 && bind_at(&t, 34)->comp == AXM_COMP_SINT);
    /* a fetched one that the reflection calls written, and the other way round, a buffer, a slot Metal has not */
    refl.b[0].res = AXM_RES_STORAGE_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "disagree") && strstr(err, "binding 32"));
    refl.b[0].res = AXM_RES_BUFFER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "disagree"));
    refl.b[0].res = AXM_RES_TEXTURE;
    refl.b[1].res = AXM_RES_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "disagree") && strstr(err, "binding 480"));
    refl.b[1].res = AXM_RES_STORAGE_TEXTURE;
    refl.b[0].metal_index = AXM_SLOTS_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "beyond what Metal has"));
    refl.b[0].metal_index = AXM_SLOTS_TEXTURE - 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && bind_at(&t, 32)->slot == AXM_SLOTS_TEXTURE - 1);

    /* what is not a texel buffer of this driver's: an array of them, one with layers, one with a sampler in it,
     * and one reached through the heap of all textures */
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 32u);
    spv_op(&m, 21, 3, 3u, 32u, 1u);
    spv_op(&m, 21, 3, 4u, 32u, 0u);
    spv_op(&m, 43, 3, 4u, 9u, 4u);                                            /* %9 = 4 */
    spv_op(&m, 25, 8, 5u, 3u, 5u, 0u, 0u, 0u, 1u, 0u);
    spv_op(&m, 28, 3, 6u, 5u, 9u);                                            /* %6 = %5[4] */
    spv_op(&m, 32, 3, 12u, 0u, 6u);
    spv_op(&m, 59, 3, 12u, 20u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 1 && spv_is(&info, 32, AXM_SPV_TEXEL_BUFFER, AXM_DIM_BUFFER, false, 4));
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl.b[0].count = 4;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "texture buffers as one argument"));
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 32u);
    spv_op(&m, 71, 3, 21u, 34u, 0u); spv_op(&m, 71, 3, 21u, 33u, 33u);
    spv_op(&m, 71, 3, 22u, 34u, 2u); spv_op(&m, 71, 3, 22u, 33u, 0u);
    spv_op(&m, 21, 3, 3u, 32u, 1u);
    spv_op(&m, 25, 8, 5u, 3u, 5u, 0u, 1u, 0u, 1u, 0u);                        /* %5 = Buffer, arrayed: no such thing */
    spv_op(&m, 25, 8, 6u, 3u, 5u, 0u, 0u, 0u, 1u, 0u);
    spv_op(&m, 27, 2, 7u, 6u);                                                /* %7 = sampled image of a Buffer image */
    spv_op(&m, 29, 2, 8u, 6u);                                                /* %8 = %6[] */
    spv_op(&m, 32, 3, 12u, 0u, 5u); spv_op(&m, 32, 3, 13u, 0u, 7u); spv_op(&m, 32, 3, 14u, 0u, 8u);
    spv_op(&m, 59, 3, 12u, 20u, 0u); spv_op(&m, 59, 3, 13u, 21u, 0u); spv_op(&m, 59, 3, 14u, 22u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 3);
    CHECK(spv_var(&info, 0, 32)->kind == AXM_SPV_OTHER && spv_var(&info, 0, 33)->kind == AXM_SPV_OTHER);
    CHECK(spv_var(&info, 2, 0) && spv_var(&info, 2, 0)->kind == AXM_SPV_TEXEL_BUFFER && spv_var(&info, 2, 0)->count == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl_add(&refl, AXM_RES_TEXTURE, 1, 33);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && (strstr(err, "cannot bind") || strstr(err, "does not keep there")));
    info.vars[0] = *spv_var(&info, 2, 0);
    info.nvars = 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "does not keep there"));
}

/* --- what a fragment function takes, joined to what a vertex function hands on by name --------------------------- */

static void varying_add(struct axm_reflection *r, uint32_t location, const char *name)
{
    r->varyings[r->nvaryings].location = location;
    r->varyings[r->nvaryings].name = axm_varying_name(name);
    r->nvaryings++;
}

static void test_metal_varyings(void)
{
    static struct axm_reflection vs, fs;
    struct spv_made m;
    uint8_t map[32], same[32];
    uint32_t i;

    for (i = 0; i < 32; i++)
        same[i] = (uint8_t)i;
    CHECK(axm_varying_name(NULL) == 0 && axm_varying_name("") != 0 && axm_varying_name("user(locn0)") != axm_varying_name("user(locn1)") &&
          axm_varying_name("user(locn1)") == axm_varying_name("user(locn1)"));
    /* a vertex function that hands on three, and a fragment function that takes them all in that order */
    memset(&vs, 0, sizeof(vs));
    memset(&fs, 0, sizeof(fs));
    varying_add(&vs, 0, "user(locn0)"); varying_add(&vs, 1, "user(locn1)"); varying_add(&vs, 2, "user(locn2)");
    varying_add(&fs, 0, "user(locn0)"); varying_add(&fs, 1, "user(locn1)"); varying_add(&fs, 2, "user(locn2)");
    CHECK(!axm_varying_map(&vs, &fs, map) && !memcmp(map, same, sizeof(map)));
    /* ... the second alone (a game's sprites: its one input, numbered 0, is the vertex function's 1) */
    fs.nvaryings = 0;
    varying_add(&fs, 0, "user(locn1)");
    CHECK(axm_varying_map(&vs, &fs, map) && map[0] == 1 && !memcmp(map + 1, same + 1, 31));
    /* ... the third and then the first; all three the other way round */
    fs.nvaryings = 0;
    varying_add(&fs, 0, "user(locn2)"); varying_add(&fs, 1, "user(locn0)");
    CHECK(axm_varying_map(&vs, &fs, map) && map[0] == 2 && map[1] == 0 && map[2] == 2);
    varying_add(&fs, 2, "user(locn1)");
    CHECK(axm_varying_map(&vs, &fs, map) && map[0] == 2 && map[1] == 0 && map[2] == 1);
    /* one the vertex function does not write is read from where nothing is written, and from no other's place */
    fs.nvaryings = 0;
    varying_add(&fs, 0, "user(other)"); varying_add(&fs, 1, "user(locn0)"); varying_add(&fs, 2, "user(another)");
    CHECK(axm_varying_map(&vs, &fs, map) && map[1] == 0 && map[0] > 2 && map[0] < 32 && map[2] > 2 && map[2] < 32 && map[0] != map[2]);
    /* ... and stays where it is if nothing is written there */
    fs.nvaryings = 0;
    varying_add(&fs, 5, "user(other)");
    CHECK(!axm_varying_map(&vs, &fs, map) && map[5] == 5);
    /* without names the two are joined by their places, as before; a named one never takes an unnamed one's */
    memset(&vs, 0, sizeof(vs));
    memset(&fs, 0, sizeof(fs));
    varying_add(&vs, 0, NULL); varying_add(&vs, 1, NULL);
    varying_add(&fs, 0, NULL); varying_add(&fs, 1, NULL);
    CHECK(!axm_varying_map(&vs, &fs, map) && !memcmp(map, same, sizeof(map)));
    fs.nvaryings = 0;
    varying_add(&fs, 0, NULL); varying_add(&fs, 1, "user(x)");
    CHECK(axm_varying_map(&vs, &fs, map) && map[0] == 0 && map[1] > 1);
    /* no fragment inputs, no vertex outputs, places beyond the 32 */
    memset(&fs, 0, sizeof(fs));
    CHECK(!axm_varying_map(&vs, &fs, map));
    memset(&vs, 0, sizeof(vs));
    varying_add(&fs, 3, "user(a)"); varying_add(&fs, 40, "user(b)");
    varying_add(&vs, 40, "user(a)");
    CHECK(!axm_varying_map(&vs, &fs, map) && !memcmp(map, same, sizeof(map)));
    /* all 32 written and taken: nothing is free, and an input nobody writes stays where it is */
    memset(&vs, 0, sizeof(vs));
    memset(&fs, 0, sizeof(fs));
    for (i = 0; i < 32; i++) {
        char name[16];

        snprintf(name, sizeof(name), "user(v%u)", i);
        varying_add(&vs, i, name);
        if (i < 31)
            varying_add(&fs, i, name);
    }
    varying_add(&fs, 31, "user(none)");
    CHECK(!axm_varying_map(&vs, &fs, map) && map[31] == 31);

    /* the module: only inputs with a location are moved; outputs, and a variable that is no input, are not */
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 30u, 0u);                                          /* %20: Location 0 (an input) */
    spv_op(&m, 71, 3, 21u, 30u, 1u);                                          /* %21: Location 1 (an input) */
    spv_op(&m, 71, 3, 22u, 30u, 0u);                                          /* %22: Location 0 (an output) */
    spv_op(&m, 71, 3, 23u, 34u, 0u); spv_op(&m, 71, 3, 23u, 33u, 0u);         /* %23: set 0, binding 0 */
    spv_op(&m, 71, 3, 24u, 11u, 15u);                                         /* %24: BuiltIn FragCoord (an input) */
    spv_op(&m, 71, 3, 25u, 30u, 33u);                                         /* %25: Location 33 (an input) */
    spv_op(&m, 22, 2, 2u, 32u);
    spv_op(&m, 32, 3, 12u, 1u, 2u); spv_op(&m, 32, 3, 13u, 3u, 2u); spv_op(&m, 32, 3, 14u, 0u, 2u);
    spv_op(&m, 59, 3, 12u, 20u, 1u); spv_op(&m, 59, 3, 12u, 21u, 1u); spv_op(&m, 59, 3, 13u, 22u, 3u);
    spv_op(&m, 59, 3, 14u, 23u, 0u); spv_op(&m, 59, 3, 12u, 24u, 1u); spv_op(&m, 59, 3, 12u, 25u, 1u);
    {
        struct axm_spv_info info;
        struct spv_made before = m;
        uint8_t to[32];

        memcpy(to, same, sizeof(to));
        CHECK(axm_spv_move_inputs(m.w, m.n * 4, to) == 0 && !memcmp(&m, &before, sizeof(m)));
        to[0] = 4;
        to[1] = 0;
        CHECK(axm_spv_move_inputs(m.w, m.n * 4, to) == 2);
        CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.inputs == 0x11 && info.outputs == 0x1 && info.nvars == 1 &&
              info.vars[0].set == 0 && info.vars[0].binding == 0);
        /* (one move, not a chain of them: what was at 1 is at 0 and stays there) */
        to[0] = 0;
        to[4] = 40;         /* (a place beyond the 32: left as it is) */
        CHECK(axm_spv_move_inputs(m.w, m.n * 4, to) == 0);
        /* a module that is cut short, or is none */
        CHECK(axm_spv_move_inputs(m.w, m.n * 4 - 4, to) == -1 || axm_spv_move_inputs(m.w, m.n * 4 - 4, to) == 0);
        CHECK(axm_spv_move_inputs(m.w, m.n * 4 - 2, to) == -1 && axm_spv_move_inputs(m.w, 8, to) == -1);
        m.w[0] = 0;
        CHECK(axm_spv_move_inputs(m.w, m.n * 4, to) == -1);
    }
}
