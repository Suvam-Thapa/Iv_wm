/*
 * props.c - reading ICCCM / EWMH window properties.
 *   _NET_WM_WINDOW_TYPE   what kind of window this is
 *   WM_TRANSIENT_FOR      "I am a dialog of that other window"
 *   WM_NORMAL_HINTS       minimum, maximum and step sizes
 *
 * Every property has a "parse" function that works on an already received reply. A new window
 * gets all requests first and then all replies: one round trip. A property that changes later is
 * requested with props_request() and parsed when its reply arrives: nothing blocks.
 */

#include "props.h"
#include "wm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The first group is left alone by the WM, the second group floats. */
enum {
  T_DOCK,
  T_DESKTOP,
  T_NOTIFICATION,
  T_TOOLTIP,
  T_POPUP_MENU,
  T_DROPDOWN_MENU,
  T_COMBO,
  T_DND,
  T_DIALOG,
  T_UTILITY,
  T_SPLASH,
  T_TOOLBAR,
  T_MENU,
  T_NORMAL,
  T_COUNT
};
#define T_FIRST_FLOATING T_DIALOG

static const char *type_names[T_COUNT] = {
    "_NET_WM_WINDOW_TYPE_DOCK",    "_NET_WM_WINDOW_TYPE_DESKTOP",    "_NET_WM_WINDOW_TYPE_NOTIFICATION",
    "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
    "_NET_WM_WINDOW_TYPE_COMBO",   "_NET_WM_WINDOW_TYPE_DND",        "_NET_WM_WINDOW_TYPE_DIALOG",
    "_NET_WM_WINDOW_TYPE_UTILITY", "_NET_WM_WINDOW_TYPE_SPLASH",     "_NET_WM_WINDOW_TYPE_TOOLBAR",
    "_NET_WM_WINDOW_TYPE_MENU",    "_NET_WM_WINDOW_TYPE_NORMAL",
};

static xcb_atom_t type_atoms[T_COUNT];
static xcb_atom_t atom_window_type;
static xcb_atom_t atom_net_wm_name;
static xcb_atom_t atom_net_wm_state;
static xcb_atom_t atom_fullscreen;
static xcb_atom_t atom_wm_protocols, atom_wm_delete, atom_wm_take_focus;
static xcb_atom_t atom_client_list, atom_active_window, atom_num_desktops, atom_current_desktop;
static xcb_window_t wm_window;
static xcb_atom_t atom_wm_state, atom_wm_desktop, atom_close_window;
static int atoms_ready;

/* ---------- atoms ---------- */

static xcb_intern_atom_cookie_t intern_send(const char *name) {
  return xcb_intern_atom(conn, 0, strlen(name), name);
}

static xcb_atom_t intern_read(xcb_intern_atom_cookie_t ck) {
  xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(conn, ck, NULL);
  xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
  free(r);
  return a;
}

/* One atom, one round trip. Fine for the few atoms we only need once. */
static xcb_atom_t intern_blocking(const char *name) { return intern_read(intern_send(name)); }

