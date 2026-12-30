/*
 * Iv_wm - a minimal XCB window manager
 *
 * Focus follows the mouse (FOCUS_FOLLOWS_MOUSE in config.h); a click also focuses and raises.
 *
 * Keys (the full tables are in keybinds.h): Ctrl+. and Ctrl+; are two prefixes. Each one opens
 * its own table of chords: press the prefix, release, then press the chord key.
 *
 *   Ctrl+.  "go"      Enter terminal | b browser | e files | o emacs | v volume mixer | i screenshot
 *                     = / - brightness | space window navigator | 1..6 go to workspace
 *                     s / f previous / next workspace | Ctrl+s / Ctrl+f previous / next window
 *                     m mark this workspace as home | j jump between home and the previous one
 *                     k last used window | x column full width on/off
 *                     d show / hide scratchpad | t next scratchpad
 *                     hold a: p / n volume up / down, m mute | hold g: p / n brightness
 *
 *   Ctrl+;  "window"  q close | Shift+q force kill | Ctrl+c quit
 *                     1..6 send window to workspace (stay here)
 *                     s / f send window to previous / next workspace and follow it
 *                     Ctrl+s / Ctrl+f move the column left / right
 *                     m grid <-> monocle | w window tiled <-> floating | Shift+f fullscreen on/off
 *                     d make the window a scratchpad / release it
 *                     hold r: h/l column width; h/j/k/l resize a floating window (Shift = move it)
 *
 * Mouse: Alt+left drag moves (the window floats), Alt+middle click switches tiled <-> floating.
 */

#include "wm.h"
#include "client.h"
#include "keys.h"
#include "layout.h"
#include "navigator.h"
#include "pointer.h"
#include "props.h"

#include <X11/Xlib-xcb.h>
#include <xcb/xcb_cursor.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

xcb_connection_t *conn;
xcb_screen_t *screen;
int running = 1;
Display *dpy;
xcb_timestamp_t event_time, last_time;

#define BATCH_MAX 64 /* commit and flush at least this often during an event storm */

static xcb_timestamp_t time_of(const xcb_generic_event_t *ev) {
  switch (ev->response_type & ~0x80) {
  case XCB_KEY_PRESS:
  case XCB_KEY_RELEASE:
    return ((const xcb_key_press_event_t *)ev)->time;
  case XCB_BUTTON_PRESS:
    return ((const xcb_button_press_event_t *)ev)->time;
  case XCB_BUTTON_RELEASE:
    return ((const xcb_button_release_event_t *)ev)->time;
  case XCB_MOTION_NOTIFY:
    return ((const xcb_motion_notify_event_t *)ev)->time;
  case XCB_ENTER_NOTIFY:
    return ((const xcb_enter_notify_event_t *)ev)->time;
  case XCB_PROPERTY_NOTIFY:
    return ((const xcb_property_notify_event_t *)ev)->time;
  default:
    return 0;
  }
}

/* Errors from Xlib's own requests (text drawing) must not kill the WM. */
static int xlib_error(Display *d, XErrorEvent *e) {
  (void)d;
  if (e->error_code != BadWindow)
    fprintf(stderr, "Xlib error: code %u, major opcode %u\n", e->error_code, e->request_code);
  return 0;
}

/* The arrow cursor. We load it from the Xcursor theme, the same source Firefox, Emacs and the
 * other programs use, so the pointer looks the same everywhere. (The old "cursor" font arrow is
 * a small bitmap: it is only the fallback.) Theme and size come from $XCURSOR_THEME and
 * $XCURSOR_SIZE or from Xcursor.theme / Xcursor.size in ~/.Xresources. */
static xcb_cursor_t load_cursor(void) {
  xcb_cursor_context_t *ctx;
  if (xcb_cursor_context_new(conn, screen, &ctx) >= 0) {
    xcb_cursor_t c = xcb_cursor_load_cursor(ctx, "left_ptr");
    xcb_cursor_context_free(ctx);
    if (c != XCB_CURSOR_NONE)
      return c;
  }

  /* fallback: glyph 68 = left_ptr, 69 = its mask, from the "cursor" font */
  xcb_font_t font = xcb_generate_id(conn);
  xcb_open_font(conn, font, strlen("cursor"), "cursor");
  xcb_cursor_t cursor = xcb_generate_id(conn);
  xcb_create_glyph_cursor(conn, cursor, font, font, 68, 69, 0, 0, 0, 0xffff, 0xffff, 0xffff);
  xcb_close_font(conn, font);
  return cursor;
}

