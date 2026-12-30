/*
 * pointer.c - focus follows mouse, click to focus, and Alt+mouse move / float.
 */

#include "pointer.h"
#include "client.h"
#include "layout.h"
#include "navigator.h"
#include "wm.h"

#include <stdlib.h>

/* the Alt+button drag in progress */
static struct {
  xcb_window_t win;    /* XCB_NONE: no drag */
  int moved;           /* past DRAG_THRESHOLD: the window is being moved */
  int px, py;          /* pointer position at the start */
  int x, y;            /* window position at the start */
  int mx, my, pending; /* newest pointer position not applied yet */
  int64_t at;          /* monotonic ms of the last update */
} drag;

static int ignoring;          /* 1 while enter events caused by our own requests may still arrive */
static uint32_t ignore_until; /* the last request sequence number that belongs to us */

void pointer_ignore_enter(void) {
  /* The no-op is a request of ours that does nothing. Events caused by earlier requests carry
   * a lower sequence number than the no-op, so "no-op minus one" is the last one to ignore.
   * An event for real mouse movement afterwards has a sequence >= the no-op, so it is kept. */
  xcb_void_cookie_t ck = xcb_no_operation(conn);
  ignore_until = ck.sequence - 1;
  ignoring = 1;
}

void pointer_note_sequence(uint32_t sequence) {
  /* sequence numbers wrap around, so compare the difference as a signed number */
  if (ignoring && (int32_t)(sequence - ignore_until) > 0)
    ignoring = 0;
}

uint32_t pointer_event_mask(void) {
#if FOCUS_FOLLOWS_MOUSE
  return XCB_EVENT_MASK_ENTER_WINDOW;
#else
  return 0;
#endif
}

void pointer_set_grab(xcb_window_t win, int want_grab) {
  /* Click to focus: while the grab is on, every button press on this window is held back until
   * we have looked at it. A focused window needs no grab: its clicks and scrolling go straight
   * to the application, with no round trip through the WM. */
  xcb_ungrab_button(conn, XCB_BUTTON_INDEX_ANY, win, XCB_MOD_MASK_ANY);
  if (want_grab) /* left, middle, right only: scrolling goes straight to the application */
    for (uint8_t b = XCB_BUTTON_INDEX_1; b <= XCB_BUTTON_INDEX_3; b++)
      xcb_grab_button(conn, 0, win, XCB_EVENT_MASK_BUTTON_PRESS, XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC,
                      XCB_NONE, XCB_NONE, b, XCB_MOD_MASK_ANY);
}

void pointer_handle_enter(xcb_enter_notify_event_t *e) {
  if (!FOCUS_FOLLOWS_MOUSE || ignoring || drag.win || navigator_is_open())
    return;

  /* only real movement into the window: not grabs, and not moving from a child window */
  if (e->mode != XCB_NOTIFY_MODE_NORMAL || e->detail == XCB_NOTIFY_DETAIL_INFERIOR)
    return;

  Client *c = client_find(e->event);
  if (c && c != focused && client_visible(c))
    focus_client_hover(c); /* focus without raising, so hovering never reshuffles floating windows */
}

void pointer_init(void) {
  /* on the root window, so these win over the click-to-focus grabs on the clients.
   * Every NumLock/CapsLock combination, so it always works. */
  static const uint16_t locks[] = {0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2};
  for (uint8_t b = XCB_BUTTON_INDEX_1; b <= XCB_BUTTON_INDEX_2; b++) /* Alt+right goes to the app */
    for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); i++)
      xcb_grab_button(conn, 0, screen->root,
                      XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                          XCB_EVENT_MASK_BUTTON_MOTION,
                      XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE, b, DRAG_MOD | locks[i]);
}

/* DRAG_MOD + button. The window under the pointer is e->child: we do not reparent. */
static void drag_start(xcb_button_press_event_t *e) {
  if (drag.win || navigator_is_open())
    return;
  Client *c = client_find(e->child);
  if (!c || !client_visible(c))
    return;
  focus_client(c);
  if (c->fullscreen || c->scratch)
    return;
  if (e->detail == XCB_BUTTON_INDEX_2) {
    client_set_floating(c, !c->floating);
    return;
  }
  drag.win = c->win;
  drag.moved = 0;
  drag.px = e->root_x;
  drag.py = e->root_y;
  drag.pending = 0;
  drag.at = 0;
}

static void drag_update(int root_x, int root_y) {
  Client *c = client_find(drag.win); /* it may have closed in the middle of the drag */
  if (!c || !client_visible(c) || c->fullscreen) {
    drag.win = XCB_NONE;
    return;
  }
  int dx = root_x - drag.px, dy = root_y - drag.py;
  if (!drag.moved) {
    if (abs(dx) < DRAG_THRESHOLD && abs(dy) < DRAG_THRESHOLD)
      return; /* a click, not a drag: leave the window tiled */
    drag.moved = 1;
    drag.x = c->x; /* start from where the window is now, so it does not jump */
    drag.y = c->y;
    if (!c->floating) {
      c->fx = c->x;
      c->fy = c->y;
      c->fw = c->w;
      c->fh = c->h;
      client_set_floating(c, 1);
    }
  }
  layout_move_floating(c, drag.x + dx, drag.y + dy);
}

/* Only remember the position: the event loop applies the newest one (pointer_tick). */
void pointer_handle_motion(xcb_motion_notify_event_t *e) {
  if (!drag.win)
    return;
  drag.mx = e->root_x;
  drag.my = e->root_y;
  drag.pending = 1;
}

/* Apply a pending drag position. Returns how long poll() may sleep: -1 = forever. */
int pointer_tick(void) {
  if (!drag.win || !drag.pending)
    return -1;
  int64_t now = now_ms(), left = drag.at + DRAG_INTERVAL_MS - now;
  if (left > 0)
    return (int)left;
  drag.at = now;
  drag.pending = 0;
  drag_update(drag.mx, drag.my);
  return -1;
}

void pointer_handle_release(xcb_button_release_event_t *e) {
  if (!drag.win || e->detail != XCB_BUTTON_INDEX_1)
    return;
  drag_update(e->root_x, e->root_y); /* the final position, even if motion was skipped */
  drag.win = XCB_NONE;
}

void pointer_handle_button(xcb_button_press_event_t *e) {
  if (e->event == screen->root) { /* only our DRAG_MOD grab reports presses on the root */
    drag_start(e);
    return;
  }
  /* The grab held the click back: give it to the application as if nothing happened. Done first,
   * so it lands where the user clicked even if focusing scrolls the windows. */
  xcb_allow_events(conn, XCB_ALLOW_REPLAY_POINTER, e->time);
  xcb_flush(conn); /* the pointer is frozen until the server reads this */

  if (!navigator_is_open()) {
    Client *c = client_find(e->event);
    if (c && client_visible(c))
      focus_client(c); /* a click focuses and raises, even if hovering already gave it focus */
  }
}
