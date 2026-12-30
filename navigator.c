/*
 * navigator.c - a temporary window list. Text is drawn with Xft (any fontconfig font, set in
 * config.h); it shares the one X connection with XCB (see wm.c).
 *
 *   f  Firefox        [1]
 *   d  Emacs          [1]
 *   g  Terminal       [2]
 *
 * Keys while it is open:
 *   f d g h ...   jump to that window (hint letters from NAV_HINTS; j and k are not hints)
 *   j / k         move the selection (also Down/Up, Ctrl+n / Ctrl+p)
 *   Enter         select the highlighted window
 *   /             search by title or class; Backspace edits, Enter selects
 *   Esc or Ctrl+g close without doing anything
 */

#include "navigator.h"
#include "client.h"
#include "keys.h"
#include "pointer.h"
#include "wm.h"

#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ROWS ((int)sizeof(NAV_HINTS) - 1) /* one row per hint letter; the list scrolls after that */
#define PAD 10
#define MIN_COLS 40 /* width limits, counted in widths of the character "0" */
#define MAX_COLS 90

static const char HINTS[] = NAV_HINTS;

typedef struct {
  xcb_window_t win; /* we store the id, not a Client*, so a closed window cannot dangle */
  int tag;
  int title_px;
} Entry;

/* one block holds entries[cap] followed by shown[cap], so they can only grow together */
static Entry *entries;
static int entries_cap;
static int n_entries;

static int *shown; /* indexes into entries[] that match the search */
static int n_shown;
static int sel, top;

static char query[64];
static int qlen;
static int searching;

static xcb_window_t nav_win = XCB_NONE;
static int sync_due; /* closed since the last XSync */

/* text drawing */
static XftFont *xfont;
static XftDraw *xdraw;   /* draws into the off-screen pixmap, not into the window */
static Pixmap pix;       /* the whole picture is built here, then copied to the window at once */
static GC gc;            /* used for that copy */
static int pix_w, pix_h; /* size of the pixmap */
static XftColor c_bg, c_fg, c_selbg, c_selfg, c_border;
static int have_font;
static XftColor *const colors[] = {&c_bg, &c_fg, &c_selbg, &c_selfg, &c_border};
static int n_colors; /* how many of them are allocated */
static int ascent, descent, cell_w, line_h;
static int visible_rows, win_w_px, win_h_px;

/* ---------- font and colors ---------- */

static int alloc_color(const char *name, const char *fallback, XftColor *out) {
  int scr = DefaultScreen(dpy);
  Visual *vis = DefaultVisual(dpy, scr);
  Colormap cm = DefaultColormap(dpy, scr);
  return XftColorAllocName(dpy, vis, cm, name, out) || XftColorAllocName(dpy, vis, cm, fallback, out);
}

static int text_width(const char *s, int len) {
  XGlyphInfo ext;
  XftTextExtentsUtf8(dpy, xfont, (const FcChar8 *)s, len, &ext);
  return ext.xOff;
}

/* Fontconfig always returns SOME font, so a NULL check never reaches the fallbacks. */
static int family_matches(const XftFont *f, const char *name) {
  FcPattern *want = FcNameParse((const FcChar8 *)name);
  FcChar8 *w, *got;
  int ok = 0;
  if (want && FcPatternGetString(want, FC_FAMILY, 0, &w) == FcResultMatch)
    for (int i = 0; !ok && FcPatternGetString(f->pattern, FC_FAMILY, i, &got) == FcResultMatch; i++)
      ok = !FcStrCmpIgnoreCase(w, got);
  if (want)
    FcPatternDestroy(want);
  return ok;
}

