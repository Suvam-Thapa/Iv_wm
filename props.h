#ifndef PROPS_H
#define PROPS_H

#include <stddef.h>
#include <xcb/xcb.h>

#define TITLE_LEN 96 /* bytes kept of a window title */
#define CLASS_LEN 48 /* bytes kept of a WM_CLASS class name */

/* What the application told us about the sizes it can live with (WM_NORMAL_HINTS). 0 = not set. */
typedef struct {
  int min_w, min_h;
  int max_w, max_h;
  int base_w, base_h;
  int inc_w, inc_h; /* the size changes in steps of this many pixels (terminals: one character) */
  int fixed;        /* min == max: the window cannot be resized */
} SizeHints;

typedef enum {
  KIND_NORMAL,   /* an ordinary window: goes into the layout */
  KIND_FLOATING, /* dialog, utility, splash, transient...: floats above the layout */
  KIND_DESKTOP,  /* like unmanaged, but stays below everything */
  KIND_UNMANAGED /* dock, tooltip, menu, notification...: just map it and leave it alone */
} WindowKind;

/* Everything we want to know about a window that is about to be managed. */
typedef struct {
  WindowKind kind;
  int type_floating;          /* from _NET_WM_WINDOW_TYPE: 1 floating, 0 normal, -1 not set */
  xcb_window_t transient_for; /* XCB_NONE if there is none */
  SizeHints hints;
  char title[TITLE_LEN];
  char cls[CLASS_LEN];
  int fullscreen;      /* did the app ask to start fullscreen? */
  int accepts_input;   /* WM_HINTS "input" flag: 0 = the app does not want SetInputFocus */
  int take_focus;      /* WM_TAKE_FOCUS is in WM_PROTOCOLS: the app wants to be told to focus */
  int desktop;         /* _NET_WM_DESKTOP, -1 if not set */
  int supports_delete; /* WM_DELETE_WINDOW is in WM_PROTOCOLS */
  int width, height;   /* the size the window has right now (0 if the server did not answer) */
} WindowInfo;

typedef xcb_get_property_cookie_t PropCookie;
typedef struct {
  PropCookie net, old; /* _NET_WM_NAME and WM_NAME */
} TitleCookie;
typedef struct {
  PropCookie type, trans, hints, cls, state, wmh, proto, desktop;
  TitleCookie title;
  xcb_get_geometry_cookie_t geom;
} WindowRequest;

/* Reads all of the above with ONE round trip: every request is sent first, then every reply is read. */
WindowRequest props_request_window(xcb_window_t win);              /* sends; ask for many, then collect */
int props_reply_window(const WindowRequest *req, WindowInfo *out); /* 0: the window is gone */
TitleCookie props_request_title(xcb_window_t win);
void props_reply_title(TitleCookie ck, char *out, size_t cap);

#define PROPS_STATE_WITHDRAWN 0
#define PROPS_STATE_NORMAL 1
void props_set_wm_state(xcb_window_t win, uint32_t state); /* ICCCM WM_STATE */
void props_set_desktop(xcb_window_t win, int tag);         /* _NET_WM_DESKTOP */
void props_delete_wm_properties(xcb_window_t win);         /* for a withdrawn window */
void props_request_timestamp(void);                        /* a PropertyNotify on props_wm_window() follows */
xcb_atom_t props_atom_wm_desktop(void);
xcb_atom_t props_atom_close_window(void); /* _NET_CLOSE_WINDOW: "please close this window" */

/* Properties read again after a PropertyNotify. props_request() returns the sequence number to
 * give to xcb_poll_for_reply(), so nothing has to block. */
typedef enum {
  PROP_TRANSIENT,
  PROP_CLASS,
  PROP_WM_HINTS,
  PROP_PROTOCOLS,
  PROP_SIZE_HINTS,
  PROP_KINDS
} PropKind;
unsigned props_request(xcb_window_t win, PropKind kind);
xcb_window_t props_parse_transient(const xcb_get_property_reply_t *r);
void props_parse_class(const xcb_get_property_reply_t *r, char *out, size_t cap);
int props_supports_delete(xcb_window_t win); /* asks and waits: for windows we do not manage */
int props_parse_accepts_input(const xcb_get_property_reply_t *r);
void props_parse_protocols(const xcb_get_property_reply_t *r, int *take_focus, int *supports_delete);
void props_parse_size_hints(const xcb_get_property_reply_t *r, SizeHints *out);

/* Window title (_NET_WM_NAME, else WM_NAME) and class name, as plain UTF-8 without control chars. */
int props_is_title_property(xcb_atom_t atom); /* is this PropertyNotify about the title? */

/* EWMH: tell applications which parts of the standard this WM understands. */
void props_setup_ewmh(void);
xcb_window_t props_wm_window(void); /* the invisible window that carries the WM's name */

/* Atoms used by client.c */
xcb_atom_t props_atom_wm_protocols(void);
xcb_atom_t props_atom_wm_delete(void);
xcb_atom_t props_atom_wm_take_focus(void);
xcb_atom_t props_atom_active_window(void);   /* _NET_ACTIVE_WINDOW: "please focus this window" */
xcb_atom_t props_atom_current_desktop(void); /* _NET_CURRENT_DESKTOP: "please switch workspace" */

/* EWMH state that tools like wmctrl, rofi and polybar read from the root window. */
void props_publish_client_list(const xcb_window_t *wins, int n);
void props_append_client_list(xcb_window_t win);
void props_publish_active(xcb_window_t win); /* XCB_NONE when nothing has focus */
void props_publish_desktop(int tag);

/* _NET_WM_STATE_FULLSCREEN */
xcb_atom_t props_atom_net_wm_state(void);
xcb_atom_t props_atom_fullscreen(void);
void props_set_fullscreen_state(xcb_window_t win, int on); /* publish the state on the window */

/* Adjust a wanted size so that it satisfies the hints (min, max AND the resize steps). */
void size_hints_apply(const SizeHints *hints, int *w, int *h);

/* Only keep a wanted size between the hints' min and max (no resize steps). */
void size_hints_clamp(const SizeHints *hints, int *w, int *h);

#endif
