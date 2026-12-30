#define _GNU_SOURCE /* POSIX_SPAWN_SETSID, environ */
#include "keys.h"
#include "client.h"
#include "layout.h"
#include "navigator.h"
#include "wm.h"

#include <X11/XKBlib.h> /* XkbSetDetectableAutoRepeat */
#include <X11/keysym.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb_keysyms.h>
#include <xcb/xcbext.h> /* xcb_poll_for_reply */

/* HOLD: a hold key is down. DRAIN: the chord is over, but one of its keys is still down: keep the
 * keyboard until it is up, or its auto-repeat would be typed into the application. */
typedef enum { STATE_NORMAL, STATE_PREFIX, STATE_HOLD, STATE_DRAIN } KeyState;

typedef union {
  int i;
  const char *const *v; /* a command: {"program", "arg", ..., NULL} */
} Arg;
typedef struct Chord {
  xcb_keysym_t sym; /* 0 ends a table */
  uint16_t mods;
  void (*fn)(const Arg *);
  Arg arg;
} Chord;
typedef struct {
  xcb_keysym_t sym;
  uint16_t mods;
  const Chord *chords; /* the table this prefix opens */
} Prefix;
typedef struct {
  const Chord *chords; /* the prefix table it belongs to */
  xcb_keysym_t sym;    /* the key to hold */
  const Chord *keys;   /* what works while it is down */
} Hold;

static xcb_key_symbols_t *syms;
static KeyState state = STATE_NORMAL;
static const Chord *active;       /* chord table of the prefix that was pressed */
static xcb_keycode_t prefix_code; /* its key: auto-repeat of it must not cancel the chord */
static int want_navigator;        /* set by do_navigator, acted on after the chord */
static unsigned grab_seq;         /* keyboard grab whose reply is still on its way, 0 = none */
static int xkb_event = -1;        /* event code of the XKB extension */
static int64_t deadline;          /* STATE_PREFIX: when to give up */

/* STATE_HOLD and STATE_DRAIN */
static const Hold *hold;
static xcb_keycode_t hold_code;
static uint16_t hold_mods;
static xcb_timestamp_t hold_since;
static int hold_used;          /* another key was pressed: releasing is then not a tap */
static uint8_t sub_down[32];   /* one bit per keycode: HOLD, DRAIN keys that are still down */
static unsigned keymap_seq;    /* "is the held key still down?" on its way, 0 = none */
static int hold_lost;          /* the answer was no */
static xcb_timestamp_t ran_at; /* when a key of a hold table last ran */

/* The keysym a key produces with no modifiers: this is how keys are matched, so a binding
 * survives a keyboard layout change (the keycode may differ, the keysym does not). */
static xcb_keysym_t base_sym(xcb_keycode_t code) { return xcb_key_symbols_get_keysym(syms, code, 0); }

/* Grab a key with every NumLock/CapsLock combination, so it always works. */
static void grab_key(xcb_keycode_t code, uint16_t mods) {
  static const uint16_t locks[] = {0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2};
  for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); i++)
    xcb_grab_key(conn, 1, screen->root, mods | locks[i], code, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
}

/* Keep only the modifiers we care about (drop NumLock/CapsLock bits). */
static uint16_t clean_mods(uint16_t s) {
  return s & (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4);
}

static int is_modifier_key(xcb_keycode_t code) {
  xcb_keysym_t sym = base_sym(code);
  /* AltGr, layout switches and NumLock are modifiers too, outside the Shift_L..Hyper_R block */
  return (sym >= XK_Shift_L && sym <= XK_Hyper_R) || (sym >= XK_ISO_Lock && sym <= XK_ISO_Level5_Lock) ||
         sym == XK_Mode_switch || sym == XK_Num_Lock;
}

static void drop_keymap(void) {
  if (keymap_seq)
    xcb_discard_reply(conn, keymap_seq);
  keymap_seq = 0;
  hold_lost = 0;
}