static void ensure_atoms(void) {
  if (atoms_ready)
    return;

  /* send all the requests first, then read the replies: one round trip instead of many */
  xcb_intern_atom_cookie_t ck_type = intern_send("_NET_WM_WINDOW_TYPE");
  xcb_intern_atom_cookie_t ck_name = intern_send("_NET_WM_NAME");
  xcb_intern_atom_cookie_t ck_state = intern_send("_NET_WM_STATE");
  xcb_intern_atom_cookie_t ck_full = intern_send("_NET_WM_STATE_FULLSCREEN");
  xcb_intern_atom_cookie_t ck_proto = intern_send("WM_PROTOCOLS");
  xcb_intern_atom_cookie_t ck_delete = intern_send("WM_DELETE_WINDOW");
  xcb_intern_atom_cookie_t ck_take = intern_send("WM_TAKE_FOCUS");
  xcb_intern_atom_cookie_t ck_list = intern_send("_NET_CLIENT_LIST");
  xcb_intern_atom_cookie_t ck_active = intern_send("_NET_ACTIVE_WINDOW");
  xcb_intern_atom_cookie_t ck_ndesk = intern_send("_NET_NUMBER_OF_DESKTOPS");
  xcb_intern_atom_cookie_t ck_cdesk = intern_send("_NET_CURRENT_DESKTOP");
  xcb_intern_atom_cookie_t ck_wms = intern_send("WM_STATE");
  xcb_intern_atom_cookie_t ck_wmd = intern_send("_NET_WM_DESKTOP");
  xcb_intern_atom_cookie_t ck_close = intern_send("_NET_CLOSE_WINDOW");
  xcb_intern_atom_cookie_t cookies[T_COUNT];
  for (int i = 0; i < T_COUNT; i++)
    cookies[i] = intern_send(type_names[i]);

  atom_window_type = intern_read(ck_type);
  atom_net_wm_name = intern_read(ck_name);
  atom_net_wm_state = intern_read(ck_state);
  atom_fullscreen = intern_read(ck_full);
  atom_wm_protocols = intern_read(ck_proto);
  atom_wm_delete = intern_read(ck_delete);
  atom_wm_take_focus = intern_read(ck_take);
  atom_client_list = intern_read(ck_list);
  atom_active_window = intern_read(ck_active);
  atom_num_desktops = intern_read(ck_ndesk);
  atom_current_desktop = intern_read(ck_cdesk);
  for (int i = 0; i < T_COUNT; i++)
    type_atoms[i] = intern_read(cookies[i]);
  atom_wm_state = intern_read(ck_wms);
  atom_wm_desktop = intern_read(ck_wmd);
  atom_close_window = intern_read(ck_close);
  atoms_ready = 1;
}

/* ---------- property helpers ---------- */

static xcb_get_property_cookie_t send_prop(xcb_window_t win, xcb_atom_t prop, xcb_atom_t type,
                                           uint32_t words) {
  return xcb_get_property(conn, 0, win, prop, type, 0, words);
}

/* Does an atom-list property (format 32, type ATOM) contain this atom? */
static int has_atom(const xcb_get_property_reply_t *r, xcb_atom_t atom) {
  if (!r || atom == XCB_ATOM_NONE || r->format != 32 || r->type != XCB_ATOM_ATOM)
    return 0;
  const xcb_atom_t *atoms = xcb_get_property_value(r);
  int n = xcb_get_property_value_length(r) / (int)sizeof(xcb_atom_t);
  for (int i = 0; i < n; i++)
    if (atoms[i] == atom)
      return 1;
  return 0;
}

/* WM_HINTS: bit 0 of the flags says that the "input" field (the next number) is valid. */
#define HINT_INPUT (1u << 0)

int props_parse_accepts_input(const xcb_get_property_reply_t *r) {
  if (!r || r->format != 32 || xcb_get_property_value_length(r) < 2 * (int)sizeof(uint32_t))
    return 1; /* no hints: assume the app wants the focus */
  const uint32_t *v = xcb_get_property_value(r);
  if (!(v[0] & HINT_INPUT))
    return 1;
  return v[1] != 0;
}

/* ---------- window type and transient ---------- */

/* The first type in the list that we know wins. *type_floating: 1, 0, or -1 when none is known. */
static WindowKind parse_kind(const xcb_get_property_reply_t *r, int has_transient, int *type_floating) {
  *type_floating = -1;
  if (r && r->format == 32 && r->type == XCB_ATOM_ATOM) {
    const xcb_atom_t *atoms = xcb_get_property_value(r);
    int n = xcb_get_property_value_length(r) / (int)sizeof(xcb_atom_t);
    for (int i = 0; i < n; i++)
      for (int t = 0; t < T_COUNT; t++)
        if (atoms[i] == type_atoms[t] && atoms[i] != XCB_ATOM_NONE) {
          if (t == T_DESKTOP)
            return KIND_DESKTOP;
          if (t < T_FIRST_FLOATING)
            return KIND_UNMANAGED;
          *type_floating = t != T_NORMAL;
          return *type_floating ? KIND_FLOATING : KIND_NORMAL;
        }
  }
  return has_transient ? KIND_FLOATING : KIND_NORMAL;
}

