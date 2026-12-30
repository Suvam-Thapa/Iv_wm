#include "client.h"
#include "layout.h"
#include "navigator.h"
#include "pointer.h"
#include "wm.h"

#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcbext.h> /* xcb_poll_for_reply */

Client *focused;
int current_tag = 0;

#define BUCKETS 256
static Client *tag_head[NTAGS + 1], *tag_tail[NTAGS + 1]; /* one list per workspace + TAG_HIDDEN */
static Client *buckets[BUCKETS];                          /* window id -> Client */
static Client *tag_focus[NTAGS];                          /* the last focused window of each workspace */
static uint32_t next_seq;
static int layout_dirty, list_dirty, nav_dirty; /* work waiting for client_commit() */
static int titles_changed, props_stale;         /* same, for titles and other properties */
#define NAV_TITLE_MS 100                        /* redraw the navigator for titles this often at most */

#define MAX_PENDING 64 /* property requests in flight; replies arrive in the order sent */
static struct {
  xcb_window_t win;
  uint32_t id; /* Client.seq: the window may have been managed anew in between */
  unsigned sequence;
  uint8_t kind;
} pending[MAX_PENDING];
static unsigned pending_head, n_pending;
static xcb_window_t raised;        /* the window we raised last */
static xcb_window_t pending_focus; /* waits for a timestamp for WM_TAKE_FOCUS */
static Client *pads[MAX_SCRATCHPADS];
static int n_pads, cur_pad;
static xcb_window_t pad_return; /* who had the focus before a scratchpad was shown */
static uint32_t focus_seq;      /* request number of our newest SetInputFocus */

static void pads_hide(const Client *keep);
static void pad_show(int i);
static int pad_index(const Client *c);
static int is_ancestor(const Client *a, const Client *c);
static void raise_client(Client *c);
static int in_pad(const Client *c);
static void pad_forget(Client *c);
static void set_parent(Client *c, xcb_window_t win);
static int wants_floating(const Client *c);
static void refresh_grab(Client *c);
static void set_fullscreen(Client *c, int on);
static void update_floating(Client *c);
static void init_own_geometry(Client *c, const Client *parent, int w, int h);

/* ---------- list operations (private) ---------- */

static unsigned bucket_of(xcb_window_t w) {
  return (w * 2654435761u) >> 24;
} /* apps differ in the high bits */
_Static_assert(BUCKETS == 256, "bucket_of() returns 8 bits");

/* Put c on the list of c->tag: right after that workspace's focused window, else at the end. */
static void list_link(Client *c) {
  Client *after = c->tag < NTAGS ? tag_focus[c->tag] : NULL;
  if (!after || after == c || after->tag != c->tag)
    after = tag_tail[c->tag];
  c->prev = after;
  c->next = after ? after->next : tag_head[c->tag];
  if (c->next)
    c->next->prev = c;
  else
    tag_tail[c->tag] = c;
  if (after)
    after->next = c;
  else
    tag_head[c->tag] = c;
}

static void list_unlink(Client *c) {
  if (c->prev)
    c->prev->next = c->next;
  else
    tag_head[c->tag] = c->next;
  if (c->next)
    c->next->prev = c->prev;
  else
    tag_tail[c->tag] = c->prev;
}

static Client *client_add(xcb_window_t win, int tag) {
  Client *c = calloc(1, sizeof(Client));
  if (!c)
    return NULL;
  c->win = win;
  c->tag = tag;
  c->seq = next_seq++;
  list_link(c);
  c->hnext = buckets[bucket_of(win)];
  buckets[bucket_of(win)] = c;
  return c;
}

static void client_remove(Client *c) {
  list_unlink(c);
  for (Client **p = &buckets[bucket_of(c->win)]; *p; p = &(*p)->hnext)
    if (*p == c) {
      *p = c->hnext;
      break;
    }
  free(c);
}

Client *client_find(xcb_window_t win) {
  for (Client *c = buckets[bucket_of(win)]; c; c = c->hnext)
    if (c->win == win)
      return c;
  return NULL;
}

Client *client_first(int tag) { return tag_head[tag]; }

int client_visible(const Client *c) { return c->tag == current_tag; }

static int by_seq(const void *a, const void *b) {
  const Client *x = *(Client *const *)a, *y = *(Client *const *)b;
  return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* _NET_CLIENT_LIST: tells tools like wmctrl and polybar which windows we manage (oldest first). */
static void publish_client_list(void) {
  int n = 0;
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next)
      n++;

  Client **all = n ? malloc((size_t)n * sizeof(*all)) : NULL;
  xcb_window_t *wins = n ? malloc((size_t)n * sizeof(*wins)) : NULL;
  if (!n) {
    props_publish_client_list(NULL, 0);
  } else if (all && wins) {
    int i = 0;
    for (int t = 0; t <= NTAGS; t++)
      for (Client *c = tag_head[t]; c; c = c->next)
        all[i++] = c;
    qsort(all, (size_t)n, sizeof(*all), by_seq);
    for (i = 0; i < n; i++)
      wins[i] = all[i]->win;
    props_publish_client_list(wins, n);
  }
  free(all);
  free(wins);
}

void clients_free_all(void) {
  for (int t = 0; t <= NTAGS; t++) {
    for (Client *c = tag_head[t], *next; c; c = next) {
      next = c->next;
      free(c);
    }
    tag_head[t] = tag_tail[t] = NULL;
  }
  memset(buckets, 0, sizeof(buckets));
  focused = NULL;
  n_pads = cur_pad = 0;
  memset(tag_focus, 0, sizeof(tag_focus));
}

/* ---------- deferred work ---------- */

void client_layout_changed(void) { layout_dirty = 1; }

void client_layout_done(void) { layout_dirty = 0; }

void client_nav_changed(void) { nav_dirty = 1; }

void client_reset_raise(void) { raised = XCB_NONE; }

static void request_stale(void) {
  if (!props_stale)
    return;
  props_stale = 0;
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next)
      for (int k = 0; k < PROP_KINDS; k++) {
        uint8_t bit = (uint8_t)(1u << k);
        if (!(c->stale & bit) || (c->asked & bit)) /* one request at a time per property */
          continue;
        if (n_pending == MAX_PENDING) {
          props_stale = 1; /* the rest goes out when replies have made room */
          return;
        }
        unsigned i = (pending_head + n_pending++) % MAX_PENDING;
        pending[i].win = c->win;
        pending[i].id = c->seq;
        pending[i].kind = (uint8_t)k;
        pending[i].sequence = props_request(c->win, (PropKind)k);
        c->stale = (uint8_t)(c->stale & ~bit);
        c->asked |= bit;
      }
}