static void end_chord(void) {
  drop_keymap();
  xcb_ungrab_keyboard(conn, XCB_CURRENT_TIME);
  state = STATE_NORMAL;
  active = NULL;
}

void keys_grab_keyboard(int owner_events) {
  if (grab_seq)
    xcb_discard_reply(conn, grab_seq); /* only the newest grab matters */
  grab_seq = xcb_grab_keyboard(conn, (uint8_t)owner_events, screen->root, XCB_CURRENT_TIME,
                               XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC)
                 .sequence;
}

static int collect_grab(void) {
  void *reply = NULL;
  xcb_generic_error_t *err = NULL;
  if (!grab_seq || !xcb_poll_for_reply(conn, grab_seq, &reply, &err))
    return 0;
  grab_seq = 0;
  const xcb_grab_keyboard_reply_t *r = reply;
  if (!r || r->status != XCB_GRAB_STATUS_SUCCESS) { /* someone else has the keyboard: give up */
    navigator_close();
    end_chord();
  }
  free(reply);
  free(err);
  return 1;
}

/* Only notes the answer: a release event may still be in the queue. keys_tick() acts, once the
 * queue is empty. */
static int collect_keymap(void) {
  void *reply = NULL;
  xcb_generic_error_t *err = NULL;
  if (!keymap_seq || !xcb_poll_for_reply(conn, keymap_seq, &reply, &err))
    return 0;
  keymap_seq = 0;
  const xcb_query_keymap_reply_t *r = reply;
  if (r && state == STATE_DRAIN) { /* forget keys that are up: their release will never come */
    for (size_t i = 0; i < sizeof(sub_down); i++)
      sub_down[i] &= r->keys[i];
  } else if (r) {
    hold_lost = !(r->keys[hold_code >> 3] & (1u << (hold_code & 7)));
  }
  free(reply);
  free(err);
  return 1;
}

int keys_collect_reply(void) {
  int got = collect_grab();
  return collect_keymap() | got;
}

/* Start a program in its own session. posix_spawn does not copy the WM's page tables, and the
 * kernel reaps the child itself (SA_NOCLDWAIT, set in keys_init), so there is nothing to wait for. */
static void spawn(const char *const *argv) {
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr))
    return;
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
  int err = posix_spawnp(NULL, argv[0], NULL, &attr, (char *const *)argv, environ);
  if (err)
    fprintf(stderr, "Iv_wm: cannot start %s: %s\n", argv[0], strerror(err));
  posix_spawnattr_destroy(&attr);
}

/* ---------- actions that key bindings can use (see keybinds.h) ---------- */

static void do_spawn(const Arg *a) { spawn(a->v); }
static void do_view(const Arg *a) { view_tag(a->i); }
static void do_tag(const Arg *a) { move_focused_to_tag(a->i); }
static void do_focus_next(const Arg *a) {
  (void)a;
  focus_next();
}
static void do_focus_prev(const Arg *a) {
  (void)a;
  focus_prev();
}
static void do_focus_last(const Arg *a) {
  (void)a;
  focus_last();
}
static void do_move_column(const Arg *a) { move_focused_column(a->i); }
static void do_full_width(const Arg *a) {
  (void)a;
  layout_toggle_full_width();
}
static void do_close(const Arg *a) {
  (void)a;
  close_focused();
}
static void do_kill(const Arg *a) {
  (void)a;
  kill_focused();
}
static void do_monocle(const Arg *a) {
  (void)a;
  layout_toggle_monocle();
}
static void do_float(const Arg *a) {
  (void)a;
  toggle_floating_focused();
}
static void do_fullscreen(const Arg *a) {
  (void)a;
  toggle_fullscreen_focused();
}
static void do_navigator(const Arg *a) {
  (void)a;
  want_navigator = 1;
}
static void do_resize(const Arg *a) { layout_resize(a->i == 0 ? -1 : a->i == 1, a->i == 2 ? -1 : a->i == 3); }
static void do_move(const Arg *a) { layout_move(a->i == 0 ? -1 : a->i == 1, a->i == 2 ? -1 : a->i == 3); }
static void do_scratch_mark(const Arg *a) {
  (void)a;
  scratch_mark_focused();
}
static void do_scratch_toggle(const Arg *a) {
  (void)a;
  scratch_toggle();
}
static void do_scratch_cycle(const Arg *a) {
  (void)a;
  scratch_cycle();
}
static void do_quit(const Arg *a) {
  (void)a;
  running = 0;
}
static void do_marktag(const Arg *a) {
  (void)a;
  marktag();
}
static void do_jumptomark(const Arg *a) {
  (void)a;
  jumptomark();
}
static void do_shiftview(const Arg *a) { shiftview(a->i); }
static void do_shifttag(const Arg *a) { shifttag(a->i); }

