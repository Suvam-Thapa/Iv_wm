#ifndef WM_H
#define WM_H

#include <X11/Xlib.h>
#include <stdint.h>
#include <xcb/xcb.h>

#include "config.h"

/* shared state, defined in wm.c */
extern xcb_connection_t *conn;
extern xcb_screen_t *screen;
extern int running;
extern Display *dpy;               /* the same connection, seen through Xlib (Xft needs it) */
extern xcb_timestamp_t event_time; /* server time of the event being handled, 0 if it has none */
extern xcb_timestamp_t last_time;  /* newest server time seen */

int64_t now_ms(void); /* monotonic clock */

#endif
