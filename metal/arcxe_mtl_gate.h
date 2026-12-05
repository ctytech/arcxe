/* SPDX-License-Identifier: MIT */
/*
 * Which process gets a Metal device from ArcXe's driver bundle. Plain C, so the host tests run it
 * (tests/host/test_metal.h).
 *
 * Metal loads the bundle into every process that uses Metal while the accelerator service is in the registry
 * (kexts/ArcXe/arcxe_metal.h), WindowServer among them, and asks its class for a device. At this stage the
 * driver draws into textures and nothing else: nothing of the desktop goes through it. So a process gets a
 * device only if it asked for one, and WindowServer never does:
 *
 *   - no name, or the name WindowServer: no;
 *   - ARCXE_METAL=1 in the process's environment: yes. ARCXE_METAL=0: no, whatever the list says;
 *   - the process's name on a line of its own in /Library/GPUBundles/ArcXeMTLDriver.allow: yes. The file is read
 *     only if it is a regular file owned by root that nobody else can write (the caller checks that). Lines that
 *     start with '#' and empty lines are passed over. A line that ends in '*' stands for every name that begins
 *     with what is before the star ("Google Chrome Helper*": a browser's helpers are several programs, and
 *     which of them draws changes from one version to the next); there are no other patterns. A star alone
 *     is every process that has a name ("every program": package/install.sh --desktop --apps --all);
 *   - a line that begins with '!' takes a process off again, by its name or by a prefix with a star, wherever
 *     the line stands and whatever other lines say ("!loginwindow": with a star alone on the list, the
 *     processes a login session cannot lose are named this way). It does not outweigh ARCXE_METAL=1;
 *   - everything else: no.
 *
 * The list lies beside the bundle, not in /Library/ArcXe, since 2026-11-29 (programs on the card): a process in
 * a sandbox reads what its sandbox lets it read, and one that lets a process load a GPU driver names /Library/GPUBundles (a
 * browser's GPU process: "(allow file-read* (subpath "/Library/GPUBundles"))") and nothing of this project's.
 * A process that could map the bundle can read the list; one that cannot read the list could not have loaded
 * the driver either.
 *
 * "No" costs the process nothing but the load of the bundle's small binary: the driver proper, Mesa and the
 * shader translator are loaded only after a "yes".
 *
 * The order matters to a process that is not ours. What the name and the environment decide is decided without
 * touching a file (arcxe_gate_early): WindowServer never opens the list. Only a process that neither is refused
 * by name nor has said anything in its environment has the list read for it (arcxe_mtl_gate_file.h), and a list
 * that cannot be read (a sandbox says no, the file is not there) is "no".
 */
#ifndef ARCXE_MTL_GATE_H
#define ARCXE_MTL_GATE_H

#include <stddef.h>

#define ARCXE_MTL_ALLOW_PATH    "/Library/GPUBundles/ArcXeMTLDriver.allow"
#define ARCXE_MTL_ALLOW_PATH_OLD "/Library/ArcXe/metal-allow"   /* before 2026-11-29: the installer moves its lines over */
#define ARCXE_MTL_ENV           "ARCXE_METAL"
#define ARCXE_MTL_HEADLESS_ENV  "ARCXE_METAL_HEADLESS"
#define ARCXE_MTL_LENIENT_ENV   "ARCXE_METAL_LENIENT"   /* set to 1 for a process the list gave a device (ArcXeMTLDriver.m) */
#define ARCXE_MTL_TEST_PROGRAM  "arcxe-metal"
/* A file of this name, whatever is in it, keeps the bundle's video decoder and encoder out of every process
 * (ArcXeMTLDriver.m). Beside the list, where a sandboxed process may look. */
#define ARCXE_VIDEO_OFF_PATH    "/Library/GPUBundles/ArcXeVideo.off"