#include "keybinds.h"

#define LENGTH(x) (sizeof(x) / sizeof((x)[0]))

/* Grab the prefix keys (every keycode that produces the prefix keysym). */
static void grab_prefixes(void) {
  for (size_t i = 0; i < LENGTH(prefixes); i++) {
    xcb_keycode_t *codes = xcb_key_symbols_get_keycode(syms, prefixes[i].sym);
    if (!codes)
      continue;
    for (int j = 0; codes[j] != XCB_NO_SYMBOL; j++)
      grab_key(codes[j], prefixes[i].mods);
    free(codes);
  }
}

void keys_init(void) {
  /* A held key must send one release, when it is really let go: without this, auto-repeat sends
   * release + press pairs and a hold would end by itself. */
  Bool detectable = False;
  XkbSetDetectableAutoRepeat(dpy, True, &detectable);
  if (!detectable)
    fprintf(stderr, "Iv_wm: no detectable auto-repeat: hold keys will end early\n");

  /* no zombies. The disposition stays SIG_DFL and exec clears the flag, so programs see nothing */
  struct sigaction sa = {.sa_handler = SIG_DFL, .sa_flags = SA_NOCLDWAIT};
  sigemptyset(&sa.sa_mask);
  sigaction(SIGCHLD, &sa, NULL);
  int opcode, event, error, major = XkbMajorVersion, minor = XkbMinorVersion;
  if (XkbQueryExtension(dpy, &opcode, &event, &error, &major, &minor)) {
    unsigned mask = XkbMapNotifyMask | XkbNewKeyboardNotifyMask;
    XkbSelectEvents(dpy, XkbUseCoreKbd, mask, mask);
    xkb_event = event;
  }
  syms = xcb_key_symbols_alloc(conn);
  grab_prefixes();
}

/* The keyboard layout changed (setxkbmap, xmodmap): reload the table and grab the prefixes again.
 * A chord in progress is left alone: its grab and its keycodes stay valid. */
static void reload_keymap(void) {
  if (!syms)
    return;
  xcb_key_symbols_free(syms);
  syms = xcb_key_symbols_alloc(conn);
  xcb_ungrab_key(conn, XCB_GRAB_ANY, screen->root, XCB_MOD_MASK_ANY);
  grab_prefixes();
}

void keys_handle_mapping(xcb_mapping_notify_event_t *e) {
  if (e->request != XCB_MAPPING_POINTER)
    reload_keymap();
}

/* A connection opened by Xlib is an XKB client, and the server tells those about a new keymap with
 * XKB events, not with MappingNotify. All XKB events share one code; the second byte says which. */
void keys_handle_xkb(const xcb_generic_event_t *ev) {
  if ((ev->response_type & ~0x80) == xkb_event &&
      (ev->pad0 == XkbMapNotify || ev->pad0 == XkbNewKeyboardNotify))
    reload_keymap();
}