static int setup_root(void) {
  xcb_cursor_t cursor = load_cursor();

  uint32_t values[] = {XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                           XCB_EVENT_MASK_STRUCTURE_NOTIFY | /* root resize (xrandr) */
                           XCB_EVENT_MASK_FOCUS_CHANGE,
                       cursor};
  xcb_void_cookie_t ck =
      xcb_change_window_attributes_checked(conn, screen->root, XCB_CW_EVENT_MASK | XCB_CW_CURSOR, values);
  xcb_generic_error_t *err = xcb_request_check(conn, ck);

  xcb_free_cursor(conn, cursor);

  if (err) {
    fprintf(stderr, "Cannot take over the root window. Is another WM running?\n");
    free(err);
    return -1;
  }
  return 0;
}

static int sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t signalled; /* checked even when events never stop arriving */

int64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void on_signal(int sig) {
  int saved = errno;
  signalled = 1;
  char c = (char)sig;
  ssize_t n = write(sig_pipe[1], &c, 1); /* async-signal-safe */
  (void)n;
  errno = saved;
}

/* Handlers go back to the default on exec, and both ends are close-on-exec. */
static int signals_init(void) {
  if (pipe(sig_pipe))
    return -1;
  for (int i = 0; i < 2; i++) {
    fcntl(sig_pipe[i], F_SETFD, FD_CLOEXEC);
    fcntl(sig_pipe[i], F_SETFL, O_NONBLOCK);
  }
  struct sigaction sa = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  return 0;
}

static void event_loop(void) {
  xcb_generic_event_t *ev;
  int batch = 0;
  while (running && !signalled) {
    /* Handle what has arrived, then do the deferred work once, send everything and sleep. */
    ev = batch < BATCH_MAX ? xcb_poll_for_queued_event(conn) : NULL;
    if (!ev) {
      int timeout = pointer_tick();
      int chord = keys_tick();
      if (chord >= 0 && (timeout < 0 || chord < timeout))
        timeout = chord;
      event_time = 0;           /* a reply has no timestamp of its own */
      client_collect_replies(); /* every batch: a flood of events must not starve them */
      int redraw = client_commit();
      if (redraw >= 0 && (timeout < 0 || redraw < timeout))
        timeout = redraw;
      XFlush(dpy);     /* Xft drawing waits in Xlib's own buffer: xcb_flush() does not send it */
      xcb_flush(conn); /* everything we asked for through XCB */
      navigator_idle();
      batch = 0;
      ev = xcb_poll_for_event(conn);
      if (!ev) {
        if (xcb_connection_has_error(conn))
          break;        /* the connection to the server is gone */
        event_time = 0; /* a reply has no timestamp of its own */
        int got = keys_collect_reply();
        got |= client_collect_replies();
        if (got)
          continue;
        ev = xcb_poll_for_queued_event(conn); /* collecting may have read events */
      }
      if (!ev) {
        struct pollfd fds[2] = {{xcb_get_file_descriptor(conn), POLLIN, 0}, {sig_pipe[0], POLLIN, 0}};
        poll(fds, 2, timeout); /* a signal sets signalled and writes to the pipe */
        continue;
      }
    }
    batch++;
    pointer_note_sequence(ev->full_sequence);
    event_time = time_of(ev);
    if (event_time)
      last_time = event_time;

    switch (ev->response_type & ~0x80) {
    case 0: {
      xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
      if (e->error_code != XCB_WINDOW) /* windows vanishing under our feet are normal */
        fprintf(stderr, "X error: code %u, major opcode %u\n", e->error_code, e->major_code);
      break;
    }
    case XCB_MAP_REQUEST:
      manage(((xcb_map_request_event_t *)ev)->window); /* it raises the navigator when needed */
      break;
    case XCB_CONFIGURE_REQUEST:
      layout_handle_configure_request((xcb_configure_request_event_t *)ev);
      break;
    case XCB_CONFIGURE_NOTIFY: {
      /* a ConfigureNotify for the root window itself means the screen size changed */
      xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
      if (e->window == screen->root &&
          (e->width != screen->width_in_pixels || e->height != screen->height_in_pixels)) {
        screen->width_in_pixels = e->width;
        screen->height_in_pixels = e->height;
        layout_screen_resized();
        client_nav_changed();
      }
      break;
    }
    case XCB_MAPPING_NOTIFY:
      keys_handle_mapping((xcb_mapping_notify_event_t *)ev);
      break;
    case XCB_UNMAP_NOTIFY:
      handle_unmap_notify(((xcb_unmap_notify_event_t *)ev)->window);
      break;
    case XCB_DESTROY_NOTIFY:
      unmanage(((xcb_destroy_notify_event_t *)ev)->window);
      break;
    case XCB_ENTER_NOTIFY:
      pointer_handle_enter((xcb_enter_notify_event_t *)ev);
      break;
    case XCB_FOCUS_IN: {
      const xcb_focus_in_event_t *e = (const xcb_focus_in_event_t *)ev;
      if (e->mode == XCB_NOTIFY_MODE_GRAB || e->mode == XCB_NOTIFY_MODE_UNGRAB)
        break;
      if (e->event != screen->root) {
        if (e->detail != XCB_NOTIFY_DETAIL_POINTER)
          client_focus_in(e->event, ev->full_sequence);
      } else if (e->detail == XCB_NOTIFY_DETAIL_INFERIOR || e->detail == XCB_NOTIFY_DETAIL_POINTER_ROOT ||
                 e->detail == XCB_NOTIFY_DETAIL_NONE) {
        client_focus_lost();
      }
      break;
    }
    case XCB_BUTTON_PRESS:
      pointer_handle_button((xcb_button_press_event_t *)ev);
      break;
    case XCB_BUTTON_RELEASE:
      pointer_handle_release((xcb_button_release_event_t *)ev);
      break;
    case XCB_MOTION_NOTIFY:
      pointer_handle_motion((xcb_motion_notify_event_t *)ev);
      break;
    case XCB_PROPERTY_NOTIFY:
      client_property_changed((xcb_property_notify_event_t *)ev);
      break;
    case XCB_CLIENT_MESSAGE:
      client_message((xcb_client_message_event_t *)ev);
      break;
    case XCB_EXPOSE:
      if (((xcb_expose_event_t *)ev)->count == 0)
        navigator_handle_expose(((xcb_expose_event_t *)ev)->window);
      break;
    case XCB_KEY_PRESS:
      keys_handle_press((xcb_key_press_event_t *)ev);
      break;
    case XCB_KEY_RELEASE:
      keys_handle_release((xcb_key_release_event_t *)ev);
      break;
    default:
      keys_handle_xkb(ev); /* extension events have no fixed code */
      break;
    }
    free(ev);
  }
}

