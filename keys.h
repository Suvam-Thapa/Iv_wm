#ifndef KEYS_H
#define KEYS_H

#include <xcb/xcb.h>

void keys_init(void);
void keys_grab_keyboard(int owner_events); /* sends the request; does not wait */
int keys_collect_reply(void);              /* undo if the grab was refused; 1 if the reply arrived */
void keys_cleanup(void);
void keys_handle_mapping(xcb_mapping_notify_event_t *e); /* keyboard layout changed */
void keys_handle_xkb(const xcb_generic_event_t *ev);     /* the same, as XKB reports it */
void keys_handle_press(xcb_key_press_event_t *kp);
void keys_handle_release(xcb_key_release_event_t *kr);
int keys_tick(void); /* cancel an expired prefix; returns the poll() timeout in ms, -1 = none */
xcb_keysym_t keys_keysym(xcb_keycode_t code, uint16_t state); /* keysym, honoring Shift */

#endif