xcb_keysym_t keys_keysym(xcb_keycode_t code, uint16_t mods) {
  int column = (mods & XCB_MOD_MASK_SHIFT) ? 1 : 0;
  return xcb_key_symbols_get_keysym(syms, code, column);
}

void keys_cleanup(void) {
  xcb_key_symbols_free(syms);
  syms = NULL;
}

/* The row of the table that matches the key, or NULL. */
static const Chord *find_chord(const Chord *table, xcb_keysym_t sym, uint16_t mods) {
  for (const Chord *c = table; c && c->sym; c++) {
    if (sym != c->sym)
      continue;
    if ((mods & XCB_MOD_MASK_SHIFT) != (c->mods & XCB_MOD_MASK_SHIFT))
      continue;
    if ((c->mods & XCB_MOD_MASK_CONTROL) && !(mods & XCB_MOD_MASK_CONTROL))
      continue;
    if ((c->mods & XCB_MOD_MASK_1) && !(mods & XCB_MOD_MASK_1))
      continue;
    if ((c->mods & XCB_MOD_MASK_4) && !(mods & XCB_MOD_MASK_4))
      continue;
    return c;
  }
  return NULL;
}

static const Hold *find_hold(const Chord *table, xcb_keysym_t sym) {
  for (size_t i = 0; i < LENGTH(holds); i++)
    if (holds[i].chords == table && holds[i].sym == sym)
      return &holds[i];
  return NULL;
}

static void sub_set(xcb_keycode_t code, int down) {
  uint8_t bit = (uint8_t)(1u << (code & 7));
  sub_down[code >> 3] = down ? sub_down[code >> 3] | bit : sub_down[code >> 3] & (uint8_t)~bit;
}

static int sub_is_down(xcb_keycode_t code) { return sub_down[code >> 3] & (1u << (code & 7)); }

static int sub_any(void) {
  for (size_t i = 0; i < sizeof(sub_down); i++)
    if (sub_down[i])
      return 1;
  return 0;
}

/* The chord is over but this key may still be down: wait for it. The server is asked too, so a
 * release that happened before our grab cannot leave the keyboard grabbed. */
static void drain_key(xcb_keycode_t code) {
  drop_keymap();
  memset(sub_down, 0, sizeof(sub_down));
  sub_set(code, 1);
  state = STATE_DRAIN;
  active = NULL;
  keymap_seq = xcb_query_keymap(conn).sequence;
}

/* Run a row of a prefix table (NULL: no match, the sequence is just cancelled) and finish.
 * down: the key whose press got us here, 0 if it is up already. */
static void finish_chord(const Chord *c, xcb_keycode_t down) {
  want_navigator = 0;
  if (c)
    c->fn(&c->arg);
  if (!want_navigator) {
    if (down && running)
      drain_key(down);
    else
      end_chord(); /* quitting: the closing windows need the keyboard for "save?" dialogs */
    return;
  }
  /* The navigator takes over the chord's grab without letting go of it: an ungrab here would let
   * the rest of this key press (Space) reach the focused application. */
  drop_keymap();
  state = STATE_NORMAL;
  active = NULL;
  if (navigator_open())
    return;
  if (down)
    drain_key(down);
  else
    end_chord();
}

/* Grab the keyboard and wait for a chord, if this key is a prefix. */
static void start_prefix(const xcb_key_press_event_t *kp, xcb_keysym_t sym, uint16_t mods) {
  for (size_t i = 0; i < LENGTH(prefixes); i++) {
    if (sym != prefixes[i].sym || mods != prefixes[i].mods)
      continue;
    drop_keymap();
    keys_grab_keyboard(1);
    state = STATE_PREFIX;
    active = prefixes[i].chords;
    prefix_code = kp->detail;
    deadline = now_ms() + CHORD_TIMEOUT_MS;
    return;
  }
}