xcb_window_t props_parse_transient(const xcb_get_property_reply_t *r) {
  if (r && r->format == 32 && xcb_get_property_value_length(r) >= (int)sizeof(xcb_window_t))
    return *(const xcb_window_t *)xcb_get_property_value(r);
  return XCB_NONE;
}

/* ---------- WM_NORMAL_HINTS ---------- */

/* bits of the "flags" field */
#define P_MIN_SIZE (1u << 4)
#define P_MAX_SIZE (1u << 5)
#define P_RESIZE_INC (1u << 6)
#define P_BASE_SIZE (1u << 8)

#define SIZE_LIMIT 32767 /* largest size that fits X coordinates */

/* A size from a client: negative means nonsense (not set), huge is capped. */
static int sane(uint32_t v) { return (int32_t)v < 0 ? 0 : v > SIZE_LIMIT ? SIZE_LIMIT : (int)v; }

void props_parse_size_hints(const xcb_get_property_reply_t *r, SizeHints *out) {
  memset(out, 0, sizeof(*out));
  if (!r)
    return;

  /* the property is a list of 32-bit numbers: flags, x, y, w, h, min_w, min_h, max_w, max_h,
   * inc_w, inc_h, aspect (4 numbers), base_w, base_h, gravity */
  const uint32_t *v = xcb_get_property_value(r);
  int n = xcb_get_property_value_length(r) / (int)sizeof(uint32_t);

  if (r->format == 32 && n >= 9) {
    uint32_t flags = v[0];
    if (flags & P_MIN_SIZE) {
      out->min_w = sane(v[5]);
      out->min_h = sane(v[6]);
    }
    if (flags & P_MAX_SIZE) {
      out->max_w = sane(v[7]);
      out->max_h = sane(v[8]);
    }
    if ((flags & P_RESIZE_INC) && n >= 11) {
      out->inc_w = sane(v[9]);
      out->inc_h = sane(v[10]);
    }
    if ((flags & P_BASE_SIZE) && n >= 17) {
      out->base_w = sane(v[15]);
      out->base_h = sane(v[16]);
    }

    /* ICCCM: a missing base size is the minimum size, and the other way round */
    if (!(flags & P_BASE_SIZE) && (flags & P_MIN_SIZE)) {
      out->base_w = out->min_w;
      out->base_h = out->min_h;
    }
    if (!(flags & P_MIN_SIZE) && (flags & P_BASE_SIZE)) {
      out->min_w = out->base_w;
      out->min_h = out->base_h;
    }

    /* contradicting limits: the minimum wins */
    if (out->max_w && out->max_w < out->min_w)
      out->max_w = out->min_w;
    if (out->max_h && out->max_h < out->min_h)
      out->max_h = out->min_h;

    out->fixed = out->max_w > 0 && out->max_h > 0 && out->max_w == out->min_w && out->max_h == out->min_h;
  }
}

void size_hints_clamp(const SizeHints *s, int *w, int *h) {
  if (*w < s->min_w)
    *w = s->min_w;
  if (*h < s->min_h)
    *h = s->min_h;
  if (s->max_w > 0 && *w > s->max_w)
    *w = s->max_w;
  if (s->max_h > 0 && *h > s->max_h)
    *h = s->max_h;
  if (*w < 1)
    *w = 1;
  if (*h < 1)
    *h = 1;
}

/* One dimension: first into [min, max], then down to a resize step (base + i * inc) without
 * leaving that range. If no step fits in the range, the limits win. */
