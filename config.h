#ifndef CONFIG_H
#define CONFIG_H

/* Iv_wm settings. Change a value, then run: make && sudo make install.
 * Key bindings live in keybinds.h. */

#define NTAGS 6 /* number of workspaces, 1..9 (also edit TAGKEYS in keybinds.h) */
#if NTAGS < 1 || NTAGS > 9
#error "NTAGS must be between 1 and 9"
#endif

/* 1: hovering a window focuses it. 0: focus only changes by key or click. */
#define FOCUS_FOLLOWS_MOUSE 1

/* 1: an app asking to be activated (a clicked link, a notification) may switch workspace.
 * 0: only pagers and tools like wmctrl may. */
#define ACTIVATE_SWITCHES_TAG 1

#define FLOAT_SCALE_PERCENT 60 /* size of a new floating window, in % of the screen */
#define FLOAT_STEP 30          /* pixels per key press when resizing/moving a floating window */

/* 1: keep the WM's pages in RAM once used, so they are never swapped out. 0: normal (default).
 * Needs a memlock limit of at least LOCK_MEMORY_LIMIT_MB (check with: ulimit -l, in KB), e.g. a file
 * /etc/security/limits.d/iv_wm.conf with the line:   yourname  -  memlock  65536
 * then log out and back in. With a lower limit the WM prints a warning and runs unlocked. */

/* e.g command: echo 'suvam - memlock 65536' | sudo tee /etc/security/limits.d/iv_wm.conf */
#define LOCK_MEMORY 1
#define LOCK_MEMORY_LIMIT_MB 64

/* ---- key chords ---- */
#define CHORD_TIMEOUT_MS 2000 /* a prefix with no key after it is cancelled after this long, 0 = never */
#define HOLD_REPEAT_MS 100    /* a held volume / brightness key runs at most this often, 0 = no limit */
#define TAP_MS 300            /* a hold key (keybinds.h) released sooner, alone, runs its normal binding */

/* ---- mouse: hold DRAG_MOD (Alt) ----
 * left button: move a window (it floats), middle button: tiled <-> floating. */
#define DRAG_MOD XCB_MOD_MASK_1 /* XCB_MOD_MASK_4 = Super */
#define DRAG_THRESHOLD 8        /* pixels the mouse must travel before a tiled window floats */
#define DRAG_INTERVAL_MS 8      /* at most one geometry update per this many milliseconds */

/* Column widths, in sixths of the screen: 2 = 1/3, 3 = 1/2, 4 = 2/3, 6 = full.
 * Ctrl+; r, then h / l steps through them. Keep the list in growing order. */
#define COLUMN_STEPS {2, 3, 4, 6}
#define COLUMN_DEFAULT 3 /* width of a new window: must be in the list */

#define MAX_SCRATCHPADS 4
#define SCRATCH_SCALE_PERCENT 88 /* size of a shown scratchpad, in % of the screen */

/* Quitting the WM first asks every window to close (WM_DELETE_WINDOW), so apps can save their
 * work. Windows that are still open after this many milliseconds are killed. */
#define QUIT_GRACE_MS 2000

/* ---- window navigator (Ctrl+. space) ----
 * Fonts are Xft/fontconfig names, like dwm: the first one that exists is used.
 * Check a name with:  fc-list | grep -i caskaydia */
#define NAV_FONTS {"CaskaydiaCove NF SemiBold:size=11"}
#define NAV_BG "#111111"
#define NAV_FG "#dddddd"
#define NAV_SEL_BG "#005577"
#define NAV_SEL_FG "#eeeeee"
#define NAV_BORDER "#005577"

/* Jump keys, in row order (best keys first). Never put j, k or / here: they are used by the
 * navigator itself. Avoided on purpose: q a z x c, digits and punctuation. */
#define NAV_HINTS "fdghertyuislopwvbnm"

#endif
