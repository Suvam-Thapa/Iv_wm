#ifndef CLIENT_H
#define CLIENT_H

#include <stdint.h>
#include <xcb/xcb.h>

#include "config.h"
#include "props.h"

typedef struct Client {
  /* first cache line: everything a list walk, lookup or relayout touches */
  struct Client *next;  /* neighbours on the same workspace */
  struct Client *hnext; /* next in the same hash bucket */
  xcb_window_t win;
  int tag;            /* the workspace this window belongs to */
  uint8_t fullscreen; /* covers the whole screen until it leaves fullscreen */
  uint8_t floating;   /* dialogs and fixed-size windows: placed by their own geometry, not the layout */
  int16_t x, y;
  uint16_t w, h;  /* current geometry, set by the layout */
  int16_t sx, sy; /* geometry last sent to the server: unchanged windows get no request */
  uint16_t sw, sh;
  xcb_window_t parent; /* WM_TRANSIENT_FOR: the window this dialog belongs to */
  struct Client *prev;

  /* warm: focus, floating geometry, hints */
  int16_t fx, fy; /* remembered floating geometry */
  uint16_t fw, fh;
  uint8_t grabbed;         /* is the click-to-focus button grab on? */
  uint8_t accepts_input;   /* WM_HINTS input flag: may we call SetInputFocus on it? */
  uint8_t take_focus;      /* does it want a WM_TAKE_FOCUS message when it gets the focus? */
  uint8_t supports_delete; /* WM_DELETE_WINDOW is in WM_PROTOCOLS */
  uint8_t scratch;         /* is it a scratchpad? */
  int8_t type_floating;    /* from _NET_WM_WINDOW_TYPE: 1 floating, 0 normal, -1 not set */
  uint8_t span;            /* column width in sixths of the screen, 0 = COLUMN_DEFAULT */
  int8_t float_choice;     /* what the user chose: 0 nothing, 1 floating, -1 tiled */
  uint8_t unfull_span;     /* span to go back to when full width is toggled off */
  uint32_t used;           /* when it last got the focus: the highest is the most recent */
  uint32_t seq;            /* order of arrival: keeps each workspace list in a stable order */
  int16_t ofx, ofy;        /* floating geometry from before it became a scratchpad */
  uint16_t ofw, ofh;
  SizeHints hints; /* sizes the application can live with */

  /* cold: navigator only */
  uint8_t stale, asked; /* bit per PropKind: changed / request on its way */
  int title_dirty;      /* title changed; read it only when somebody looks */
  int title_px;         /* width of the title in the navigator's font, 0 = not measured */
  TitleCookie title_cookie;
  char title[TITLE_LEN]; /* kept up to date through PropertyNotify */
  char cls[CLASS_LEN];   /* WM_CLASS class name */
} Client;

/* one extra list after the workspaces: hidden scratchpads (and their dialogs) live there */
#define TAG_HIDDEN NTAGS

extern Client *focused;
extern int current_tag;

Client *client_find(xcb_window_t win); /* hash lookup */
Client *client_first(int tag);         /* first window of a workspace; follow ->next */

int client_commit(void); /* deferred work, once per batch; returns a poll() timeout in ms, -1 = none */
int client_collect_replies(void); /* apply property replies that arrived; 1 if there were any */
void client_layout_changed(void); /* lay out again at the end of this batch of events */
void client_nav_changed(void);    /* the navigator list is out of date */
void client_reset_raise(void);    /* something else changed the stacking order */
void client_layout_done(void);    /* a relayout just happened: drop the pending one */
void client_restack_request(Client *c, uint16_t mask, const uint32_t *values);
void clients_sync_titles(void);      /* read every changed title, all requests first */
int client_visible(const Client *c); /* is it on the current workspace? */
void client_update_grab(void);       /* windows moved: recheck the focused window's click grab */

void manage(xcb_window_t win);
void unmanage(xcb_window_t win);
void handle_unmap_notify(xcb_window_t win);
void client_property_changed(xcb_property_notify_event_t *e); /* title, class, size hints */
void client_message(xcb_client_message_event_t *e);           /* _NET_WM_STATE requests */
void toggle_fullscreen_focused(void);
void client_set_floating(Client *c, int on); /* the user's choice; it sticks to the window */
void toggle_floating_focused(void);

void view_tag(int tag);            /* switch workspace */
void move_focused_to_tag(int tag); /* send the focused window to another workspace */
void marktag(void);                /* bookmark the current workspace as "home" */
void jumptomark(void);             /* toggle between home and the previous workspace */
void shiftview(int n);             /* n workspaces forward (negative: back), wrapping */
void shifttag(int n);              /* move the focused window n workspaces and follow it */

void client_goto(Client *c);        /* show its workspace if needed, then focus and raise it */
void focus_client(Client *c);       /* focus and raise */
void focus_client_hover(Client *c); /* focus without raising (used when the mouse moves) */
void client_focus_lost(void);
void client_focus_in(xcb_window_t win, uint32_t sequence); /* a managed window received the X focus */
void focus_next(void);
void focus_prev(void);
void focus_last(void);             /* jump to the window that had the focus before this one */
void move_focused_column(int dir); /* swap the focused column with its left (-1) or right (+1) one */
void close_focused(void);          /* polite: WM_DELETE_WINDOW, or kill if the app does not support it */
void kill_focused(void);           /* force: always kills the app's connection */

void scratch_mark_focused(void); /* make the focused window a scratchpad, or release it */
void scratch_toggle(void);       /* show / hide the current scratchpad */
void scratch_cycle(void);        /* show the next scratchpad */

void clients_adopt_existing(void); /* manage the windows that were already open when we started */
void clients_release(void);        /* give the windows back, on screen, without closing them */
void clients_kill_all(void);       /* close every window, politely first (used on quit) */
void clients_free_all(void);

#endif