static int snap(int v, int base, int inc, int min, int max) {
  int lo = min > 0 ? min : 1, hi = max > 0 ? max : SIZE_LIMIT;
  if (v > hi)
    v = hi;
  if (v < lo)
    v = lo;
  if (inc <= 1)
    return v;
  int out = v > base ? base + (v - base) / inc * inc : base;
  if (out < lo)
    out = base + (lo - base + inc - 1) / inc * inc;
  return out >= lo && out <= hi ? out : v;
}

void size_hints_apply(const SizeHints *s, int *w, int *h) {
  *w = snap(*w, s->base_w, s->inc_w, s->min_w, s->max_w);
  *h = snap(*h, s->base_h, s->inc_h, s->min_h, s->max_h);
}

/* ---------- title and class ---------- */

/* Length of the valid UTF-8 character at s (n bytes are available): 1..4, 0 if it is invalid,
 * -1 if it is cut off by the end of the data. */
static int utf8_len(const unsigned char *s, int n) {
  unsigned char c = s[0];
  if (c < 0x80)
    return 1;
  int len = c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
  if (!len)
    return 0;
  for (int i = 1; i < len; i++) {
    if (i >= n)
      return -1;
    if ((s[i] & 0xC0) != 0x80)
      return 0;
  }
  /* overlong forms, UTF-16 surrogates and values above U+10FFFF */
  if ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] > 0x9F) || (c == 0xF0 && s[1] < 0x90) ||
      (c == 0xF4 && s[1] > 0x8F))
    return 0;
  return len;
}

/* Copy a text property into out as valid UTF-8. Returns the number of bytes copied. Text that is
 * too long is cut between two characters; bytes that are not UTF-8 become '?'. */
static int parse_text(const xcb_get_property_reply_t *r, char *out, size_t cap) {
  out[0] = '\0';
  if (!r || r->format != 8)
    return 0;

  const unsigned char *src = xcb_get_property_value(r);
  int len = xcb_get_property_value_length(r);
  int latin1 = r->type == XCB_ATOM_STRING;
  size_t n = 0;
  for (int i = 0; i < len;) {
    unsigned char ch = src[i];
    if (latin1 && ch >= 0x80) { /* two bytes in UTF-8 */
      if (n + 2 >= cap)
        break;
      out[n++] = (char)(0xC0 | (ch >> 6));
      out[n++] = (char)(0x80 | (ch & 0x3F));
      i++;
      continue;
    }
    int step = latin1 ? 1 : utf8_len(src + i, len - i);
    if (step < 0)
      break;
    if (n + (size_t)(step ? step : 1) >= cap)
      break;
    if (step) {
      memcpy(out + n, src + i, (size_t)step);
      n += (size_t)step;
    } else {
      out[n++] = '?';
      step = 1;
    }
    i += step;
  }
  out[n] = '\0';
  return (int)n;
}

/* Titles are drawn with Xft, which understands UTF-8: only control characters become '?'. */
static void sanitize(char *s) {
  for (; *s; s++)
    if ((unsigned char)*s < 0x20 || (unsigned char)*s == 0x7f)
      *s = '?';
}

static void parse_title(const xcb_get_property_reply_t *net, const xcb_get_property_reply_t *old, char *out,
                        size_t cap) {
  parse_text(net, out, cap);
  if (!out[0])
    parse_text(old, out, cap);
  sanitize(out);
}

void props_parse_class(const xcb_get_property_reply_t *r, char *out, size_t cap) {
  /* WM_CLASS holds "instance\0Class\0": we want the second string */
  char raw[192] = {0};
  int len = parse_text(r, raw, sizeof(raw));
  const char *cls = "";
  if (len > 0) {
    const char *z = memchr(raw, '\0', (size_t)len);
    cls = (z && z + 1 < raw + len) ? z + 1 : raw;
  }
  size_t n = strlen(cls);
  if (n > cap - 1) {
    n = cap - 1;
    while (n > 0 && ((unsigned char)cls[n] & 0xC0) == 0x80)
      n--;
  }
  memcpy(out, cls, n);
  out[n] = '\0';
  sanitize(out);
}