enum arcxe_gate_answer {
    ARCXE_GATE_NO_NAME = 0,         /* the process has no name to go by */
    ARCXE_GATE_WINDOWSERVER,        /* no one-shot mark, or it could not be consumed */
    ARCXE_GATE_ENV_OFF,             /* ARCXE_METAL=0 */
    ARCXE_GATE_NOT_ASKED,           /* neither the environment nor the list names it */
    ARCXE_GATE_ENV_ON,              /* ARCXE_METAL=1 */
    ARCXE_GATE_LISTED,              /* its name is in the list */
    ARCXE_GATE_WINDOWSERVER_ONCE,   /* WindowServer consumed its one-shot mark */
    ARCXE_GATE_EVERYONE,            /* the list has a star alone, and no line takes this process off */
    ARCXE_GATE_EXCLUDED,            /* a line of the list that begins with '!' names it */
};
#define ARCXE_GATE_ANSWERS  (ARCXE_GATE_EXCLUDED + 1)

/*
 * May code be loaded from this file into a process of user euid? Only from a regular file that nobody but its
 * owner can write, and whose owner is root or that user: a file of another user's is not run.
 */
static inline int arcxe_gate_code_ok(int is_regular, unsigned int owner, unsigned int mode, unsigned int euid)
{
    return is_regular && !(mode & 022) && (owner == 0 || owner == euid);
}

/* May the allow list be believed? Only a regular file of this owner's that nobody else can write. */
static inline int arcxe_gate_list_ok_of(int is_regular, unsigned int owner, unsigned int mode, unsigned int wanted)
{
    return is_regular && owner == wanted && !(mode & 022);
}

/* ... and the owner is root: the list is root's own file. */
static inline int arcxe_gate_list_ok(int is_regular, unsigned int owner, unsigned int mode)
{
    return arcxe_gate_list_ok_of(is_regular, owner, mode, 0);
}

/*
 * How much of what was read of the list counts. got: the bytes read into a buffer of cap bytes. A read that
 * filled the buffer may have stopped in the middle of a line, and the start of a name is another name: only
 * the whole lines count then (up to and with the last newline; none: nothing).
 */
static inline size_t arcxe_gate_list_whole(const char *text, size_t got, size_t cap)
{
    if (!text || got > cap)
        return 0;
    if (got < cap)
        return got;
    while (got && text[got - 1] != '\n')
        got--;
    return got;
}

static inline int arcxe_gate_yes(enum arcxe_gate_answer a)
{
    return a == ARCXE_GATE_ENV_ON || a == ARCXE_GATE_LISTED || a == ARCXE_GATE_WINDOWSERVER_ONCE ||
           a == ARCXE_GATE_EVERYONE;
}

/* Did the list give the device (and not the process's own environment, or the kext's mark)? Such a program was
 * not written for this driver: ArcXeMTLDriver.m tells the driver to be lenient with it. */
static inline int arcxe_gate_by_list(enum arcxe_gate_answer a)
{
    return a == ARCXE_GATE_LISTED || a == ARCXE_GATE_EVERYONE;
}

static inline int arcxe_gate_same(const char *a, const char *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (a[i] != b[i] || !b[i])
            return 0;
    return b[n] == 0;
}

/* Does name begin with the n bytes at prefix? (An empty prefix: every name does.) */
static inline int arcxe_gate_begins(const char *prefix, const char *name, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (prefix[i] != name[i] || !name[i])
            return 0;
    return 1;
}

/*
 * What the list says of name: bit 0, a line names it (its whole name, or a prefix with a star that is not the
 * star alone); bit 1, a star alone is on the list; bit 2, a line that begins with '!' names it (whole name or
 * prefix, the star alone included: "!*" takes everyone off). Spaces, tabs and a carriage return around a line
 * do not count, nor do they between the '!' and the name.
 */
#define ARCXE_GATE_LINE_NAMED   1u
#define ARCXE_GATE_LINE_STAR    2u
#define ARCXE_GATE_LINE_NOT     4u

static inline unsigned int arcxe_gate_lines(const char *list, size_t len, const char *name)
{
    unsigned int found = 0;
    size_t i = 0;

    while (list && i < len) {
        size_t start = i, end;
        int not = 0;

        while (i < len && list[i] != '\n')
            i++;
        end = i;
        if (i < len)
            i++;
        while (start < end && (list[start] == ' ' || list[start] == '\t'))
            start++;
        while (end > start && (list[end - 1] == ' ' || list[end - 1] == '\t' || list[end - 1] == '\r'))
            end--;
        if (end == start || list[start] == '#')
            continue;
        if (list[start] == '!') {
            not = 1;
            start++;
            while (start < end && (list[start] == ' ' || list[start] == '\t'))
                start++;
            if (end == start)
                continue;               /* a '!' alone names nobody */
        }
        if (list[end - 1] == '*' ? arcxe_gate_begins(list + start, name, end - start - 1) :
                                    arcxe_gate_same(list + start, name, end - start))
            found |= not ? ARCXE_GATE_LINE_NOT : end - start == 1 && list[start] == '*' ? ARCXE_GATE_LINE_STAR :
                     ARCXE_GATE_LINE_NAMED;
    }
    return found;
}

