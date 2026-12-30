#include "layout.h"
#include "client.h"
#include "navigator.h"
#include "pointer.h"
#include "wm.h"

#include <string.h>

typedef struct {
  int16_t x, y;
  uint16_t w, h;
} Rect;

static int monocle[NTAGS]; /* per workspace: 0 = grid, 1 = every tiled window is full screen */
#define FLOAT_MIN 100      /* a floating window never gets smaller than this */
#define KEEP_VISIBLE 50    /* at least this many pixels of a moved window stay on screen */

static int clamp(int v, int lo, int hi);

/* ---------- layout functions: they only compute geometry ---------- */

static void set_rect(Client *c, Rect r) {
  c->x = r.x;
  c->y = r.y;
  c->w = r.w;
  c->h = r.h;
}

/* first client at or after c that is placed by the layout (not floating). A fullscreen column keeps
 * its place in the strip, so the other columns do not move or resize when it enters or leaves. */
static Client *next_tiled(Client *c) {
  while (c && c->floating)
    c = c->next;
  return c;
}

static int count_tiled(void) {
  int n = 0;
  for (Client *c = next_tiled(client_first(current_tag)); c; c = next_tiled(c->next))
    n++;
  return n;
}

/* Scrolling columns: every tiled window is a full-height column, left to right in order of arrival.
 * The strip can be wider than the screen; scroll[] says how far each workspace is scrolled.
 * A single window takes the whole screen. */
static int scroll[NTAGS];

/* a fullscreen column is as wide as the screen; its own width comes back afterwards */
static int span_of(const Client *c) { return c->fullscreen ? 6 : c->span ? c->span : COLUMN_DEFAULT; }

/* Where column c begins and ends in the strip, in pixels. Both come from the running total of
 * sixths, so 1/3 + 2/3 fills the screen exactly. Returns the width of the whole strip. */
static int strip_find(const Client *c, int sw, int *left, int *right) {
  int sum = 0;
  for (Client *d = next_tiled(client_first(current_tag)); d; d = next_tiled(d->next)) {
    if (d == c) {
      *left = sw * sum / 6;
      *right = sw * (sum + span_of(d)) / 6;
    }
    sum += span_of(d);
  }
  return sw * sum / 6;
}

static void scroll_layout(Rect a) {
  int n = count_tiled();
  if (n == 0)
    return;
  Client *first = next_tiled(client_first(current_tag));
  if (n == 1) { /* a single window takes the whole screen */
    scroll[current_tag] = 0;
    set_rect(first, a);
    return;
  }

  int left = 0, right = 0;
  int total = strip_find(NULL, a.w, &left, &right);
  /* never leave empty space after the last column (a window closed, for example) */
  scroll[current_tag] = clamp(scroll[current_tag], 0, total - a.w);

  int sum = 0;
  for (Client *c = first; c; c = next_tiled(c->next)) {
    int x0 = a.w * sum / 6;
    sum += span_of(c);
    int w = a.w * sum / 6 - x0;
    /* park far-away columns just outside the screen: X positions are only 16 bit */
    int x = clamp(x0 - scroll[current_tag], -w, a.w);
    set_rect(c, (Rect){a.x + x, a.y, w, a.h});
  }
}

static void monocle_layout(Rect a) {
  /* every window gets the full area; the focused one is raised on top */
  for (Client *c = next_tiled(client_first(current_tag)); c; c = next_tiled(c->next))
    set_rect(c, a);
}

/* A window placed by its own geometry, shrunk or grown to what its size hints allow. */
static void set_own_rect(Client *c) {
  int w = c->fw, h = c->fh;
  size_hints_apply(&c->hints, &w, &h);
  set_rect(c, (Rect){c->fx, c->fy, (uint16_t)w, (uint16_t)h});
}

/* ---------- applying geometry (the XCB side) ---------- */

static int apply(Client *c) { /* 1 if a request was sent */
  uint16_t w = c->w ? c->w : 1, h = c->h ? c->h : 1;
  int moved = !c->sw || c->x != c->sx || c->y != c->sy; /* sw == 0: server position unknown */
  int resized = w != c->sw || h != c->sh;
  if (!moved && !resized)
    return 0; /* the server already has this */

  /* Send only what changed. A plain move (a workspace switch) must not name the size: the X server
   * treats any request with width or height in it as a resize, which costs more than a move. */
  uint32_t values[5];
  uint16_t mask = 0;
  int n = 0;
  if (moved) {
    mask |= XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y;
    values[n++] = (uint32_t)c->x;
    values[n++] = (uint32_t)c->y;
  }
  if (resized) { /* also true the first time (sw is 0), which is when the border is removed */
    mask |= XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH;
    values[n++] = w;
    values[n++] = h;
    values[n++] = 0;
  }
  c->sx = c->x;
  c->sy = c->y;
  c->sw = w;
  c->sh = h;
  xcb_configure_window(conn, c->win, mask, values);
  return 1;
}