void keys_handle_press(xcb_key_press_event_t *kp) {
  uint16_t mods = clean_mods(kp->state);
  xcb_keysym_t sym = base_sym(kp->detail);

  /* while the navigator is open it gets every key */
  if (navigator_is_open()) {
    navigator_handle_key(kp);
    if (!navigator_is_open())
      drain_key(kp->detail); /* it closed: keep the keyboard until this key is up */
    return;
  }

  if (state == STATE_NORMAL) {
    start_prefix(kp, sym, mods);
    return;
  }

  /* pressing Ctrl or Shift alone must not cancel */
  if (is_modifier_key(kp->detail))
    return;

  if (state == STATE_DRAIN) {
    if (sub_is_down(kp->detail))
      return; /* auto-repeat of a key we are waiting for */
    if (sym == XK_Escape)
      end_chord();
    else
      start_prefix(kp, sym, mods); /* fast typing: the next prefix before the last key is up */
    return;
  }

  if (state == STATE_HOLD) {
    if (kp->detail == hold_code)
      return; /* auto-repeat of the held key */
    if (sym == XK_Escape) {
      drain_key(kp->detail);
      return;
    }
    hold_used = 1; /* with any other key, letting go is no longer a tap */
    const Chord *c = find_chord(hold->keys, sym, mods);
    /* still marked down: this press is auto-repeat, not a new tap. Keys with no row are marked too,
     * so the keyboard is kept until they are up and their repeat is not typed into the application */
    int repeat = sub_is_down(kp->detail);
    sub_set(kp->detail, 1);
    if (c) {
      /* each program started costs far more than the key press, so those are limited. Resizing
       * follows the keyboard's rate */
      if (repeat && ((c->mods & ONCE) || (c->fn == do_spawn && kp->time - ran_at < HOLD_REPEAT_MS)))
        return;
      ran_at = kp->time;
      c->fn(&c->arg);
    }
    return;
  }

  if (kp->detail == prefix_code)
    return;

  const Chord *c = find_chord(active, sym, mods);
  /* a row that asks for Ctrl (C-s) wins over holding the same key */
  if (!(c && c->mods) && !(mods & XCB_MOD_MASK_SHIFT) && (hold = find_hold(active, sym))) {
    state = STATE_HOLD;
    hold_code = kp->detail;
    hold_mods = mods;
    hold_since = kp->time;
    hold_used = 0;
    memset(sub_down, 0, sizeof(sub_down));
    /* If the WM was slow, the key may have been let go before our grab: that release went
     * elsewhere and would never arrive. Ask, without waiting. */
    keymap_seq = xcb_query_keymap(conn).sequence;
    return;
  }
  finish_chord(c, kp->detail);
}

void keys_handle_release(xcb_key_release_event_t *kr) {
  if (state != STATE_HOLD && state != STATE_DRAIN)
    return;

  if (state == STATE_HOLD && kr->detail == hold_code) {
    if (!hold_used) { /* a quick tap alone: the key's ordinary binding. A long hold: nothing */
      finish_chord(
          kr->time - hold_since <= TAP_MS ? find_chord(active, base_sym(hold_code), hold_mods) : NULL, 0);
    } else if (sub_any()) {
      drop_keymap(); /* that answer is older than the tapped keys: it must not clear them */
      state = STATE_DRAIN;
    } else {
      end_chord();
    }
    return;
  }

  sub_set(kr->detail, 0);
  if (state == STATE_DRAIN && !sub_any())
    end_chord();
}

int keys_tick(void) {
  if ((hold_lost && state == STATE_HOLD) || (state == STATE_DRAIN && !sub_any()))
    end_chord();
  hold_lost = 0;
  if (state != STATE_PREFIX || !CHORD_TIMEOUT_MS)
    return -1;
  int64_t left = deadline - now_ms();
  if (left > 0)
    return (int)left;
  drain_key(prefix_code); /* still holding the prefix key: its repeat must not be typed */
  return -1;
}