void navigator_init(void) {
  int scr = DefaultScreen(dpy);
  static const char *names[] = NAV_FONTS;
  const size_t n_names = sizeof(names) / sizeof(names[0]);
  for (size_t i = 0; i < n_names && !xfont; i++) {
    xfont = XftFontOpenName(dpy, scr, names[i]);
    if (xfont && i + 1 < n_names && !family_matches(xfont, names[i])) {
      XftFontClose(dpy, xfont);
      xfont = NULL;
    }
  }
  if (!xfont) {
    fprintf(stderr, "navigator: none of the fonts in NAV_FONTS could be opened\n"
                    "          (try: fc-list | grep -i <name>)\n");
    return;
  }

  static const char *wanted[] = {NAV_BG, NAV_FG, NAV_SEL_BG, NAV_SEL_FG, NAV_BORDER};
  static const char *fallback[] = {"black", "white", "blue", "white", "blue"};
  for (; n_colors < 5; n_colors++)
    if (!alloc_color(wanted[n_colors], fallback[n_colors], colors[n_colors])) {
      fprintf(stderr, "navigator: cannot allocate its colors\n");
      return; /* navigator_cleanup() frees what was allocated */
    }

  ascent = xfont->ascent;
  descent = xfont->descent;
  line_h = ascent + descent + 6;
  cell_w = text_width("0", 1);
  if (cell_w < 1)
    cell_w = 8;
  have_font = 1;
}

/* ---------- building the list ---------- */

/* What a row shows. */
static const char *label_of(const Client *c) {
  return c->title[0] ? c->title : c->cls[0] ? c->cls : "(untitled)";
}

/* Titles and classes are kept up to date by the WM (client_property_changed),
 * so building the list needs no questions to the X server. */
static void load_entries(void) {
  n_entries = 0;
  clients_sync_titles(); /* all changed titles in one round trip */

  int n = 0;
  for (int t = 0; t < NTAGS; t++)
    for (Client *c = client_first(t); c; c = c->next)
      n++;
  if (n > entries_cap) {
    Entry *e = realloc(entries, (size_t)n * (sizeof(*entries) + sizeof(*shown)));
    if (e) {
      entries = e;
      shown = (int *)(e + n);
      entries_cap = n;
    }
  }

  /* grouped by workspace, in list order inside each workspace */
  for (int t = 0; t < NTAGS; t++) {
    for (Client *c = client_first(t); c && n_entries < entries_cap; c = c->next) {
      if (c->scratch)
        continue; /* scratchpads are never listed */
      Entry *e = &entries[n_entries++];
      e->win = c->win;
      e->tag = c->tag;
      if (!c->title_px) /* measured once per title, not on every refresh */
        c->title_px = text_width(label_of(c), (int)strlen(label_of(c)));
      e->title_px = c->title_px;
    }
  }
}

/* ---------- search ---------- */

static int contains_ci(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  if (nl == 0)
    return 1;
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
      i++;
    if (i == nl)
      return 1;
  }
  return 0;
}

static void filter(void) {
  n_shown = 0;
  for (int i = 0; i < n_entries; i++) {
    const Client *c = client_find(entries[i].win);
    if (c && (contains_ci(label_of(c), query) || contains_ci(c->cls, query)))
      shown[n_shown++] = i;
  }

  sel = 0;
  top = 0;
}

static void keep_selection_visible(void) {
  if (sel < top)
    top = sel;
  if (sel >= top + visible_rows)
    top = sel - visible_rows + 1;
}

/* ---------- drawing ---------- */

#define IS_CONT(ch) (((unsigned char)(ch) & 0xC0) == 0x80) /* middle of a UTF-8 character */

/* Copy s into out, cut short so that it is at most max_px wide. The cut falls between two
 * characters, and it is found by binary search: about 7 measurements instead of one per byte. */
static void fit(const char *s, int max_px, char *out, size_t cap) {
  snprintf(out, cap, "%s", s);
  int len = (int)strlen(out);
  if (text_width(out, len) <= max_px)
    return;

  int lo = 0, hi = len; /* lo always fits, hi never does; both are character boundaries */
  while (hi - lo > 1) {
    int mid = (lo + hi) / 2;
    while (mid > lo && IS_CONT(out[mid])) /* move to the start of that character */
      mid--;
    if (mid == lo) { /* no boundary on the left side: try the right side */
      mid = (lo + hi) / 2;
      while (mid < hi && IS_CONT(out[mid]))
        mid++;
      if (mid == hi)
        break; /* nothing between lo and hi: done */
    }
    if (text_width(out, mid) <= max_px)
      lo = mid;
    else
      hi = mid;
  }
  out[lo] = '\0';
}

