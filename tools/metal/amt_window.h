/* SPDX-License-Identifier: MIT */
/* arcxe-metal --window (tools/metal/amt_window.m): a window of the program's own with Metal content, on a screen. */
#ifndef AMT_WINDOW_H
#define AMT_WINDOW_H

#import "amt.h"

struct amt_window_options {
    const char *view;       /* "layer", "mtkview", "skview", "scnview" */
    double seconds;         /* how long the window stays (default 20) */
    unsigned w, h;          /* the content's size in points (default 640 x 480) */
    const char *script;     /* steps done to the window while it draws, separated by commas: resize, move, cover, minimize */
    bool fbonly;            /* the layer's framebufferOnly (its surfaces cannot be read back on a GPU of Apple's then) */
    const char *capture;    /* a picture of the program's own window into this file, if the process already may */
};

/* Shows the window, draws for the time, checks, closes it. False only if it could not run at all. */
bool amt_window(struct amt *t, const struct amt_window_options *o);

/* The window's scene through a layer that is in no window: nothing is shown (part "layer", test "scene"). */
bool amt_window_scene_unseen(struct amt *t, unsigned frames, unsigned w, unsigned h, bool record);

#endif