void relayout(void) {
  client_layout_done();
  Rect area = {0, 0, screen->width_in_pixels, screen->height_in_pixels};

  if (monocle[current_tag])
    monocle_layout(area);
  else
    scroll_layout(area);

  /* floating windows keep their own geometry */
  for (Client *c = client_first(current_tag); c; c = c->next)
    if (c->floating)
      set_own_rect(c);

  /* a fullscreen window covers the whole screen. A tiled one in the strip already does, at its own
   * place; floating windows and monocle need it said */
  for (Client *c = client_first(current_tag); c; c = c->next)
    if (c->fullscreen && (c->floating || monocle[current_tag]))
      set_rect(c, area);

  int changed = 0;
  for (Client *c = client_first(current_tag); c; c = c->next)
    changed |= apply(c);
  client_update_grab();
  if (changed && FOCUS_FOLLOWS_MOUSE)
    pointer_ignore_enter(); /* moved windows must not steal focus from a pointer that stood still */
}

/* Scroll just far enough that c is completely visible. Only the number changes here: call this
 * before relayout(), so that every window moves once. 1 if the scroll position changed. */
int layout_scroll_to(const Client *c) {
  if (!c || monocle[current_tag] || !client_visible(c) || c->floating)
    return 0;
  if (count_tiled() < 2)
    return 0;

  int sw = screen->width_in_pixels, left = -1, right = 0;
  int total = strip_find(c, sw, &left, &right);
  if (left < 0)
    return 0;
  int off = clamp(scroll[current_tag], right - sw, left);
  off = clamp(off, 0, total - sw);
  if (off == scroll[current_tag])
    return 0;
  scroll[current_tag] = off;
  return 1;
}

void layout_reveal(const Client *c) {
  if (layout_scroll_to(c))
    relayout();
}

int layout_is_monocle(void) { return monocle[current_tag]; }

void layout_toggle_monocle(void) {
  monocle[current_tag] = !monocle[current_tag];
  layout_scroll_to(focused);
  relayout();
  if (focused) {
    client_reset_raise();
    focus_client(focused); /* re-raise the focused window: it is the one to show */
  }
}

/* ---------- keyboard resizing and moving ---------- */

static int clamp(int v, int lo, int hi) {
  if (v < lo || hi < lo) /* a tiny screen can reverse the bounds */
    return lo;
  if (v > hi)
    return hi;
  return v;
}

/* The screen size changed (xrandr): keep floating windows on the screen, then lay out again. */
void layout_screen_resized(void) {
  int sw = screen->width_in_pixels, sh = screen->height_in_pixels;
  for (int t = 0; t <= NTAGS; t++)
    for (Client *c = client_first(t); c; c = c->next) {
      int w = c->fw > sw ? sw : c->fw;
      int h = c->fh > sh ? sh : c->fh;
      c->fw = (uint16_t)w;
      c->fh = (uint16_t)h;
      c->fx = (int16_t)clamp(c->fx, 0, sw - w);
      c->fy = (int16_t)clamp(c->fy, 0, sh - h);
      if (c->scratch) { /* the geometry restored on release must fit the new screen too */
        c->ofw = (uint16_t)(c->ofw > sw ? sw : c->ofw);
        c->ofh = (uint16_t)(c->ofh > sh ? sh : c->ofh);
        c->ofx = (int16_t)clamp(c->ofx, 0, sw - c->ofw);
        c->ofy = (int16_t)clamp(c->ofy, 0, sh - c->ofh);
      }
    }
  layout_scroll_to(focused);
  relayout();
}

/* Make a column one step narrower (dir -1) or wider (+1). */
static void step_column(Client *c, int dir) {
  static const int steps[] = COLUMN_STEPS;
  const int n = sizeof(steps) / sizeof(steps[0]);
  int i = 0;
  while (i < n - 1 && steps[i] < span_of(c))
    i++;
  int span = steps[clamp(i + dir, 0, n - 1)];
  if (span == span_of(c))
    return;
  if (span == 6)
    c->unfull_span = c->span;
  c->span = span;
  layout_scroll_to(c); /* a wider column may stick out of the screen: scroll to it */
  relayout();
}

void layout_toggle_full_width(void) {
  Client *c = focused;
  if (!c || c->floating || c->fullscreen || monocle[current_tag])
    return;
  if (c->span == 6) {
    c->span = c->unfull_span;
  } else {
    c->unfull_span = c->span;
    c->span = 6;
  }
  layout_scroll_to(c);
  relayout();
}

void layout_resize(int dx, int dy) {
  if (!focused || focused->fullscreen || focused->scratch)
    return; /* nothing to resize */

  if (!focused->floating) { /* a column: only its width changes */
    if (dx && !monocle[current_tag] && count_tiled() > 1)
      step_column(focused, dx);
    return;
  }

  /* a window already smaller than FLOAT_MIN must not grow when asked to shrink */
  int min_w = focused->fw < FLOAT_MIN ? focused->fw : FLOAT_MIN;
  int min_h = focused->fh < FLOAT_MIN ? focused->fh : FLOAT_MIN;
  int w = clamp(focused->fw + dx * FLOAT_STEP, min_w, screen->width_in_pixels);
  int h = clamp(focused->fh + dy * FLOAT_STEP, min_h, screen->height_in_pixels);
  /* keep the saved size inside the app's min/max, so a key press never goes "past the end" and
   * then needs several dead presses to come back (resize steps are not applied here: a step
   * bigger than FLOAT_STEP would make the window stuck) */
  size_hints_clamp(&focused->hints, &w, &h);
  focused->fw = (uint16_t)w;
  focused->fh = (uint16_t)h;
  /* a window hanging off the left or top edge must not shrink out of sight */
  layout_move_floating(focused, focused->fx, focused->fy);
}

