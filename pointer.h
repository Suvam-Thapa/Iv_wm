#ifndef POINTER_H
#define POINTER_H

#include <stdint.h>
#include <xcb/xcb.h>

/* The event mask bits the pointer code needs on a client window. */
uint32_t pointer_event_mask(void);

/* Click-to-focus: 1 = hold back clicks on this window until the WM has seen them (unfocused
 * windows), 0 = let clicks go straight to the application (the focused window). */
void pointer_set_grab(xcb_window_t win, int want_grab);

void pointer_handle_enter(xcb_enter_notify_event_t *e);
void pointer_handle_button(xcb_button_press_event_t *e);
void pointer_handle_motion(xcb_motion_notify_event_t *e);
void pointer_handle_release(xcb_button_release_event_t *e);

int pointer_tick(void);  /* apply the pending drag; returns the poll() timeout in ms */
void pointer_init(void); /* grab DRAG_MOD + mouse buttons */

/*
 * When we move, raise, map or hide windows, the server reports that the pointer
 * "entered" whatever ended up under it, even though the mouse did not move.
 * pointer_ignore_enter() marks everything caused by our requests so far, and
 * pointer_note_sequence() tells us when events after that point arrive.
 */
void pointer_ignore_enter(void);
void pointer_note_sequence(uint32_t sequence);

#endif
