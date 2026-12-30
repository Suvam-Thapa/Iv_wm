#ifndef NAVIGATOR_H
#define NAVIGATOR_H

#include <xcb/xcb.h>

void navigator_init(void); /* load a font, create the GC, intern atoms */
void navigator_cleanup(void);

int navigator_open(void); /* 1 if it opened and asked for the keyboard */
void navigator_close(void);
void navigator_idle(void); /* housekeeping, after everything has been sent */
int navigator_is_open(void);
xcb_window_t navigator_window(void); /* XCB_NONE when closed */
void navigator_handle_key(xcb_key_press_event_t *kp);
void navigator_handle_expose(xcb_window_t win);
void navigator_raise(void);   /* keep the navigator above other windows */
void navigator_refresh(void); /* rebuild the list if it is open (windows opened or closed) */

#endif
