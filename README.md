# Iv_wm

A small, quiet X11 window manager written in C with XCB.

No bars, no borders, no title buttons. Just your windows in columns that scroll sideways, and your keyboard. I built it to work exactly the way I wanted, and it is what I use every day.

## Features

- **Scrolling columns:** each tiled window is a full-height column (1/3, 1/2, 2/3 or full width). A single window takes the whole screen.
- **Monocle and floating:** toggle per workspace or per window. Dialogs float on their own.
- **6 workspaces**, with a "home" bookmark you can jump back to.
- **Window navigator:** a popup list of all windows, with jump letters and search.
- **Scratchpads:** up to 4, shown and hidden with one chord.
- **Key chords:** two prefixes, Emacs style, with hold-to-repeat for volume, brightness and resizing.
- **Focus follows mouse**, plus Alt+drag to move a window.

It manages a single screen; there is no per-monitor support.

## Install

On Arch Linux:

```sh
sudo pacman -S --needed base-devel libx11 libxcb xcb-util-keysyms xcb-util-cursor libxft fontconfig
make
sudo make install
```

Then choose **Iv_wm** in your display manager (for example SDDM).

The default bindings start `alacritty`, `vivaldi-stable`, `thunar`, `emacsclient`, `pavucontrol`, `gnome-screenshot`, `brightnessctl` and `pactl`. Change them in `keybinds.h` to the programs you use.

## Keys

Press a prefix, release it, then press the next key.

### `Ctrl+.` — go

| Key | Action |
|---|---|
| `Enter` | Terminal |
| `b` `e` `o` | Browser, files, Emacs |
| `v` `i` | Volume mixer, screenshot |
| `Space` | Window navigator |
| `1`–`6` | Go to workspace |
| `s` `f` | Previous / next workspace |
| `Ctrl+s` `Ctrl+f` | Previous / next window |
| `k` | Last used window |
| `m` `j` | Mark home workspace, jump to / from it |
| `x` | Full column width on / off |
| `d` `t` | Show / hide scratchpad, next scratchpad |
| hold `a` | `p` / `n` volume, `m` mute |
| hold `g` | `p` / `n` brightness |

### `Ctrl+;` — window

| Key | Action |
|---|---|
| `q` / `Shift+q` | Close / force kill |
| `1`–`6` | Send window to workspace |
| `s` `f` | Send to previous / next workspace and follow |
| `Ctrl+s` `Ctrl+f` | Move column left / right |
| `m` | Monocle on / off |
| `w` | Tiled / floating |
| `Shift+f` | Fullscreen |
| `d` | Make or release a scratchpad |
| hold `r` | `h` `l` resize column; `h` `j` `k` `l` resize floating window, with `Shift` move it |
| `Ctrl+c` | Quit (**closes all windows**) |

Mouse: `Alt` + left drag moves a window, `Alt` + middle click toggles floating.

In the navigator: press a letter to jump, `j` / `k` to move, `/` to search, `Enter` to select, `Esc` to close.

## Configure

Edit `config.h` (workspaces, column widths, colors, font, timeouts) or `keybinds.h` (keys and programs), then run `make && sudo make install` and log in again.

The navigator font is set by `NAV_FONTS` in `config.h`.

`LOCK_MEMORY` keeps the WM from being swapped out. It needs a `memlock` limit; see the comment in `config.h`.