TitleCookie props_request_title(xcb_window_t win) {
  ensure_atoms();
  TitleCookie ck;
  ck.net = send_prop(win, atom_net_wm_name, XCB_GET_PROPERTY_TYPE_ANY, 64);
  ck.old = send_prop(win, XCB_ATOM_WM_NAME, XCB_GET_PROPERTY_TYPE_ANY, 64);
  return ck;
}

void props_reply_title(TitleCookie ck, char *out, size_t cap) {
  xcb_get_property_reply_t *net = xcb_get_property_reply(conn, ck.net, NULL);
  xcb_get_property_reply_t *old = xcb_get_property_reply(conn, ck.old, NULL);
  parse_title(net, old, out, cap);
  free(net);
  free(old);
}

int props_is_title_property(xcb_atom_t atom) {
  ensure_atoms();
  return atom == XCB_ATOM_WM_NAME || (atom_net_wm_name != XCB_ATOM_NONE && atom == atom_net_wm_name);
}

/* ---------- everything about a new window, in one round trip ---------- */

WindowRequest props_request_window(xcb_window_t win) {
  ensure_atoms();
  WindowRequest q;
  q.type = send_prop(win, atom_window_type, XCB_ATOM_ATOM, 16);
  q.trans = send_prop(win, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 1);
  q.hints = send_prop(win, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 18);
  q.title = props_request_title(win);
  q.cls = send_prop(win, XCB_ATOM_WM_CLASS, XCB_GET_PROPERTY_TYPE_ANY, 64);
  q.state = send_prop(win, atom_net_wm_state, XCB_ATOM_ATOM, 16);
  q.wmh = send_prop(win, XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, 9);
  q.proto = send_prop(win, atom_wm_protocols, XCB_ATOM_ATOM, 32);
  q.desktop = send_prop(win, atom_wm_desktop, XCB_ATOM_CARDINAL, 1);
  q.geom = xcb_get_geometry(conn, win);
  return q;
}

/* The first 32-bit number of a reply, or fallback. */
static uint32_t first_word(const xcb_get_property_reply_t *r, uint32_t fallback) {
  if (r && r->format == 32 && xcb_get_property_value_length(r) >= 4)
    return *(const uint32_t *)xcb_get_property_value(r);
  return fallback;
}

int props_reply_window(const WindowRequest *q, WindowInfo *out) {
  memset(out, 0, sizeof(*out));
  xcb_get_property_reply_t *r_type = xcb_get_property_reply(conn, q->type, NULL);
  xcb_get_property_reply_t *r_trans = xcb_get_property_reply(conn, q->trans, NULL);
  xcb_get_property_reply_t *r_hints = xcb_get_property_reply(conn, q->hints, NULL);
  props_reply_title(q->title, out->title, sizeof(out->title));
  xcb_get_property_reply_t *r_class = xcb_get_property_reply(conn, q->cls, NULL);
  xcb_get_property_reply_t *r_state = xcb_get_property_reply(conn, q->state, NULL);
  xcb_get_property_reply_t *r_wmh = xcb_get_property_reply(conn, q->wmh, NULL);
  xcb_get_property_reply_t *r_proto = xcb_get_property_reply(conn, q->proto, NULL);
  xcb_get_property_reply_t *r_desk = xcb_get_property_reply(conn, q->desktop, NULL);
  xcb_get_geometry_reply_t *r_geom = xcb_get_geometry_reply(conn, q->geom, NULL);

  int alive = r_geom != NULL;
  out->transient_for = props_parse_transient(r_trans);
  out->kind = parse_kind(r_type, out->transient_for != XCB_NONE, &out->type_floating);
  props_parse_size_hints(r_hints, &out->hints);
  props_parse_class(r_class, out->cls, sizeof(out->cls));
  out->fullscreen = has_atom(r_state, atom_fullscreen);
  out->accepts_input = props_parse_accepts_input(r_wmh);
  out->take_focus = has_atom(r_proto, atom_wm_take_focus);
  out->supports_delete = has_atom(r_proto, atom_wm_delete);
  uint32_t d = first_word(r_desk, UINT32_MAX);
  out->desktop = d < 32 ? (int)d : -1;
  if (r_geom) {
    out->width = r_geom->width;
    out->height = r_geom->height;
  }

  free(r_type);
  free(r_trans);
  free(r_hints);
  free(r_class);
  free(r_state);
  free(r_wmh);
  free(r_proto);
  free(r_desk);
  free(r_geom);
  return alive;
}