int client_commit(void) {
  static int64_t nav_at; /* when the navigator was last rebuilt */
  int wait = -1;

  if (layout_dirty) {
    layout_scroll_to(focused); /* a window closing to the left must not push this one off screen */
    relayout();
  }
  if (list_dirty)
    publish_client_list();
  if (titles_changed && !navigator_is_open())
    titles_changed = 0; /* opening it reads every changed title */
  if (titles_changed && !nav_dirty) {
    int64_t left = nav_at + NAV_TITLE_MS - now_ms();
    if (left > 0)
      wait = (int)left; /* a spinner in a title must not redraw on every frame */
    else
      nav_dirty = 1;
  }
  if (nav_dirty) {
    navigator_refresh();
    nav_at = now_ms();
    titles_changed = 0;
  }
  layout_dirty = list_dirty = nav_dirty = 0;
  request_stale();
  return wait;
}

void clients_sync_titles(void) {
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next)
      if (c->title_dirty)
        c->title_cookie = props_request_title(c->win);
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next)
      if (c->title_dirty) {
        props_reply_title(c->title_cookie, c->title, sizeof(c->title));
        c->title_px = 0;
        c->title_dirty = 0;
      }
}

/* ---------- focus ---------- */

/* A WM_PROTOCOLS message: "please close" (WM_DELETE_WINDOW) or "please take the focus". */
static void send_protocol(xcb_window_t win, xcb_atom_t protocol, xcb_timestamp_t time) {
  xcb_client_message_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.response_type = XCB_CLIENT_MESSAGE;
  ev.format = 32;
  ev.window = win;
  ev.type = props_atom_wm_protocols();
  ev.data.data32[0] = protocol;
  ev.data.data32[1] = time;
  xcb_send_event(conn, 0, win, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
}

static void set_x_focus(xcb_window_t win) {
  focus_seq = xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, win, XCB_CURRENT_TIME).sequence;
}

/* A "globally active" window (input no, TAKE_FOCUS) sets the focus itself, and may be slow or never
 * do it. Until then the keyboard must not stay on the old window, which may be off screen. Park it
 * on the root with the SAME timestamp, so that the app's own SetInputFocus is not rejected as old. */
static void offer_focus(const Client *c, xcb_timestamp_t time) {
  if (!c->accepts_input)
    focus_seq = xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, screen->root, time).sequence;
  send_protocol(c->win, props_atom_wm_take_focus(), time);
}

/* ICCCM 4.1.7: the four ways an app can want the keyboard focus.
 *   input yes, no message   we set the focus                       (most apps)
 *   input yes, TAKE_FOCUS   we set it AND tell the app
 *   input no,  TAKE_FOCUS   we only tell the app, it sets it itself (Java apps)
 *   input no,  no message   the app never wants the focus */
static void give_input_focus(Client *c) {
  if (!c->accepts_input && !c->take_focus) {
    set_x_focus(screen->root);
    return;
  }
  if (c->accepts_input)
    set_x_focus(c->win);
  if (c->take_focus) {
    /* ICCCM forbids CurrentTime here. Without an event timestamp, ask the server for one: the
     * message is sent when its PropertyNotify arrives, so nothing blocks. */
    if (event_time) {
      offer_focus(c, event_time);
    } else {
      pending_focus = c->win;
      props_request_timestamp();
    }
  }
}

static void set_grab(Client *c, int want) {
  if (c->grabbed == want)
    return;
  c->grabbed = want;
  pointer_set_grab(c->win, want);
}

static void raise_window(xcb_window_t win) {
  uint32_t above[] = {XCB_STACK_MODE_ABOVE};
  xcb_configure_window(conn, win, XCB_CONFIG_WINDOW_STACK_MODE, above);
}

/* Raise c, then the windows that must stay above it: its dialogs, and for a tiled window
 * every floating window. */
static void raise_client(Client *c) {
  raise_window(c->win);
  int all_floating = !c->floating && !c->fullscreen;
  for (Client *f = tag_head[c->tag]; f; f = f->next)
    if (f != c && f->floating && ((all_floating && !f->fullscreen) || is_ancestor(c, f)))
      raise_window(f->win);
  raised = c->win;
}

static int on_screen(const Client *c) { return c->x >= 0 && c->x + c->w <= screen->width_in_pixels; }

/* set_focus() decides the grab from where the window is at that moment. A later relayout can move
 * the focused window on or off the screen, so decide again. No request if nothing changed. */
void client_update_grab(void) {
  if (focused && client_visible(focused))
    set_grab(focused, focused->floating || !on_screen(focused));
}

static void set_focus(Client *c, int raise) {
  /* clicking or scrolling in the window that already has the focus and is on top: nothing to do */
  if (c && c == focused && (!raise || (raised == c->win && on_screen(c))))
    return;

  if (focused && focused != c)
    set_grab(focused, 1); /* the window losing focus watches clicks again */
  if (c && c != focused) {
    static uint32_t use_count;
    c->used = ++use_count;
  }
  focused = c;
  pending_focus = XCB_NONE;
  if (!c) {
    set_x_focus(screen->root);
  } else {
    /* a scratchpad must not overwrite the workspace's focus memory; TAG_HIDDEN has no slot */
    if (c->tag < NTAGS && !in_pad(c))
      tag_focus[c->tag] = c;
    give_input_focus(c);
    if (raise) {
      layout_reveal(c); /* hovering never scrolls, or the view would run away under the mouse */
      raise_client(c);
    }
    /* floating windows keep the grab (a click must still raise them), and so do columns that
     * peek in from the side (a click must scroll to them) */
    set_grab(c, c->floating || !on_screen(c));
  }
  props_publish_active(c ? c->win : XCB_NONE);
  if (raise) {
    navigator_raise();      /* an open navigator must stay above the window we just raised */
    pointer_ignore_enter(); /* restacking can put windows under a pointer that did not move */
  }
}

void focus_client(Client *c) { set_focus(c, 1); }

/* A floating window asked to restack itself. A focused fullscreen window stays on top (unless the
 * request comes from itself or its dialogs), and c's own dialogs stay above c. */
void client_restack_request(Client *c, uint16_t mask, const uint32_t *values) {
  if (focused && focused->fullscreen && c != focused && !is_ancestor(focused, c))
    return;
  xcb_configure_window(conn, c->win, mask, values);
  for (Client *d = tag_head[c->tag]; d; d = d->next)
    if (is_ancestor(c, d))
      raise_window(d->win);
  raised = XCB_NONE;
  navigator_raise();
  pointer_ignore_enter();
}

