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
/*
 * The GPU family the kext's config names for the desktop's compositor (desktop-family=, ArcXe 0.29.0; the entry
 * DesktopFamily of the property ArcXePipe): 1 Common1 alone, 2 up to Mac2, 3 Metal3 too; 0 when the config names
 * none, the kext is older, or the process is not WindowServer. WindowServer has no environment anybody can set,
 * so this is how its device is made to answer as it did before 2026-12-05 (metal/driver/AXMDevice.m,
 * axm_family_claim). Read in axm_pipe_setup.
 */
int  axm_pipe_desktop_family(void);
bool axm_pipe_on(void);                             /* marks are made */
void axm_pipe_mark(uint32_t surface_id, bool busy); /* busy: the card is to write it; else: its memory holds the frame */

/*
 * Frames shown where they were drawn (config display-flip=1; kexts/ArcXe/arcxe_pipe.h, "scanouts").
 *
 * The frame of a display's surface went from the texture's image into the surface's memory (the card's copy at the
 * end of every command buffer that wrote it) and from there onto the screen (the pipe's copy). With the image made
 * the way a display plane reads one (axm_vk.h, axm_image_desc.scanout) the pipe can have the display engine show
 * the image itself. The driver's part: it asks, with the mark, what the pipe will do with the surface
 * (axm_pipe_mark_ask); "name it" means the surface is one the pipe shows, and the driver then says which buffer of
 * the card holds its frame (axm_pipe_scanout); "flip" means the frame will be shown from that buffer, and the
 * command buffer leaves the copy into the surface's memory out. The surface's memory is then behind its image
 * until a command buffer copies again.
 *   ARCXE_METAL_SCANOUT=0   none of it: every frame is copied, as before
 */
enum { AXM_PIPE_COPY = 0, AXM_PIPE_FLIP = 1, AXM_PIPE_WANTED = 2 };
bool axm_pipe_flips(void);                          /* the kext shows frames where they were drawn */
int  axm_pipe_mark_ask(uint32_t surface_id);        /* marks it busy; AXM_PIPE_* */
/* The surface's frame is in the buffer at this address of the card's, in this process's address space; address 0:
 * no longer. 0, or an errno value (the kext did not take it: the frame is copied, as before). */
int  axm_pipe_scanout(uint32_t surface_id, uint64_t address, uint32_t width, uint32_t height, uint32_t row_bytes);

#endif