/* One row: [hint]  title ........ [tag]  The tag number is aligned on the right. */
static void draw_row(int row, char hint, const char *text, const char *tagtxt, int selected) {
  int y_top = PAD + row * line_h;
  int baseline = y_top + (line_h - (ascent + descent)) / 2 + ascent;
  const XftColor *fg = selected ? &c_selfg : &c_fg;

  XftDrawRect(xdraw, selected ? &c_selbg : &c_bg, 0, y_top, (unsigned)win_w_px, (unsigned)line_h);

  if (hint != ' ') {
    char h[2] = {hint, '\0'};
    XftDrawStringUtf8(xdraw, fg, xfont, PAD, baseline, (const FcChar8 *)h, 1);
  }

  int right = win_w_px - PAD;
  int tag_w = 0;
  if (tagtxt[0]) {
    tag_w = text_width(tagtxt, (int)strlen(tagtxt));
    XftDrawStringUtf8(xdraw, fg, xfont, right - tag_w, baseline, (const FcChar8 *)tagtxt,
                      (int)strlen(tagtxt));
  }

  int title_x = PAD + 3 * cell_w;
  char buf[128];
  fit(text, right - tag_w - cell_w - title_x, buf, sizeof(buf));
  XftDrawStringUtf8(xdraw, fg, xfont, title_x, baseline, (const FcChar8 *)buf, (int)strlen(buf));
}

/* The off-screen picture must have the size of the window: (re)create it when that changed. */
static void ensure_buffer(void) {
  if (pix && pix_w == win_w_px && pix_h == win_h_px)
    return;

  int scr = DefaultScreen(dpy);
  if (xdraw) {
    XftDrawDestroy(xdraw);
    xdraw = NULL;
  }
  if (pix)
    XFreePixmap(dpy, pix);
  pix = XCreatePixmap(dpy, nav_win, (unsigned)win_w_px, (unsigned)win_h_px, (unsigned)DefaultDepth(dpy, scr));
  xdraw = XftDrawCreate(dpy, pix, DefaultVisual(dpy, scr), DefaultColormap(dpy, scr));
  if (!gc) {
    gc = XCreateGC(dpy, nav_win, 0, NULL);
    XSetGraphicsExposures(dpy, gc, False); /* no NoExpose event for every copy: nobody reads them */
  }
  pix_w = win_w_px;
  pix_h = win_h_px;
}

static void free_buffer(void) {
  if (xdraw) {
    XftDrawDestroy(xdraw);
    xdraw = NULL;
  }
  if (pix) {
    XFreePixmap(dpy, pix);
    pix = 0;
  }
  if (gc) {
    XFreeGC(dpy, gc);
    gc = NULL;
  }
  pix_w = pix_h = 0;
}

static void draw_entry(int idx) {
  int r = idx - top;
  const Entry *e = &entries[shown[idx]];
  char hint = (!searching && r < (int)strlen(HINTS)) ? HINTS[r] : ' ';
  char tagtxt[16];
  snprintf(tagtxt, sizeof(tagtxt), "[%d]", e->tag + 1);
  const Client *c = client_find(e->win); /* NULL: closed, the list is about to be rebuilt */
  draw_row(1 + r, hint, c ? label_of(c) : "", tagtxt, idx == sel);
}

static void present(void) { /* the finished picture goes to the screen in one copy */
  static unsigned frames;
  XCopyArea(dpy, pix, nav_win, gc, 0, 0, (unsigned)win_w_px, (unsigned)win_h_px, 0, 0);
  if (!(++frames & 63)) /* lets Xlib drop its request records while the list stays open */
    XSync(dpy, False);
}

static void draw(void) {
  if (nav_win == XCB_NONE)
    return;
  ensure_buffer();
  if (!xdraw)
    return;

  XftDrawRect(xdraw, &c_bg, 0, 0, (unsigned)win_w_px, (unsigned)win_h_px);

  char line[96];
  if (searching)
    snprintf(line, sizeof(line), "/ %s_", query);
  else
    snprintf(line, sizeof(line), "Windows   (/ search, j/k move)");
  draw_row(0, ' ', line, "", 0);

  if (n_shown == 0) {
    draw_row(1, ' ', "no matching windows", "", 0);
  } else {
    for (int r = 0; r < visible_rows && top + r < n_shown; r++)
      draw_entry(top + r);
  }
  present();
}

/* ---------- opening and closing ---------- */