void focus_client_hover(Client *c) { set_focus(c, 0); }

/* The focus fell back to the root window (a popup or another tool let go of it): take it back. */
void client_focus_lost(void) {
  if (focused && focused->accepts_input) /* others would send it to the root again: a loop */
    give_input_focus(focused);
}

/* A managed window got the X focus without us giving it (the app called XSetInputFocus). A dialog
 * of the focused window is followed; anything else gets the focus taken back. Only SetInputFocus is
 * used here: answering with WM_TAKE_FOCUS could make the app move the focus again, in a loop. */
void client_focus_in(xcb_window_t win, uint32_t sequence) {
  /* An event from before our newest SetInputFocus is old news. Acting on it would pull the focus
   * back to a window we have just left. */
  if ((int32_t)(sequence - focus_seq) < 0 || (focused && focused->win == win))
    return;
  Client *c = client_find(win);
  if (!c)
    return;
  if (!focused) /* empty workspace: a hidden window must not keep the keyboard */
    set_x_focus(screen->root);
  else if (client_visible(c) && is_ancestor(focused, c))
    focus_client(c);
  else if (focused->accepts_input) /* take-focus-only and no-input windows: we cannot set it */
    set_x_focus(focused->win);
}

/* Focus the next (dir > 0) or previous (dir < 0) window of the current workspace, wrapping around.
 * The order is what you see: the columns left to right, then the floating windows.
 * A focused scratchpad only cycles with its own dialogs, and scratchpads are skipped otherwise. */
static void focus_step(int dir) {
  Client *first = NULL, *last = NULL, *before = NULL, *after = NULL;
  int pad = focused ? in_pad(focused) : 0;
  int seen = 0;

  for (int floating = 0; floating <= 1; floating++)
    for (Client *c = tag_head[current_tag]; c; c = c->next) {
      if (!c->floating != !floating || in_pad(c) != pad)
        continue;
      if (!first)
        first = c;
      if (c == focused) {
        before = last;
        seen = 1;
      } else if (seen && !after) {
        after = c;
      }
      last = c;
    }

  Client *to = dir > 0 ? (after ? after : first) : (before ? before : last);
  if (!to)
    return;
  focus_client(to); /* a fullscreen window stays fullscreen: coming back shows it again */
}

void focus_next(void) { focus_step(+1); }

void focus_prev(void) { focus_step(-1); }

/* The window used most recently before the focused one, on any workspace. Scratchpads have their
 * own keys and are skipped. Looked up on demand, so a closed window leaves nothing behind. */
void focus_last(void) {
  Client *best = NULL;
  for (int t = 0; t < NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next)
      if (c != focused && c->used && !in_pad(c) && (!best || c->used > best->used))
        best = c;
  if (!best)
    return;
  if (focused && in_pad(focused))
    pads_hide(NULL); /* do not leave the scratchpad covering where we go */
  client_goto(best);
}

/* Floating windows share the list but not the strip, so they are stepped over. No wrapping. */
void move_focused_column(int dir) {
  Client *c = focused;
  if (!c || c->floating || !client_visible(c))
    return;
  Client *o = dir < 0 ? c->prev : c->next;
  while (o && o->floating)
    o = dir < 0 ? o->prev : o->next;
  if (!o)
    return;

  list_unlink(c);
  c->prev = dir < 0 ? o->prev : o;
  c->next = dir < 0 ? o : o->next;
  if (c->prev)
    c->prev->next = c;
  else
    tag_head[c->tag] = c;
  if (c->next)
    c->next->prev = c;
  else
    tag_tail[c->tag] = c;

  layout_scroll_to(c);
  relayout();
  client_nav_changed();
}

/* Go to a window wherever it is: its workspace is shown first, if it is not the current one. */
void client_goto(Client *c) {
  if (c->tag == TAG_HIDDEN) { /* a hidden scratchpad, or a dialog of one: show the scratchpad */
    Client *pad = c;
    for (int i = 0; pad && !pad->scratch && i < 32; i++) /* a dialog of a dialog ... */
      pad = client_find(pad->parent);
    if (pad && pad->scratch) {
      pad_show(pad_index(pad));
      if (c != pad && client_visible(c))
        focus_client(c);
    }
    return;
  }
  if (c->tag != current_tag) {
    tag_focus[c->tag] = c; /* view_tag() focuses the remembered window of that workspace: this one */
    view_tag(c->tag);
  } else {
    focus_client(c);
  }
}

/* ---------- closing windows ---------- */

/* Ask the app to close itself. It may save its work, ask a question, or even refuse. */
void close_focused(void) {
  if (!focused)
    return;

  if (focused->supports_delete)
    send_protocol(focused->win, props_atom_wm_delete(), last_time);
  else
    xcb_kill_client(conn, focused->win); /* the app has no polite way to close */
}

void kill_focused(void) {
  if (!focused)
    return;
  xcb_kill_client(conn, focused->win);
}

/* ---------- showing and hiding ---------- */

/* Hide the way dwm does: the window stays mapped and only moves off the left edge of the screen.
 * Nothing has to be mapped and painted again when it comes back: relayout() just moves it. */
static void hide_client(Client *c) {
  int w = c->w > c->sw ? c->w : c->sw; /* sw: what the server still has */
  if (!w)
    w = screen->width_in_pixels;
  int off = -2 * w < INT16_MIN ? INT16_MIN : -2 * w; /* X positions are 16 bit: no wrapping */
  if (c->sx == off)
    return; /* already off screen */
  c->sx = (int16_t)off;
  if (off + w <= 0) {
    uint32_t x[] = {(uint32_t)off};
    xcb_configure_window(conn, c->win, XCB_CONFIG_WINDOW_X, x);
  } else { /* wider than X coordinates can push off the screen: shrink it too */
    c->sw = screen->width_in_pixels;
    uint32_t v[] = {(uint32_t)off, c->sw};
    xcb_configure_window(conn, c->win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_WIDTH, v);
  }
}

static int marked_tag = 0; /* "home" workspace bookmark, defaults to workspace 1 */
static int last_tag = 0;   /* the workspace we were on before the last switch */

void view_tag(int tag) {
  if (tag < 0 || tag >= NTAGS || tag == current_tag)
    return;

  int old = current_tag;
  pads_hide(NULL); /* a scratchpad never stays behind on a workspace */
  if (old != marked_tag)
    last_tag = old;
  current_tag = tag;

  Client *f = tag_focus[tag];
  if (!f || f->tag != tag)
    f = tag_head[tag];
  layout_scroll_to(f); /* decided first, so the windows move once */
  relayout();          /* first bring the new workspace's windows on screen ... */

  for (Client *c = tag_head[old]; c; c = c->next) /* ... then move the old ones away */
    hide_client(c);
  props_publish_desktop(tag); /* for bars and pagers: after the windows, which the user sees */

  client_reset_raise(); /* f may be a carried window that was raised last: restack anyway */
  focus_client(f);      /* NULL is fine: focus goes back to the root window. It also calls
                         * pointer_ignore_enter(), which covers the moves above */
}

