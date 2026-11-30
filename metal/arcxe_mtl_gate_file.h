/* SPDX-License-Identifier: MIT */
/*
 * Reading the allow list of arcxe_mtl_gate.h from its file. Plain C on POSIX calls, so the host tests run it
 * (tests/host/test_metal6.h) on files of their own.
 *
 * This runs inside whatever process Metal loaded the bundle into, on Metal's own queue, so it must not be able
 * to hold that process up or end it:
 *   - the file is opened without following a link and WITHOUT BLOCKING: a fifo put where the list should be
 *     would otherwise hold the open, and with it the process's Metal, until somebody wrote to it;
 *   - what was opened is looked at before it is read: only a regular file of the wanted owner's (root, in the
 *     bundle) that nobody else can write is read at all;
 *   - a read that an interrupt cut short is tried again, a few times and no more;
 *   - a list longer than the buffer is read as far as its last whole line (arcxe_gate_list_whole) and said to
 *     be too long: a line that takes a process off the list may stand in what was not read, so the caller
 *     believes none of it (ArcXeMTLDriver.m);
 *   - nothing is written anywhere, and every failure is "no list", with the reason for the gate's log line.
 */
#ifndef ARCXE_MTL_GATE_FILE_H
#define ARCXE_MTL_GATE_FILE_H

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "arcxe_mtl_gate.h"

enum arcxe_gate_list_state {
    ARCXE_GATE_LIST_READ = 0,       /* read: *len bytes of it count (0 for an empty file) */
    ARCXE_GATE_LIST_NO_OPEN,        /* it could not be opened: not there, a link, or the process may not (*err says) */
    ARCXE_GATE_LIST_NOT_OURS,       /* it is not a regular file of the wanted owner's, or others can write it */
    ARCXE_GATE_LIST_NO_READ,        /* it was opened and could not be read (*err says) */
    ARCXE_GATE_LIST_TOO_LONG,       /* it filled the buffer: *len bytes are its whole lines, and there may be more */
};

static inline enum arcxe_gate_list_state arcxe_gate_read_list(const char *path, unsigned int owner, char *text,
                                                              size_t cap, size_t *len, int *err)
{
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    enum arcxe_gate_list_state state = ARCXE_GATE_LIST_READ;
    struct stat st;
    ssize_t n = -1;
    int tries;

    *len = 0;
    *err = 0;
    if (fd < 0) {
        *err = errno;
        return ARCXE_GATE_LIST_NO_OPEN;
    }
    if (fstat(fd, &st)) {
        *err = errno;
        state = ARCXE_GATE_LIST_NO_READ;
    } else if (!arcxe_gate_list_ok_of(S_ISREG(st.st_mode), st.st_uid, st.st_mode & 07777, owner)) {
        state = ARCXE_GATE_LIST_NOT_OURS;
    } else {
        for (tries = 0; tries < 4 && n < 0; tries++) {
            n = read(fd, text, cap);
            if (n < 0 && errno != EINTR)
                break;
        }
        if (n < 0) {
            *err = errno;
            state = ARCXE_GATE_LIST_NO_READ;
        } else {
            *len = arcxe_gate_list_whole(text, (size_t)n, cap);
            if ((size_t)n >= cap)
                state = ARCXE_GATE_LIST_TOO_LONG;
        }
    }
    close(fd);
    return state;
}

static inline const char *arcxe_gate_list_words(enum arcxe_gate_list_state s)
{
    switch (s) {
    case ARCXE_GATE_LIST_READ:      return "list read";
    case ARCXE_GATE_LIST_NO_OPEN:   return "list not opened";
    case ARCXE_GATE_LIST_NOT_OURS:  return "list not root's own file";
    case ARCXE_GATE_LIST_NO_READ:   return "list not read";
    case ARCXE_GATE_LIST_TOO_LONG:  return "list longer than is read: not believed";
    }
    return "list ?";
}

#endif