/* Work out the size and position of the navigator from the current list. */
static void compute_layout(int *x, int *y, int *h) {
  int longest = 0;
  for (int i = 0; i < n_entries; i++) {
    int w = entries[i].title_px;
    if (w > longest)
      longest = w;
  }

  int content = 3 * cell_w + longest + cell_w + text_width("[9]", 3);
  if (content < MIN_COLS * cell_w)
    content = MIN_COLS * cell_w;
  if (content > MAX_COLS * cell_w)
    content = MAX_COLS * cell_w;

  win_w_px = content + 2 * PAD;
  if (win_w_px > (int)screen->width_in_pixels - 20)
    win_w_px = (int)screen->width_in_pixels - 20;
  if (win_w_px < 100)
    win_w_px = 100;

  visible_rows = n_entries < MAX_ROWS ? n_entries : MAX_ROWS;
  int fit_rows = ((int)screen->height_in_pixels - 2 * PAD - 4) / line_h - 1;
  if (visible_rows > fit_rows)
    visible_rows = fit_rows;
  if (visible_rows < 1)
    visible_rows = 1;

  win_h_px = *h = (1 + visible_rows) * line_h + 2 * PAD;
  *x = ((int)screen->width_in_pixels - win_w_px) / 2;
  *y = ((int)screen->height_in_pixels - *h) / 3;
}

int navigator_is_open(void) { return nav_win != XCB_NONE; }

xcb_window_t navigator_window(void) { return nav_win; }

int navigator_open(void) {
  if (nav_win != XCB_NONE)
    return 1;
  if (!have_font)
    navigator_init(); /* first use: fontconfig + Xft cost megabytes, pay only if used */
  if (!have_font) {
    fprintf(stderr, "navigator: unavailable (no usable font or colors)\n");
    return 0;
  }

  load_entries();
  query[0] = '\0';
  qlen = 0;
  searching = 0;
  filter();

  /* start on the window that has focus right now */
  if (focused)
    for (int i = 0; i < n_shown; i++)
      if (entries[shown[i]].win == focused->win)
        sel = i;

  int x, y, h;
  compute_layout(&x, &y, &h);
  keep_selection_visible();

  nav_win = xcb_generate_id(conn);
  /* order must follow the bit order of the value mask */
  uint32_t values[] = {(uint32_t)c_bg.pixel, (uint32_t)c_border.pixel, 1, XCB_EVENT_MASK_EXPOSURE};
  xcb_create_window(conn, XCB_COPY_FROM_PARENT, nav_win, screen->root, (int16_t)x, (int16_t)y,
                    (uint16_t)win_w_px, (uint16_t)h, 2, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                    XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
                    values);
  xcb_map_window(conn, nav_win);
  navigator_raise();

  /* override_redirect does not give us the keyboard: grab it ourselves. When the chord's grab is
   * still on, this request replaces it. */
  keys_grab_keyboard(0);
  /* the first drawing happens when the Expose event arrives */
  return 1;
}

/* A window was opened, closed or moved while the list is open: rebuild it. */
void navigator_refresh(void) {
  if (nav_win == XCB_NONE)
    return;

  /* remember which window is highlighted, so the highlight stays on it */
  xcb_window_t keep = n_shown > 0 ? entries[shown[sel]].win : XCB_NONE;

  int old_top = top;
  load_entries();
  filter(); /* keeps the current search text */
  for (int i = 0; i < n_shown; i++)
    if (entries[shown[i]].win == keep)
      sel = i;

  int x, y, h, old_w = win_w_px, old_h = win_h_px;
  compute_layout(&x, &y, &h);
  int max_top = n_shown > visible_rows ? n_shown - visible_rows : 0;
  top = old_top < max_top ? old_top : max_top; /* a title change must not scroll the list */
  keep_selection_visible();

  uint32_t geometry[] = {(uint32_t)x, (uint32_t)y, (uint32_t)win_w_px, (uint32_t)h};
  xcb_configure_window(conn, nav_win,
                       XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                           XCB_CONFIG_WINDOW_HEIGHT,
                       geometry);
  /* A new size makes the server send Expose, which draws. Only an unchanged size needs a draw
   * here, so there is no need to wait for the server. */
  if (win_w_px == old_w && win_h_px == old_h)
    draw();
}