/* Change a window's workspace; its dialogs go with it. Only bookkeeping, no screen changes. */
static void retag(Client *c, int tag) {
  int from = c->tag;
  if (from == tag)
    return;
  list_unlink(c);
  if (from < NTAGS && tag_focus[from] == c)
    tag_focus[from] = NULL;
  c->tag = tag;
  list_link(c);
  if (tag != TAG_HIDDEN)
    props_set_desktop(c->win, tag);

  for (Client *d = tag_head[from], *next; d; d = next) {
    next = d->next;
    if (d->parent == c->win && !d->scratch) {
      retag(d, tag);
      next = tag_head[from]; /* the list changed under us: start again */
    }
  }
}

/* Send a window to a workspace and update the screen. */
static void move_client(Client *c, int tag) {
  if (tag < 0 || tag >= NTAGS || tag == c->tag || c->scratch || c->tag == TAG_HIDDEN)
    return;
  int from = c->tag;
  /* the neighbour that takes over if the focus leaves with c (its dialogs leave too) */
  Client *next = c->prev;
  while (next && is_ancestor(c, next))
    next = next->prev;
  if (!next)
    for (next = c->next; next && is_ancestor(c, next);)
      next = next->next;
  retag(c, tag);
  layout_scroll_to(focused); /* NULL or no longer here: does nothing */
  relayout();
  if (tag != current_tag)
    for (Client *d = tag_head[tag]; d; d = d->next)
      hide_client(d); /* every descendant; a no-op for those already off screen */
  if (FOCUS_FOLLOWS_MOUSE)
    pointer_ignore_enter();
  if (from == current_tag && focused && focused->tag != current_tag)
    focus_client(next);
  client_nav_changed();
}

void move_focused_to_tag(int tag) {
  if (focused)
    move_client(focused, tag);
}

void marktag(void) { marked_tag = current_tag; }

void jumptomark(void) { view_tag(current_tag != marked_tag ? marked_tag : last_tag); }

void shiftview(int n) { view_tag(((current_tag + n) % NTAGS + NTAGS) % NTAGS); }

void shifttag(int n) {
  if (!focused || focused->scratch) /* release a scratchpad first, then move it */
    return;
  Client *c = focused;
  int t = ((c->tag + n) % NTAGS + NTAGS) % NTAGS;
  if (t == c->tag)
    return;

  /* Change the tag of the window by hand and then switch workspace once. The window stays on screen
   * the whole time: view_tag() only hides windows whose tag is the OLD one, and ours is not. */
  retag(c, t);
  tag_focus[t] = c; /* so the workspace we jump to focuses the window we carried */
  view_tag(t);
  client_nav_changed();
}

/* ---------- managing windows ---------- */

#define MAX_DEPTH 32 /* longest dialog chain we follow */

/* Is a an ancestor (parent, grandparent ...) of c? */
static int is_ancestor(const Client *a, const Client *c) {
  for (int i = 0; c && i < MAX_DEPTH; i++) {
    c = client_find(c->parent);
    if (c == a)
      return 1;
  }
  return 0;
}

/* Record WM_TRANSIENT_FOR, refusing a window that names itself or closes a loop. */
static void set_parent(Client *c, xcb_window_t win) {
  const Client *p = client_find(win);
  c->parent = win == c->win || (p && (p == c || is_ancestor(c, p))) ? XCB_NONE : win;
}

static int wants_floating(const Client *c) {
  if (c->scratch || in_pad(c)) /* a tiled dialog of a scratchpad would be hidden with it or under it */
    return 1;
  if (c->float_choice) /* the user's choice beats the application's hints */
    return c->float_choice > 0;
  return c->hints.fixed || c->type_floating == 1 || (c->type_floating < 0 && c->parent);
}

/* The click grab follows both the focus and the floating state. */
static void refresh_grab(Client *c) { set_grab(c, c != focused || c->floating); }

/* Hints or parent changed: tile or float accordingly. */
static void update_floating(Client *c) {
  int f = wants_floating(c);
  if (f == c->floating)
    return;
  if (f && !c->float_choice) /* the user's own toggle keeps the floating geometry it has */
    init_own_geometry(c, client_find(c->parent), c->w, c->h);
  c->floating = f;
  refresh_grab(c);
  client_reset_raise();
  if (c == focused)
    layout_scroll_to(c);
  relayout();

  /* restack: a window that now floats goes on top; a newly tiled one goes under the floating ones */
  Client *top = f ? c : focused;
  if (top && client_visible(top) && (!focused || !focused->fullscreen)) {
    raise_client(top);
    if (top != focused)
      raised = XCB_NONE;
    navigator_raise();
    pointer_ignore_enter();
  }
}

/* Alt+drag, Alt+middle click and the key binding end up here. A window that floats this way keeps
 * the floating geometry it had last (the first time: centered, FLOAT_SCALE_PERCENT). */
void client_set_floating(Client *c, int on) {
  if (!c || c->scratch || c->fullscreen || c->floating == on)
    return;
  c->float_choice = on ? 1 : -1;
  update_floating(c);
}

void toggle_floating_focused(void) {
  if (focused)
    client_set_floating(focused, !focused->floating);
}

/* A window got a new parent (or lost it) while we manage it. */
static void reparent(Client *c, xcb_window_t win) {
  set_parent(c, win);
  if (c->scratch)
    return;
  const Client *p = client_find(c->parent);
  int tag = p ? p->tag : c->tag == TAG_HIDDEN ? current_tag : c->tag;
  update_floating(c);
  if (tag == c->tag)
    return;
  retag(c, tag);
  if (tag != current_tag)
    for (Client *d = tag_head[tag]; d; d = d->next)
      hide_client(d);
  layout_dirty = 1;
  client_nav_changed();
  if (focused && !client_visible(focused))
    focus_client(tag_head[current_tag]);
}

/* Floating geometry: 60% of the screen, centered. */
static void init_float_geometry(Client *c) {
  c->fw = screen->width_in_pixels * FLOAT_SCALE_PERCENT / 100;
  c->fh = screen->height_in_pixels * FLOAT_SCALE_PERCENT / 100;
  c->fx = (int16_t)((screen->width_in_pixels - c->fw) / 2);
  c->fy = (int16_t)((screen->height_in_pixels - c->fh) / 2);
}

