#ifndef LAYOUT_H
#define LAYOUT_H

#include <xcb/xcb.h>

#include "client.h"

/* There is one layout. Tiled windows are columns in a strip that scrolls sideways, or, on a workspace in
 * monocle mode, each one gets the whole screen. Floating windows are not part of either. */
void layout_toggle_monocle(void); /* for the current workspace only */
int layout_is_monocle(void);
int layout_scroll_to(const Client *c); /* set the scroll so c is visible; 1 if it changed */
void layout_reveal(const Client *c);   /* the same, then lay out again if needed */
void layout_screen_resized(void);      /* call after the screen size changed */
void relayout(void);                   /* recompute geometry for all clients and apply it */
void layout_handle_configure_request(xcb_configure_request_event_t *cr);

/* dx and dy are steps: -1, 0 or +1. A column only has a width to change; layout_move() is for
 * floating windows. */
void layout_resize(int dx, int dy);
void layout_toggle_full_width(void); /* focused column: full screen width and back */
void layout_move(int dx, int dy);
void layout_move_floating(Client *c, int x, int y); /* part of it stays on the screen */

#endif
