/* SPDX-License-Identifier: MIT */
/*
 * The driver's word to the kext's display pipe (kexts/ArcXe/arcxe_pipe.h; docs/HOW-IT-WORKS.md section 9): "the
 * card is still to write this surface".
 *
 * A compositor presents a surface right after it has committed the command buffer that draws into it: it waits
 * until the command buffer is scheduled, not until it has completed, and hands the pipe the surface's ID and
 * nothing else. With this driver a surface's memory holds the frame only when the card is done and the frame has
 * been brought back into it. The pipe copies from that memory, so it has to know. The driver tells it: a mark on
 * the surface's ID from inside commit, taken off when the command buffer has ended and the surface holds what it
 * drew. The pipe makes a transaction whose surface is marked wait.
 *
 * Nothing of this happens unless the kext says the pipe is allowed (the property ArcXePipe of the ArcXe service,
 * read once when the device is made; pipe=1 in the kext's config and a bring-up by hand). Then the driver opens a
 * second connection to the kext, for the marks alone, the first time it has one to make.
 *   ARCXE_METAL_PIPE_MARKS=0   no marks (the control of the tests: a transaction then shows what the surface held)
 */
#ifndef AXM_PIPE_H
#define AXM_PIPE_H

#include <stdbool.h>
#include <stdint.h>

void axm_pipe_setup(void);                          /* once, when the device is made */
bool axm_pipe_on(void);                             /* marks are made */
void axm_pipe_mark(uint32_t surface_id, bool busy); /* busy: the card is to write it; else: its memory holds the frame */

#endif