/*
 * Placement for a window that floats on its own (dialog, splash, fixed size...):
 * it keeps the size it has now (w and h), and appears in the middle of its parent window,
 * or of the screen when it has none.
 */
static void init_own_geometry(Client *c, const Client *parent, int w, int h) {
  if (w <= 0 || h <= 0) { /* the server did not tell us: use a sensible default */
    w = 400;
    h = 300;
  }

  int sw = screen->width_in_pixels, sh = screen->height_in_pixels;
  if (w > sw * 9 / 10)
    w = sw * 9 / 10;
  if (h > sh * 9 / 10)
    h = sh * 9 / 10;
  size_hints_apply(&c->hints, &w, &h);

  int cx = sw / 2, cy = sh / 2;
  if (parent && parent->w > 0) { /* even a hidden parent keeps its last position */
    cx = parent->x + parent->w / 2;
    cy = parent->y + parent->h / 2;
  }

  int x = cx - w / 2, y = cy - h / 2;
  if (x > sw - w)
    x = sw - w;
  if (y > sh - h)
    y = sh - h;
  if (x < 0)
    x = 0;
  if (y < 0)
    y = 0;

  c->fx = (int16_t)x;
  c->fy = (int16_t)y;
  c->fw = (uint16_t)w;
  c->fh = (uint16_t)h;
}

/* Must be sent before the property requests, or a change in between is lost for good. */
static void select_events(xcb_window_t win, uint32_t mask) {
  xcb_change_window_attributes(conn, win, XCB_CW_EVENT_MASK, &mask);
}

#define CLIENT_EVENTS (XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_FOCUS_CHANGE | pointer_event_mask())

/* Start managing a window whose properties have been read. While adopting windows at startup,
 * layout and focus are left to the caller, which does them once for all windows. */
static void manage_window(xcb_window_t win, const WindowInfo *info, int adopting) {
  /* docks, tooltips, menus, notifications: show them, but they are not our business */
  if (info->kind == KIND_DESKTOP || info->kind == KIND_UNMANAGED) {
    select_events(win, XCB_EVENT_MASK_NO_EVENT);
    if (info->kind == KIND_DESKTOP) {
      uint32_t below = XCB_STACK_MODE_BELOW;
      xcb_configure_window(conn, win, XCB_CONFIG_WINDOW_STACK_MODE, &below);
    }
    xcb_map_window(conn, win);
    client_reset_raise();
    navigator_raise(); /* they appear on top: they must not cover an open navigator */
    return;
  }

  /* a dialog belongs to the workspace of its parent; a window may ask for one with _NET_WM_DESKTOP */
  Client *parent = info->transient_for != XCB_NONE ? client_find(info->transient_for) : NULL;
  int tag = parent                                          ? parent->tag
            : (info->desktop >= 0 && info->desktop < NTAGS) ? info->desktop
                                                            : current_tag;

  Client *c = client_add(win, tag);
  if (!c)
    return;

  set_parent(c, info->transient_for);
  c->type_floating = info->type_floating;
  c->hints = info->hints;
  c->accepts_input = info->accepts_input;
  c->take_focus = info->take_focus;
  c->supports_delete = info->supports_delete;
  memcpy(c->title, info->title, sizeof(c->title)); /* same size: both use TITLE_LEN */
  memcpy(c->cls, info->cls, sizeof(c->cls));       /* and CLASS_LEN */
  c->floating = wants_floating(c);
  c->fullscreen = info->fullscreen; /* apps like mpv ask before they open */

  if (c->floating)
    init_own_geometry(c, parent, info->width, info->height);
  else
    init_float_geometry(c);

  set_grab(c, 1); /* unfocused until focus_client() says otherwise */
  props_set_wm_state(win, PROPS_STATE_NORMAL);
  if (tag != TAG_HIDDEN)
    props_set_desktop(win, tag);
  props_append_client_list(win); /* newest goes last: no need to rebuild and sort */
  client_nav_changed();

  c->w = (uint16_t)info->width; /* the real size, so that hiding can move all of it away */
  c->h = (uint16_t)info->height;

  if (!client_visible(c)) {
    hide_client(c); /* every managed window is mapped; this one off the screen */
    xcb_map_window(conn, win);
  } else if (!adopting) {
    if (!c->floating)
      pads_hide(NULL); /* a new ordinary window must not open underneath a scratchpad */
    relayout();        /* size it before it appears */
    xcb_map_window(conn, win);
    client_reset_raise();
    focus_client(c);
  }
}

void manage(xcb_window_t win) {
  if (client_find(win))
    return;

  /* kind, parent, size hints, title, class, state and geometry: one round trip */
  select_events(win, CLIENT_EVENTS);
  WindowRequest req = props_request_window(win);
  WindowInfo info;
  if (props_reply_window(&req, &info)) /* 0: the window is already gone */
    manage_window(win, &info, 0);
}

/* The window was destroyed, or (withdrawn) it still exists but the app took it off the screen. */
static void release(xcb_window_t win, int withdrawn) {
  Client *c = client_find(win);
  if (!c)
    return;

  if (withdrawn) { /* take back everything we put on the window */
    uint32_t none[] = {XCB_EVENT_MASK_NO_EVENT};
    xcb_change_window_attributes(conn, win, XCB_CW_EVENT_MASK, none);
    pointer_set_grab(win, 0);
    props_set_wm_state(win, PROPS_STATE_WITHDRAWN);
    props_delete_wm_properties(win);
  }

  int was_focused = (c == focused);
  if (client_visible(c))
    layout_dirty = 1; /* many windows closing at once cost one relayout */

  /* pick the window that gets the focus before this one leaves the list: its parent first */
  Client *replacement = NULL;
  if (was_focused) {
    replacement = client_find(c->parent);
    if (!replacement || replacement == c || !client_visible(replacement))
      replacement = c->prev ? c->prev : c->next;
    if (c->scratch) { /* like hiding it: go back to where we were */
      Client *back = client_find(pad_return);
      if (back && back != c && client_visible(back))
        replacement = back;
    }
  }

  for (int t = 0; t < NTAGS; t++)
    if (tag_focus[t] == c)
      tag_focus[t] = NULL;

  if (was_focused)
    focused = NULL; /* nothing may point at the client once it is freed */
  if (pending_focus == win)
    pending_focus = XCB_NONE;
  if (c->scratch)
    pad_forget(c);
  /* dialogs of a hidden window would stay invisible forever: bring them back */
  for (Client *d = tag_head[TAG_HIDDEN], *next; d; d = next) {
    next = d->next;
    if (d != c && !d->scratch && d->parent == c->win) {
      retag(d, current_tag);
      next = tag_head[TAG_HIDDEN];
      layout_dirty = 1;
    }
  }
  client_remove(c);
  list_dirty = 1;
  client_nav_changed();

  if (was_focused)
    focus_client(replacement);
}