/* Put a floating window somewhere (keys or mouse drag). Part of it always stays on the screen. */
void layout_move_floating(Client *c, int x, int y) {
  c->fx = (int16_t)clamp(x, KEEP_VISIBLE - c->fw, screen->width_in_pixels - KEEP_VISIBLE);
  c->fy = (int16_t)clamp(y, KEEP_VISIBLE - c->fh, screen->height_in_pixels - KEEP_VISIBLE);
  client_layout_changed(); /* key repeat and motion: once per batch */
}

void layout_move(int dx, int dy) {
  if (!focused || !focused->floating || focused->fullscreen || focused->scratch)
    return;
  layout_move_floating(focused, focused->fx + dx * FLOAT_STEP, focused->fy + dy * FLOAT_STEP);
}

/* ---------- ConfigureRequest ---------- */

/* ICCCM: when we ignore a resize request, tell the client its real geometry. */
static void send_configure_notify(Client *c) {
  /* xcb_send_event() always reads 32 bytes; this struct has only 28 */
  union {
    xcb_configure_notify_event_t e;
    char wire[32];
  } u;
  memset(&u, 0, sizeof(u));
  u.e.response_type = XCB_CONFIGURE_NOTIFY;
  u.e.event = c->win;
  u.e.window = c->win;
  u.e.above_sibling = XCB_NONE;
  u.e.x = c->x;
  u.e.y = c->y;
  u.e.width = c->w;
  u.e.height = c->h;
  u.e.border_width = 0;
  u.e.override_redirect = 0;
  xcb_send_event(conn, 0, c->win, XCB_EVENT_MASK_STRUCTURE_NOTIFY, u.wire);
}

void layout_handle_configure_request(xcb_configure_request_event_t *cr) {
  Client *c = client_find(cr->window);
  uint16_t m = cr->value_mask;

  if (!c) {
    /* Not managed yet (apps usually configure themselves before mapping): honor it. */
    uint32_t values[7];
    int i = 0;
    if (m & XCB_CONFIG_WINDOW_X)
      values[i++] = cr->x;
    if (m & XCB_CONFIG_WINDOW_Y)
      values[i++] = cr->y;
    if (m & XCB_CONFIG_WINDOW_WIDTH)
      values[i++] = cr->width;
    if (m & XCB_CONFIG_WINDOW_HEIGHT)
      values[i++] = cr->height;
    if (m & XCB_CONFIG_WINDOW_BORDER_WIDTH)
      values[i++] = cr->border_width;
    if (m & XCB_CONFIG_WINDOW_SIBLING)
      values[i++] = cr->sibling;
    if (m & XCB_CONFIG_WINDOW_STACK_MODE)
      values[i++] = cr->stack_mode;
    xcb_configure_window(conn, cr->window, m, values);
    return;
  }

  if (!c->fullscreen && !c->scratch && c->floating) {
    /* floating windows may decide their own geometry */
    if (m & XCB_CONFIG_WINDOW_X)
      c->fx = cr->x;
    if (m & XCB_CONFIG_WINDOW_Y)
      c->fy = cr->y;
    if (m & XCB_CONFIG_WINDOW_WIDTH)
      c->fw = cr->width;
    if (m & XCB_CONFIG_WINDOW_HEIGHT)
      c->fh = cr->height;
    if (m & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y)) { /* never let it move off the screen */
      c->fx = (int16_t)clamp(c->fx, KEEP_VISIBLE - c->fw, screen->width_in_pixels - KEEP_VISIBLE);
      c->fy = (int16_t)clamp(c->fy, KEEP_VISIBLE - c->fh, screen->height_in_pixels - KEEP_VISIBLE);
    }

    if (client_visible(c)) {
      if (m & XCB_CONFIG_WINDOW_STACK_MODE) { /* it may also restack itself */
        uint32_t v[2];
        int i = 0;
        if (m & XCB_CONFIG_WINDOW_SIBLING)
          v[i++] = cr->sibling;
        v[i] = cr->stack_mode;
        client_restack_request(c, m & (XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE), v);
      }
      int16_t x = c->sx, y = c->sy;
      uint16_t w = c->sw, h = c->sh;
      relayout();
      if (x == c->sx && y == c->sy && w == c->sw && h == c->sh)
        send_configure_notify(c); /* nothing changed: the app still needs an answer */
    } else {
      set_own_rect(c); /* applied when its workspace is shown */
      send_configure_notify(c);
    }
  } else {
    /* tiled: the layout decides, so ignore the request */
    send_configure_notify(c);
  }
}