/* ---------- per-window state we publish ---------- */

void props_set_wm_state(xcb_window_t win, uint32_t state) {
  ensure_atoms();
  uint32_t v[2] = {state, XCB_NONE};
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win, atom_wm_state, atom_wm_state, 32, 2, v);
}

void props_set_desktop(xcb_window_t win, int tag) {
  ensure_atoms();
  uint32_t v = (uint32_t)tag;
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win, atom_wm_desktop, XCB_ATOM_CARDINAL, 32, 1, &v);
}

void props_delete_wm_properties(xcb_window_t win) {
  ensure_atoms();
  xcb_delete_property(conn, win, atom_wm_desktop);
  xcb_delete_property(conn, win, atom_net_wm_state);
}

void props_request_timestamp(void) { /* appending nothing still produces a PropertyNotify */
  xcb_change_property(conn, XCB_PROP_MODE_APPEND, wm_window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 0, NULL);
}

xcb_atom_t props_atom_close_window(void) {
  ensure_atoms();
  return atom_close_window;
}

xcb_atom_t props_atom_wm_desktop(void) {
  ensure_atoms();
  return atom_wm_desktop;
}

/* ---------- one property that changed: send now, parse when the reply is here ---------- */

unsigned props_request(xcb_window_t win, PropKind kind) {
  ensure_atoms();
  switch (kind) {
  case PROP_TRANSIENT:
    return send_prop(win, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 1).sequence;
  case PROP_CLASS:
    return send_prop(win, XCB_ATOM_WM_CLASS, XCB_GET_PROPERTY_TYPE_ANY, 64).sequence;
  case PROP_WM_HINTS:
    return send_prop(win, XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, 9).sequence;
  case PROP_PROTOCOLS:
    return send_prop(win, atom_wm_protocols, XCB_ATOM_ATOM, 32).sequence;
  default:
    return send_prop(win, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 18).sequence;
  }
}

void props_parse_protocols(const xcb_get_property_reply_t *r, int *take_focus, int *supports_delete) {
  *take_focus = has_atom(r, atom_wm_take_focus);
  *supports_delete = has_atom(r, atom_wm_delete);
}

int props_supports_delete(xcb_window_t win) {
  ensure_atoms();
  xcb_get_property_reply_t *r =
      xcb_get_property_reply(conn, send_prop(win, atom_wm_protocols, XCB_ATOM_ATOM, 32), NULL);
  int found = has_atom(r, atom_wm_delete);
  free(r);
  return found;
}

/* ---------- EWMH: fullscreen and the "this WM supports..." announcement ---------- */

xcb_atom_t props_atom_net_wm_state(void) {
  ensure_atoms();
  return atom_net_wm_state;
}

xcb_atom_t props_atom_wm_protocols(void) {
  ensure_atoms();
  return atom_wm_protocols;
}

xcb_atom_t props_atom_wm_delete(void) {
  ensure_atoms();
  return atom_wm_delete;
}

xcb_atom_t props_atom_wm_take_focus(void) {
  ensure_atoms();
  return atom_wm_take_focus;
}

xcb_atom_t props_atom_active_window(void) {
  ensure_atoms();
  return atom_active_window;
}