void unmanage(xcb_window_t win) { release(win, 0); }

/* ---------- fullscreen ---------- */

static void set_fullscreen(Client *c, int on) {
  if (c->fullscreen == on)
    return;

  c->fullscreen = on;
  props_set_fullscreen_state(c->win, on); /* the app learns what happened from this property */
  layout_scroll_to(focused);              /* the strip changed width: keep the focused column in view */
  relayout();

  if (!client_visible(c))
    return;

  if (c == focused || !focused) {
    client_reset_raise();
    focus_client(c); /* raises it; leaving fullscreen puts dialogs above it again */
  } else if (c->floating || layout_is_monocle()) {
    /* a window that is not focused asked for fullscreen: show it, but keep focus where it is.
     * (A column just becomes wide at its own place.) */
    raise_client(c);
    raised = XCB_NONE; /* it is not the focused window */
    navigator_raise();
    pointer_ignore_enter();
  }
}

void toggle_fullscreen_focused(void) {
  if (focused && !focused->scratch) /* scratchpads have a fixed size */
    set_fullscreen(focused, !focused->fullscreen);
}

/* ---------- scratchpads ---------- */

static int pad_index(const Client *c) {
  for (int i = 0; i < n_pads; i++)
    if (pads[i] == c)
      return i;
  return -1;
}

/* a scratchpad, or one of its dialogs */
static int in_pad(const Client *c) {
  int in = c->scratch;
  for (int i = 0; i < n_pads; i++)
    in |= is_ancestor(pads[i], c);
  return in;
}

static void pad_forget(Client *c) {
  int i = pad_index(c);
  if (i < 0)
    return;
  memmove(&pads[i], &pads[i + 1], (size_t)(n_pads - i - 1) * sizeof(pads[0]));
  n_pads--;
  if (cur_pad > i || cur_pad >= n_pads)
    cur_pad = cur_pad > 0 ? cur_pad - 1 : 0;
  c->scratch = 0;
}

/* Move every shown scratchpad except keep to the hidden list. The focus is left to the caller. */
static void pads_hide(const Client *keep) {
  int hidden = 0;
  for (int i = 0; i < n_pads; i++) {
    Client *c = pads[i];
    if (c == keep || c->tag == TAG_HIDDEN)
      continue;
    retag(c, TAG_HIDDEN);
    hidden = 1;
  }
  if (!hidden)
    return;
  for (Client *c = tag_head[TAG_HIDDEN]; c; c = c->next)
    hide_client(c);
  layout_dirty = 1;
}

/* Show scratchpad i (and only that one) centered on the current workspace, and focus it. */
static void pad_show(int i) {
  if (i < 0 || i >= n_pads)
    return;
  Client *c = pads[i];
  if (focused && !in_pad(focused)) /* remember who to give the focus back to */
    pad_return = focused->win;
  pads_hide(c); /* never two at once */
  if (c->tag == TAG_HIDDEN)
    retag(c, current_tag);
  cur_pad = i;

  int w = screen->width_in_pixels * SCRATCH_SCALE_PERCENT / 100;
  int h = screen->height_in_pixels * SCRATCH_SCALE_PERCENT / 100;
  size_hints_apply(&c->hints, &w, &h);
  c->fw = (uint16_t)w;
  c->fh = (uint16_t)h;
  c->fx = (int16_t)((screen->width_in_pixels - w) / 2);
  c->fy = (int16_t)((screen->height_in_pixels - h) / 2);

  relayout();
  client_reset_raise();
  focus_client(c);
}

/* The scratchpad on the screen, or NULL. */
static Client *pad_shown(void) {
  for (int i = 0; i < n_pads; i++)
    if (pads[i]->tag == current_tag)
      return pads[i];
  return NULL;
}

void scratch_toggle(void) {
  if (n_pads == 0)
    return;
  Client *c = pad_shown();
  if (!c || (focused != c && !(focused && is_ancestor(c, focused)))) {
    pad_show(c ? pad_index(c) : cur_pad); /* hidden, or shown without the focus */
    return;
  }
  pads_hide(NULL);
  Client *back = client_find(pad_return);
  if (!back || !client_visible(back))
    back = tag_head[current_tag];
  focus_client(back);
}

void scratch_cycle(void) {
  if (pad_shown()) /* only switches between scratchpads while one is on the screen */
    pad_show((cur_pad + 1) % n_pads);
}

void scratch_mark_focused(void) {
  Client *c = focused;
  if (!c)
    return;

  if (c->scratch) { /* release it: it stays here, as it was before */
    pad_forget(c);
    c->floating = wants_floating(c);
    c->fx = c->ofx;
    c->fy = c->ofy;
    c->fw = c->ofw;
    c->fh = c->ofh;
    refresh_grab(c);
    relayout();
    client_reset_raise();
    focus_client(c);
    return;
  }

  if (n_pads >= MAX_SCRATCHPADS)
    return;
  for (int i = 0; i < n_pads; i++) /* a dialog family holds at most one scratchpad */
    if (is_ancestor(pads[i], c) || is_ancestor(c, pads[i]))
      return;
  if (c->fullscreen)
    set_fullscreen(c, 0);
  c->ofx = c->fx;
  c->ofy = c->fy;
  c->ofw = c->fw;
  c->ofh = c->fh;
  c->scratch = c->floating = 1;
  pad_return = XCB_NONE; /* don't keep a window remembered for another scratchpad */
  refresh_grab(c);
  pads[n_pads++] = c;
  for (Client *d = tag_head[c->tag]; d; d = d->next) /* dialogs it already has float too */
    if (d != c && is_ancestor(c, d))
      update_floating(d);
  pad_show(n_pads - 1);
}