void navigator_close(void) {
  if (nav_win == XCB_NONE)
    return;
  free_buffer(); /* the keyboard stays grabbed: keys.c releases it once the closing key is up */
  xcb_destroy_window(conn, nav_win);
  nav_win = XCB_NONE;
  sync_due = 1; /* see navigator_idle() */
  /* the window under the navigator becomes visible and the server reports that the pointer
   * "entered" it, although the mouse did not move: this must not change the focus */
  pointer_ignore_enter();
}

/* XCB owns the event queue, so Xlib keeps a record of every drawing request until it reads a
 * reply. This round trip lets it free them. It waits, so it runs only after the window switch has
 * already been sent. */
void navigator_idle(void) {
  if (!sync_due)
    return;
  sync_due = 0;
  XSync(dpy, False);
}

void navigator_raise(void) {
  if (nav_win == XCB_NONE)
    return;
  uint32_t above[] = {XCB_STACK_MODE_ABOVE};
  xcb_configure_window(conn, nav_win, XCB_CONFIG_WINDOW_STACK_MODE, above);
}

void navigator_handle_expose(xcb_window_t win) {
  if (win == nav_win)
    draw();
}

void navigator_cleanup(void) {
  navigator_close();
  int scr = DefaultScreen(dpy);
  while (n_colors > 0)
    XftColorFree(dpy, DefaultVisual(dpy, scr), DefaultColormap(dpy, scr), colors[--n_colors]);
  if (xfont)
    XftFontClose(dpy, xfont);
  xfont = NULL;
  have_font = 0;
  free(entries);
  entries = NULL;
  shown = NULL;
  entries_cap = n_entries = n_shown = 0;
}

/* ---------- keys ---------- */

static void select_current(void) {
  if (n_shown == 0) {
    navigator_close();
    return;
  }

  xcb_window_t w = entries[shown[sel]].win;
  navigator_close();

  Client *c = client_find(w); /* it may have been closed while the list was open */
  if (c)
    client_goto(c);
}

static void move_selection(int delta) {
  if (n_shown == 0)
    return;
  int old_sel = sel, old_top = top;
  sel += delta;
  if (sel < 0)
    sel = n_shown - 1;
  if (sel >= n_shown)
    sel = 0;
  keep_selection_visible();
  if (top != old_top || !xdraw || pix_w != win_w_px || pix_h != win_h_px) {
    draw();
  } else {
    draw_entry(old_sel);
    draw_entry(sel);
    present();
  }
}

void navigator_handle_key(xcb_key_press_event_t *kp) {
  xcb_keysym_t sym = keys_keysym(kp->detail, kp->state);
  int ctrl = (kp->state & XCB_MOD_MASK_CONTROL) != 0;

  if (sym >= XK_Shift_L && sym <= XK_Hyper_R) /* a modifier on its own */
    return;

  if (sym == XK_Escape || (ctrl && sym == XK_g)) {
    navigator_close();
    return;
  }
  if (sym == XK_Return || sym == XK_KP_Enter) {
    select_current();
    return;
  }
  if (sym == XK_Down || (ctrl && sym == XK_n) || (!searching && !ctrl && sym == XK_j)) {
    move_selection(1);
    return;
  }
  if (sym == XK_Up || (ctrl && sym == XK_p) || (!searching && !ctrl && sym == XK_k)) {
    move_selection(-1);
    return;
  }

  if (searching) {
    if (sym == XK_BackSpace) {
      if (qlen > 0)
        query[--qlen] = '\0';
      else
        searching = 0;
      filter();
    } else if (!ctrl && sym >= 0x20 && sym <= 0x7e && qlen < (int)sizeof(query) - 1) {
      query[qlen++] = (char)sym;
      query[qlen] = '\0';
      filter();
    }
    draw();
    return;
  }

  if (ctrl)
    return;

  if (sym == XK_slash) {
    searching = 1;
    draw();
    return;
  }

  /* a hint letter: row r on screen is HINTS[r] */
  for (int r = 0; r < visible_rows && HINTS[r]; r++) {
    if ((xcb_keysym_t)HINTS[r] == sym && top + r < n_shown) {
      sel = top + r;
      select_current();
      return;
    }
  }
}