#if LOCK_MEMORY
/* Lock only what gets used (MCL_ONFAULT), now and later. The limit is checked first: it counts
 * everything mapped, and once MCL_FUTURE is on, going over it makes later allocations fail. */
static void lock_memory(void) {
  struct rlimit lim;
  if (getrlimit(RLIMIT_MEMLOCK, &lim) ||
      (lim.rlim_cur != RLIM_INFINITY && lim.rlim_cur < (rlim_t)LOCK_MEMORY_LIMIT_MB << 20)) {
    fprintf(stderr, "Iv_wm: memory not locked: the memlock limit is below %d MB (ulimit -l)\n",
            LOCK_MEMORY_LIMIT_MB);
    return;
  }
  if (mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT))
    perror("Iv_wm: mlockall");
}
#endif

int main(void) {
  dpy = XOpenDisplay(NULL); /* uses $DISPLAY */
  if (!dpy) {
    fprintf(stderr, "Unable to connect to the X server.\n");
    return EXIT_FAILURE;
  }
  conn = XGetXCBConnection(dpy);
  XSetEventQueueOwner(dpy, XCBOwnsEventQueue);
  XSetErrorHandler(xlib_error);

  /* the screen DISPLAY names, which is not always the first one */
  xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn));
  for (int i = DefaultScreen(dpy); i > 0; i--)
    xcb_screen_next(&it);
  screen = it.data;

  if (setup_root() != 0) {
    XCloseDisplay(dpy);
    return EXIT_FAILURE;
  }

  props_setup_ewmh(); /* tell applications what we support, so F11 in a browser works */
  keys_init();
  pointer_init();           /* Alt+mouse */
  clients_adopt_existing(); /* windows that were open before we started */
#if LOCK_MEMORY
  lock_memory();
#endif

  if (signals_init() != 0)
    perror("Iv_wm: signal setup");
  event_loop();

  if (signalled) { /* kill, logout, restart: never destroy the user's work */
    clients_release();
    free(xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), NULL));
  } else {
    clients_kill_all(); /* quitting the WM closes every window */
  }
  clients_free_all();
  navigator_cleanup();
  keys_cleanup();
  XCloseDisplay(dpy);
  return 0;
}