/* A ClientMessage sent to the root window: "please change the state of this window". */
void client_message(xcb_client_message_event_t *e) {
  if (e->format != 32)
    return;

  /* "bring this window to the front": a notification was clicked, a link opened in a running browser */
  if (e->type == props_atom_active_window()) {
    Client *target = client_find(e->window);
    /* data32[0] == 1: the application itself asks. config.h says if that may switch workspace. */
    if (target && (ACTIVATE_SWITCHES_TAG || client_visible(target) || e->data.data32[0] != 1)) {
      event_time = e->data.data32[1]; /* the sender's timestamp, 0 if it gave none */
      client_goto(target);
    }
    return;
  }

  /* "switch to workspace N" (wmctrl -s, pagers): view_tag() checks the range */
  if (e->type == props_atom_current_desktop()) {
    event_time = e->data.data32[1]; /* with a timestamp, WM_TAKE_FOCUS needs no round trip */
    view_tag((int)e->data.data32[0]);
    return;
  }

  /* a pager or wmctrl moves a window to another workspace */
  if (e->type == props_atom_wm_desktop()) {
    Client *target = client_find(e->window);
    if (target && e->data.data32[0] < NTAGS)
      move_client(target, (int)e->data.data32[0]);
    return;
  }

  /* a pager or wmctrl -c asks to close a window */
  if (e->type == props_atom_close_window()) {
    Client *target = client_find(e->window);
    if (target && target->supports_delete)
      send_protocol(target->win, props_atom_wm_delete(), last_time);
    else if (target)
      xcb_kill_client(conn, target->win);
    return;
  }

  if (e->type != props_atom_net_wm_state())
    return;

  Client *c = client_find(e->window);
  if (!c)
    return;

  xcb_atom_t fs = props_atom_fullscreen();
  if (e->data.data32[1] != fs && e->data.data32[2] != fs)
    return; /* some other state (maximized, above...): not supported */

  uint32_t action = e->data.data32[0]; /* 0 = remove, 1 = add, 2 = toggle */
  if (action > 2)
    return;
  int on = (action == 1) ? 1 : (action == 0) ? 0 : !c->fullscreen;
  if (on && c->scratch) /* same rule as the key binding: scratchpads have a fixed size */
    return;
  set_fullscreen(c, on);
}

static void apply_property(Client *c, PropKind kind, const xcb_get_property_reply_t *r) {
  int input = c->accepts_input, take = c->take_focus;
  switch (kind) {
  case PROP_TRANSIENT:
    reparent(c, props_parse_transient(r));
    break;
  case PROP_CLASS:
    props_parse_class(r, c->cls, sizeof(c->cls));
    c->title_px = 0; /* the class is shown when there is no title */
    client_nav_changed();
    break;
  case PROP_WM_HINTS:
    c->accepts_input = props_parse_accepts_input(r);
    break;
  case PROP_PROTOCOLS: {
    int takes, deletes;
    props_parse_protocols(r, &takes, &deletes);
    c->take_focus = (uint8_t)takes;
    c->supports_delete = (uint8_t)deletes;
    break;
  }
  case PROP_SIZE_HINTS: {
    SizeHints old = c->hints;
    props_parse_size_hints(r, &c->hints);
    if (!memcmp(&old, &c->hints, sizeof(old)))
      break;
    update_floating(c); /* a fixed-size window cannot live in a tile */
    if (client_visible(c))
      layout_dirty = 1; /* floating windows are placed with the new hints */
    break;
  }
  default:
    break;
  }
  if (c == focused && (input != c->accepts_input || take != c->take_focus))
    give_input_focus(c);
}

int client_collect_replies(void) {
  int got = 0;
  while (n_pending) {
    void *reply = NULL;
    xcb_generic_error_t *err = NULL;
    if (!xcb_poll_for_reply(conn, pending[pending_head].sequence, &reply, &err))
      break; /* not here yet */
    Client *c = client_find(pending[pending_head].win);
    uint32_t id = pending[pending_head].id;
    PropKind kind = (PropKind)pending[pending_head].kind;
    pending_head = (pending_head + 1) % MAX_PENDING;
    n_pending--;
    got = 1;
    if (c && c->seq == id) {
      uint8_t bit = (uint8_t)(1u << kind);
      c->asked = (uint8_t)(c->asked & ~bit);
      if (c->stale & bit) /* it changed again while we were waiting */
        props_stale = 1;
      if (reply)
        apply_property(c, kind, reply);
    }
    free(reply);
    free(err);
  }
  return got;
}

/* An application changed one of its properties. Only note it: client_commit() asks. */
void client_property_changed(xcb_property_notify_event_t *e) {
  if (e->window == props_wm_window()) { /* the timestamp we asked for */
    if (pending_focus && focused && focused->win == pending_focus)
      offer_focus(focused, e->time);
    pending_focus = XCB_NONE;
    return;
  }

  Client *c = client_find(e->window);
  if (!c)
    return;

  if (props_is_title_property(e->atom)) {
    c->title_dirty = 1; /* terminals and browsers change titles all the time: don't ask yet */
    titles_changed = 1;
    return;
  }

  PropKind kind;
  if (e->atom == XCB_ATOM_WM_TRANSIENT_FOR)
    kind = PROP_TRANSIENT;
  else if (e->atom == XCB_ATOM_WM_CLASS)
    kind = PROP_CLASS;
  else if (e->atom == XCB_ATOM_WM_HINTS)
    kind = PROP_WM_HINTS;
  else if (e->atom == props_atom_wm_protocols())
    kind = PROP_PROTOCOLS;
  else if (e->atom == XCB_ATOM_WM_NORMAL_HINTS)
    kind = PROP_SIZE_HINTS;
  else
    return;
  c->stale |= (uint8_t)(1u << kind);
  props_stale = 1;
}

/* We never unmap a window ourselves, so this is always the app withdrawing it. */
void handle_unmap_notify(xcb_window_t win) { release(win, 1); }

static int viewable(xcb_get_window_attributes_cookie_t ck) {
  xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(conn, ck, NULL);
  int v = a && a->map_state == XCB_MAP_STATE_VIEWABLE && !a->override_redirect;
  free(a);
  return v;
}

/* Sleep until every window in asked[] has closed or ms have passed. Returns how many are left, at
 * the start of the array. Their STRUCTURE_NOTIFY events must already be selected. */
static int wait_closed(xcb_window_t *asked, int n, int ms) {
  int64_t end = now_ms() + ms;
  while (n > 0 && !xcb_connection_has_error(conn)) {
    xcb_generic_event_t *ev = xcb_poll_for_event(conn);
    if (!ev) {
      int64_t left = end - now_ms();
      struct pollfd fd = {xcb_get_file_descriptor(conn), POLLIN, 0};
      if (left <= 0 || poll(&fd, 1, (int)left) == 0)
        break;
      continue;
    }
    xcb_window_t gone = XCB_NONE;
    if ((ev->response_type & ~0x80) == XCB_UNMAP_NOTIFY)
      gone = ((xcb_unmap_notify_event_t *)ev)->window;
    else if ((ev->response_type & ~0x80) == XCB_DESTROY_NOTIFY)
      gone = ((xcb_destroy_notify_event_t *)ev)->window;
    free(ev);
    for (int i = 0; i < n; i++)
      if (asked[i] == gone) {
        asked[i] = asked[--n];
        break;
      }
    if (now_ms() >= end) /* a steady stream of events must not extend the wait */
      break;
  }
  return n;
}