/* Does the list give name a device? (A line that names it or the star alone, and no line that takes it off.) */
static inline int arcxe_gate_listed(const char *list, size_t len, const char *name)
{
    const unsigned int found = arcxe_gate_lines(list, len, name);

    return (found & (ARCXE_GATE_LINE_NAMED | ARCXE_GATE_LINE_STAR)) && !(found & ARCXE_GATE_LINE_NOT);
}

/*
 * What is decided without the list. name: the process's name (getprogname). env: the value of ARCXE_METAL, or
 * NULL. Returns 1 and the answer when the name or the environment decides, 0 when the list has to be asked.
 */
static inline int arcxe_gate_early(const char *name, const char *env, enum arcxe_gate_answer *answer)
{
    if (!name || !name[0])
        *answer = ARCXE_GATE_NO_NAME;
    else if (arcxe_gate_same("WindowServer", name, 12))
        *answer = ARCXE_GATE_WINDOWSERVER;
    else if (env && env[0] == '0' && !env[1])
        *answer = ARCXE_GATE_ENV_OFF;
    else if (env && env[0] == '1' && !env[1])
        *answer = ARCXE_GATE_ENV_ON;
    else
        return 0;
    return 1;
}

/*
 * The whole decision. list, len: the text of the allow file, or NULL when there is none that may be read; it
 * is looked at only when arcxe_gate_early leaves the question open.
 */
static inline enum arcxe_gate_answer arcxe_gate_decide(const char *name, const char *env, const char *list, size_t len)
{
    enum arcxe_gate_answer answer;

    unsigned int found;

    if (arcxe_gate_early(name, env, &answer))
        return answer;
    found = arcxe_gate_lines(list, len, name);
    if (found & ARCXE_GATE_LINE_NOT)
        return ARCXE_GATE_EXCLUDED;
    return found & ARCXE_GATE_LINE_NAMED ? ARCXE_GATE_LISTED : found & ARCXE_GATE_LINE_STAR ? ARCXE_GATE_EVERYONE :
           ARCXE_GATE_NOT_ASKED;
}

/*
 * What a device answers to isHeadless (1: headless). The test program may ask otherwise for itself. WindowServer
 * gets the same answer only after its one-shot gate has set this variable inside that process; without the mark
 * no driver library is loaded at all.
 */
static inline int arcxe_gate_headless(const char *name, const char *env)
{
    if (!name || !env || env[0] != '0' || env[1])
        return 1;
    if (arcxe_gate_same(ARCXE_MTL_TEST_PROGRAM, name, sizeof(ARCXE_MTL_TEST_PROGRAM) - 1) ||
        arcxe_gate_same("WindowServer", name, 12))
        return 0;
    return 1;
}

/* The answer in words, for the gate's line in the log. */
static inline const char *arcxe_gate_words(enum arcxe_gate_answer a)
{
    switch (a) {
    case ARCXE_GATE_NO_NAME:        return "no device: the process has no name";
    case ARCXE_GATE_WINDOWSERVER:   return "no device: WindowServer gets none";
    case ARCXE_GATE_ENV_OFF:        return "no device: ARCXE_METAL=0";
    case ARCXE_GATE_NOT_ASKED:      return "no device: not asked for";
    case ARCXE_GATE_ENV_ON:         return "a device: ARCXE_METAL=1";
    case ARCXE_GATE_LISTED:         return "a device: on the list";
    case ARCXE_GATE_WINDOWSERVER_ONCE: return "a device: WindowServer one-shot mark consumed";
    case ARCXE_GATE_EVERYONE:       return "a device: the list gives every program one";
    case ARCXE_GATE_EXCLUDED:       return "no device: the list takes it off";
    }
    return "no device";
}

#endif