xcb_atom_t props_atom_current_desktop(void) {
  ensure_atoms();
  return atom_current_desktop;
}

void props_publish_client_list(const xcb_window_t *wins, int n) {
  ensure_atoms();
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, atom_client_list, XCB_ATOM_WINDOW, 32, n,
                      wins);
}

void props_append_client_list(xcb_window_t win) {
  ensure_atoms();
  xcb_change_property(conn, XCB_PROP_MODE_APPEND, screen->root, atom_client_list, XCB_ATOM_WINDOW, 32, 1,
                      &win);
}

void props_publish_active(xcb_window_t win) {
  static xcb_window_t last = (xcb_window_t)-1;
  if (win == last)
    return; /* every change wakes bars and tools that watch the root window */
  last = win;
  ensure_atoms();
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, atom_active_window, XCB_ATOM_WINDOW, 32, 1,
                      &win);
}

void props_publish_desktop(int tag) {
  ensure_atoms();
  uint32_t v = (uint32_t)tag;
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, atom_current_desktop, XCB_ATOM_CARDINAL, 32,
                      1, &v);
}

xcb_atom_t props_atom_fullscreen(void) {
  ensure_atoms();
  return atom_fullscreen;
}

/* After a window is mapped, _NET_WM_STATE belongs to the WM, and it lists what the WM really does.
 * Fullscreen is the only state we support, so there is nothing to read back first. */
void props_set_fullscreen_state(xcb_window_t win, int on) {
  ensure_atoms();
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, win, atom_net_wm_state, XCB_ATOM_ATOM, 32, on ? 1 : 0,
                      &atom_fullscreen);
}

void props_setup_ewmh(void) {
  ensure_atoms();
  xcb_atom_t a_check = intern_blocking("_NET_SUPPORTING_WM_CHECK");
  xcb_atom_t a_supported = intern_blocking("_NET_SUPPORTED");
  xcb_atom_t a_utf8 = intern_blocking("UTF8_STRING");

  /* A tiny invisible window whose only job is to carry the WM's name. Apps find it through
   * _NET_SUPPORTING_WM_CHECK on the root window and use it to detect that a WM is running. */
  xcb_window_t check = xcb_generate_id(conn);
  wm_window = check;
  xcb_create_window(conn, XCB_COPY_FROM_PARENT, check, screen->root, 0, 0, 1, 1, 0,
                    XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK,
                    (uint32_t[]){XCB_EVENT_MASK_PROPERTY_CHANGE});
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, a_check, XCB_ATOM_WINDOW, 32, 1, &check);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, check, a_check, XCB_ATOM_WINDOW, 32, 1, &check);

  /* Some programs (feh --borderless, for example) ask for the atom _MOTIF_WM_HINTS "only if it
   * already exists". When it does not, they assume the WM cannot hide window borders and create a
   * window that bypasses the WM completely. Interning it makes it exist. We have no borders anyway,
   * so we do not need to read the hints. */
  intern_blocking("_MOTIF_WM_HINTS");

  const char *name = "Iv_wm";
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, check, atom_net_wm_name, a_utf8, 8, strlen(name), name);

  /* only the things we really handle */
  xcb_atom_t supported[] = {
      a_supported,      a_check,          atom_net_wm_name,   atom_net_wm_state, atom_fullscreen,
      atom_window_type, atom_client_list, atom_active_window, atom_num_desktops, atom_current_desktop,
      atom_wm_desktop,  atom_close_window};
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, a_supported, XCB_ATOM_ATOM, 32,
                      sizeof(supported) / sizeof(supported[0]), supported);

  /* the workspaces, as EWMH "desktops" */
  uint32_t ndesk = NTAGS;
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screen->root, atom_num_desktops, XCB_ATOM_CARDINAL, 32, 1,
                      &ndesk);
  props_publish_desktop(0);
  props_publish_active(XCB_NONE);
  props_publish_client_list(NULL, 0);
}

xcb_window_t props_wm_window(void) { return wm_window; }