/* Stop being the WM. Without this, a "save changes?" dialog opened during the grace period sends a
 * MapRequest that nobody answers, and a click on a grabbed window freezes the pointer. */
void clients_release(void) {
  uint32_t none = XCB_EVENT_MASK_NO_EVENT;
  xcb_change_window_attributes(conn, screen->root, XCB_CW_EVENT_MASK, &none);
  xcb_ungrab_key(conn, XCB_GRAB_ANY, screen->root, XCB_MOD_MASK_ANY);
  xcb_ungrab_button(conn, XCB_BUTTON_INDEX_ANY, screen->root, XCB_MOD_MASK_ANY);
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = tag_head[t]; c; c = c->next) {
      set_grab(c, 0);
      /* other workspaces, and columns parked beside the screen, come back on it */
      if (t != current_tag || c->sx < 0 || c->sx >= screen->width_in_pixels) {
        uint32_t x = 0;
        xcb_configure_window(conn, c->win, XCB_CONFIG_WINDOW_X, &x);
      }
    }
  xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, XCB_INPUT_FOCUS_POINTER_ROOT, XCB_CURRENT_TIME);
}

/*
 * Used when the WM quits: close every window on the screen, on every workspace.
 * Only mapped windows: toolkits and daemons (emacs, clipboard, input method) own unmapped helper
 * windows, and killing one of those drops the whole connection before the app can save.
 *
 * Windows that understand WM_DELETE_WINDOW are asked politely first. After QUIT_GRACE_MS the ones
 * that are still there are killed. The others are killed at once, unless their application is one
 * we are waiting for (killing any window of it would kill all of it).
 */
void clients_kill_all(void) {
  xcb_window_t mine_1 = props_wm_window();  /* our own windows must stay: killing them  */
  xcb_window_t mine_2 = navigator_window(); /* would disconnect us in the middle of this */
  uint32_t client_bits = ~xcb_get_setup(conn)->resource_id_mask; /* which app owns an id */

  clients_release();

  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(conn, xcb_query_tree(conn, screen->root), NULL);
  int n = tree ? xcb_query_tree_children_length(tree) : 0;
  xcb_window_t *kids = tree ? xcb_query_tree_children(tree) : NULL;
  size_t cap = n > 0 ? (size_t)n : 1;
  xcb_window_t *asked = malloc(cap * sizeof(*asked));
  xcb_window_t *rude = malloc(cap * sizeof(*rude));
  xcb_get_window_attributes_cookie_t *ck = malloc(cap * sizeof(*ck));
  int n_asked = 0, n_rude = 0;

  if (asked && rude && ck) {
    /* select first, then look: a window closing after the look is then sure to send an event */
    uint32_t watch = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    for (int i = 0; i < n; i++) {
      if (kids[i] != mine_1 && kids[i] != mine_2)
        xcb_change_window_attributes(conn, kids[i], XCB_CW_EVENT_MASK, &watch);
      ck[i] = xcb_get_window_attributes(conn, kids[i]);
    }
    int n_open = 0; /* kids[] is compacted to the windows on the screen */
    for (int i = 0; i < n; i++)
      if (viewable(ck[i]) && kids[i] != mine_1 && kids[i] != mine_2)
        kids[n_open++] = kids[i];
    /* events from before the look are out of date: drop them */
    for (xcb_generic_event_t *old; (old = xcb_poll_for_queued_event(conn));)
      free(old);
    for (int i = 0; i < n_open; i++) {
      Client *c = client_find(kids[i]); /* windows we never managed have to be asked */
      if (c ? c->supports_delete : props_supports_delete(kids[i])) {
        send_protocol(kids[i], props_atom_wm_delete(), last_time);
        asked[n_asked++] = kids[i];
      } else {
        rude[n_rude++] = kids[i];
      }
    }
    for (int i = 0; i < n_rude; i++) {
      int k = 0;
      while (k < n_asked && (asked[k] & client_bits) != (rude[i] & client_bits))
        k++;
      if (k == n_asked)
        xcb_kill_client(conn, rude[i]);
    }
    xcb_flush(conn);

    n_asked = wait_closed(asked, n_asked, QUIT_GRACE_MS); /* give the polite ones time */
    for (int i = 0; i < n_asked; i++)                     /* the ones that did not close in time */
      xcb_kill_client(conn, asked[i]);
  }
  free(asked);
  free(rude);
  free(ck);
  free(tree);

  /* Round trip: wait for the server's reply so we know it handled every kill
   * request before we disconnect. */
  free(xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), NULL));
}

/*
 * At startup: manage the windows that are already on the screen. All requests are sent before any
 * reply is read, and the layout and focus are done once at the end.
 */
void clients_adopt_existing(void) {
  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(conn, xcb_query_tree(conn, screen->root), NULL);
  if (!tree)
    return;

  xcb_window_t *wins = xcb_query_tree_children(tree); /* stacking order, bottom first */
  int m = xcb_query_tree_children_length(tree);
  xcb_get_window_attributes_cookie_t *attrs = m > 0 ? malloc((size_t)m * sizeof(*attrs)) : NULL;
  WindowRequest *reqs = m > 0 ? malloc((size_t)m * sizeof(*reqs)) : NULL;

  if (attrs && reqs) {
    for (int i = 0; i < m; i++)
      attrs[i] = xcb_get_window_attributes(conn, wins[i]);

    int want = 0;
    for (int i = 0; i < m; i++) {
      xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(conn, attrs[i], NULL);
      /* override_redirect windows (menus, bars) are not ours; unmapped ones will send a MapRequest */
      if (a && !a->override_redirect && a->map_state == XCB_MAP_STATE_VIEWABLE &&
          wins[i] != props_wm_window())
        wins[want++] = wins[i];
      free(a);
    }

    for (int i = 0; i < want; i++) {
      select_events(wins[i], CLIENT_EVENTS);
      reqs[i] = props_request_window(wins[i]);
    }
    for (int i = 0; i < want; i++) {
      WindowInfo info;
      if (props_reply_window(&reqs[i], &info))
        manage_window(wins[i], &info, 1);
    }

    relayout();
    focus_client(tag_head[current_tag]);
  }
  free(attrs);
  free(reqs);
  free(tree);
}
