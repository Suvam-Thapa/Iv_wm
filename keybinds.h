/*
 * keybinds.h - commands and key bindings. Included only by keys.c.
 *
 * Every PREFIX key opens its own table of CHORDS:   prefix, then chord key.
 *   Ctrl+.  "go"      launch programs, switch workspaces, window list
 *   Ctrl+;  "window"  act on the focused window: close, send, layout, resize
 * Add a new prefix: write a table ending with {0}, then add a row to prefixes[].
 *
 * Modifiers: 0, SHIFT, CTRL (also XCB_MOD_MASK_1 = Alt, XCB_MOD_MASK_4 = Super).
 * Chord rules: keys are matched by their unshifted keysym; Shift must match exactly;
 * Control is only required when the row lists it (so "prefix n" and "prefix C-n" both work).
 */

#define SHIFT XCB_MOD_MASK_SHIFT
#define CTRL XCB_MOD_MASK_CONTROL
#define ONCE (1u << 15) /* hold tables only: ignore auto-repeat (for toggles) */

/* ---------- programs: {"program", "argument", ..., NULL} (no shell involved) ---------- */
static const char *termcmd[] = {"/bin/sh", "-c", "alacritty msg create-window || exec alacritty", NULL};
static const char *browser[] = {"vivaldi-stable", "--disable-gpu-vsync", NULL};
static const char *files[] = {"thunar", NULL};
static const char *volume[] = {"pavucontrol", NULL};
static const char *emacs[] = {"emacsclient", "-c", "-a", "", NULL};
static const char *screenshot[] = {"gnome-screenshot", "-i", NULL};
static const char *brightness_up[] = {"brightnessctl", "s", "+2%", NULL};
static const char *brightness_down[] = {"brightnessctl", "s", "2%-", NULL};
static const char *volume_up[] = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", "+5%", NULL};
static const char *volume_down[] = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", "-5%", NULL};
static const char *volume_mute[] = {"pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", NULL};
/* a shell line (pipes, &&, $VARS): {"/bin/sh", "-c", "notify-send hi && date", NULL} */

/* one row per workspace digit; "fn" decides what the digit does (do_view or do_tag) */
#define TAGKEYS(fn)                                                                                          \
  {XK_1, 0, fn, {.i = 0}}, {XK_2, 0, fn, {.i = 1}}, {XK_3, 0, fn, {.i = 2}}, {XK_4, 0, fn, {.i = 3}},        \
      {XK_5, 0, fn, {.i = 4}}, {                                                                             \
    XK_6, 0, fn, {.i = 5}                                                                                    \
  }

/* one direction: the key resizes, Shift+key moves. 0 left, 1 right, 2 up, 3 down */
#define DIRKEY(key, dir)                                                                                     \
  {key, 0, do_resize, {.i = dir}}, {                                                                         \
    key, SHIFT, do_move, { .i = dir }                                                                        \
  }

/* ---------- hold keys: keep the key down after a prefix and tap these, release it to finish ---------- */
static const Chord keys_sound[] = {{XK_p, 0, do_spawn, {.v = volume_up}},
                                   {XK_n, 0, do_spawn, {.v = volume_down}},
                                   {XK_m, ONCE, do_spawn, {.v = volume_mute}},
                                   {0}};
static const Chord keys_light[] = {
    {XK_p, 0, do_spawn, {.v = brightness_up}}, {XK_n, 0, do_spawn, {.v = brightness_down}}, {0}};
/* h/l column width; h/j/k/l size of a floating window, with Shift: move it */
static const Chord keys_size[] = {DIRKEY(XK_h, 0),  DIRKEY(XK_l, 1),    DIRKEY(XK_k, 2),
                                  DIRKEY(XK_j, 3),  DIRKEY(XK_Left, 0), DIRKEY(XK_Right, 1),
                                  DIRKEY(XK_Up, 2), DIRKEY(XK_Down, 3), {0}};

/* ---------- Ctrl+.  "go" ---------- */
static const Chord chords_go[] = {/* key           mods  function        argument */
                                  {XK_Return, 0, do_spawn, {.v = termcmd}},
                                  {XK_b, 0, do_spawn, {.v = browser}},
                                  {XK_e, 0, do_spawn, {.v = files}},
                                  {XK_o, 0, do_spawn, {.v = emacs}},
                                  {XK_v, 0, do_spawn, {.v = volume}},
                                  {XK_i, 0, do_spawn, {.v = screenshot}},
                                  {XK_equal, 0, do_spawn, {.v = brightness_up}},
                                  {XK_minus, 0, do_spawn, {.v = brightness_down}},

                                  {XK_space, 0, do_navigator, {0}}, /* window list with letter hints */
                                  /* the CTRL rows must stay above the plain s / f rows */
                                  {XK_s, CTRL, do_focus_prev, {0}},
                                  {XK_f, CTRL, do_focus_next, {0}},
                                  {XK_m, 0, do_marktag, {0}},    /* bookmark this workspace as "home" */
                                  {XK_j, 0, do_jumptomark, {0}}, /* toggle home <-> previous workspace */
                                  {XK_s, 0, do_shiftview, {.i = -1}},
                                  {XK_f, 0, do_shiftview, {.i = +1}},
                                  {XK_x, 0, do_full_width, {0}}, /* this column: full width and back */
                                  {XK_k, 0, do_focus_last, {0}}, /* the window used before this one */
                                  {XK_d, 0, do_scratch_toggle, {0}},
                                  {XK_t, 0, do_scratch_cycle, {0}},
                                  TAGKEYS(do_view),
                                  {0}};

/* ---------- Ctrl+;  "window" ---------- */
static const Chord chords_window[] = {
    {XK_q, 0, do_close, {0}},
    {XK_q, SHIFT, do_kill, {0}},
    {XK_c, CTRL, do_quit, {0}},
    /* the CTRL rows must stay above the plain s / f rows */
    {XK_s, CTRL, do_move_column, {.i = -1}}, /* move this column left / right */
    {XK_f, CTRL, do_move_column, {.i = +1}},
    {XK_s, 0, do_shifttag, {.i = -1}}, /* send window to previous workspace, follow it */
    {XK_f, 0, do_shifttag, {.i = +1}}, /* send window to next workspace, follow it */
    {XK_f, SHIFT, do_fullscreen, {0}},
    {XK_m, 0, do_monocle, {0}}, /* grid <-> monocle, this workspace */
    {XK_w, 0, do_float, {0}},   /* this window: tiled <-> floating */
    {XK_d, 0, do_scratch_mark, {0}},
    TAGKEYS(do_tag), /* send the window to workspace N, stay here */
    {0}};

/* ---------- which key can be held, after which prefix ----------
 * Best pick a key with no row in the table above. If it has one, that row still works, but runs when
 * the key is released instead of when it is pressed. */
static const Hold holds[] = {
    {chords_go, XK_a, keys_sound},    /* Ctrl+. hold a: p up, n down, m mute */
    {chords_go, XK_g, keys_light},    /* Ctrl+. hold g: p brighter, n darker */
    {chords_window, XK_r, keys_size}, /* Ctrl+; hold r: resize / move */
};

/* ---------- which prefix opens which table ---------- */
static const Prefix prefixes[] = {
    {XK_period, CTRL, chords_go},
    {XK_semicolon, CTRL, chords_window},
};
