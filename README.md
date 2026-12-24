# hyprscrolling

A scrolling (column-based) layout plugin for [Hyprland](https://hyprland.org/).

Based on the `hyprscrolling` plugin from [hyprwm/hyprland-plugins](https://github.com/hyprwm/hyprland-plugins) (BSD-3-Clause), ported to the Hyprland 0.57 API and extended with extra features. The idea goes back to [hyprscroller](https://github.com/dawsers/hyprscroller) by dawsers. The Hyprland API port and parts of the implementation were developed with AI assistance. See [LICENSE](./LICENSE) for which license applies to what.

> **Work in progress.** Core functionality is stable and daily-driven. Built and tested against Hyprland 0.57.2.

---

## Features

- Column-based scrolling layout (like PaperWM / Scroller)
- Column pinning to left/right screen edge
- Column collapse/expand toggle
- Zen mode — show only the focused column (follows focus and new windows)
- Optional vertical scrolling within columns (`column_scroll`), niri-style
- niri-style overview: the whole strip zooms out (animated, no window resizing) so every column and stacked window is visible; pick with click/Enter, navigate with keys/wheel, drag windows to rearrange
- Floating windows in the overview: with no tiled windows (e.g. hyprflow's desktop mode) they're laid out as a grid, like Windows' Task View, and glide back when it closes
- Minimized (hidden) windows, e.g. from [hyprflow](https://github.com/Nyks45/hyprflow): their column closes up and focus skips them, and they come back in place; the overview shows them dimmed in their place, and picking one restores it
- Focus history (back/forward navigation)
- Per-window-class automatic column width rules
- Column-level workspace movement
- Preset column width cycling
- All columns fit-to-screen operations

---

## Installation

The plugin must be built against the exact Hyprland version you run. Rebuild it after every Hyprland update.

### With hyprpm

```bash
hyprpm add https://github.com/Nyks45/hyprscroller
hyprpm enable hyprscrolling
```

### Build from source

**Requirements:** `hyprland` (headers), `libdrm`, `libinput`, `libudev`, `pangocairo`, `pixman-1`, `wayland-server`, `xkbcommon`

```bash
git clone https://github.com/Nyks45/hyprscroller
cd hyprscroller
make
```

This produces `hyprscrolling.so` in the project directory.

### Load the plugin

Lua config (`hyprland.lua`, Hyprland 0.57+):

```lua
hl.plugin.load("/path/to/hyprscroller/hyprscrolling.so")

hl.config({
    general = {
        layout = "hyprscrolling",
    },
})
```

hyprlang config (`hyprland.conf`):

```
plugin = /path/to/hyprscroller/hyprscrolling.so
general {
    layout = hyprscrolling
}
```

To try it in a running session without editing your config: `hyprctl plugin load /path/to/hyprscrolling.so`.

---

## Configuration

All options live under `plugin:hyprscrolling:`, i.e. `plugin = { hyprscrolling = { ... } }` in Lua or `plugin { hyprscrolling { ... } }` in hyprlang.

| Option | Type | Default | Description |
|---|---|---|---|
| `column_width` | float (0–1) | `0.5` | Default column width as a fraction of monitor width |
| `window_default_height` | float (0–1) | `1.0` | Height of a new window in a column. `1.0` splits the column equally; smaller values give the new window that share, never squeezing others below 10%. With `column_scroll`, it's the window's height as a fraction of the screen (`1.0` = full height) |
| `fullscreen_on_one_column` | bool | `false` | If there's only one column, make it fullscreen |
| `focus_fit_method` | int | `0` | Column scroll behaviour on focus: `0` = center, `1` = fit into view, `2` = gap-free center |
| `follow_focus` | int | `1` | `0` = off, `1` = scroll on keyboard/programmatic focus, `2` = scroll on all focus including mouse hover (immediately, no timer) |
| `follow_min_visible` | float (0–1) | `0.0` | Minimum visible fraction of a window before scrolling (0 = always scroll) |
| `follow_debounce_ms` | int | `0` | Debounce time (ms) for follow_focus events |
| `follow_hover` | bool | `false` | Scroll to a window when the cursor hovers over it (uses `hover_delay_ms`) |
| `hover_delay_ms` | int | `500` | Delay in ms before a hover triggers scrolling |
| `focus_wrap` | bool | `true` | Wrap focus at column/window edges |
| `center_active_column` | bool | `false` | Always scroll to center the focused column after every focus change |
| `column_widths` | string | `0.333,0.5,0.667,1.0` | Comma-separated preset widths for `colresize +conf` / `-conf` cycling |
| `explicit_column_widths` | string | *(empty)* | Same as `column_widths`; takes precedence when set |
| `window_heights` | string | `0.333,0.5,0.667,1.0` | Comma-separated preset heights for `rowresize +conf` / `-conf` cycling |
| `collapsed_width` | int (px) | `30` | Width of a collapsed column in pixels |
| `focus_history` | bool | `true` | Enable focus history for `focusback` / `focusfwd` |
| `auto_width_rules` | string | *(empty)* | Per-class automatic column width: `firefox:0.7, kitty:0.3` |
| `click_edge_left` | int (px) | `0` | Extra fixed margin at the left monitor edge where clicks/hover don't scroll. Usually not needed: clicks and hover on the shell (reserved bar areas, and panels/drawers/notifications in the top/overlay layers) are detected and ignored automatically |
| `click_edge_right` | int (px) | `0` | Same for the right monitor edge |
| `overview_animate` | bool | `true` | Animate the overview zoom (uses your `windowsMove` animation curve and speed) |
| `overview_zoom` | float (0.1–1) | `0.5` | Largest overview scale. It zooms out further when needed so every window fits |
| `overview_titles` | bool | `true` | Show window titles on the overview thumbnails |
| `switch_all_workspaces` | bool | `true` | `overview switch` (Alt+Tab) also goes to windows on other workspaces; the switcher shows them in rows below this workspace's |
| `overview_accent` | int (0xAARRGGBB) | `0xff89b4fa` | Colour of the highlight around the hovered/selected window in the overview |
| `predict_size` | int (0/1) | `1` | Tell new windows their column size up front; 0 lets them open at their own size (for setups that float new windows, e.g. hyprflow's desktop mode) |
| `peek_width` | int (px) | `0` | Keep this much of the neighbouring columns visible at each side, so off-screen windows stay visible and can be hovered/clicked. Column widths are fractions of the usable width minus the two peek strips |
| `stretch_to_fill` | bool | `false` | When the columns together are narrower than the screen, stretch them to fill it instead of centring them |
| `new_window_placement` | string | `column` | Where new windows open: `column` = in their own new column next to the focused one, `stack` = in the focused column, below the focused window |
| `stack_after_columns` | int | `0` | With `column` placement: once the workspace has this many columns, new windows stack below the focused window instead (`0` = never) |
| `column_scroll` | bool | `false` | Columns scroll vertically: windows in a column keep their own height instead of sharing the screen, a new stacked window opens below and the column scrolls to it, and focusing a window scrolls its column. `peek_width` also applies vertically. Resizing changes only that window's height |
| `fullscreen_screen_sized` | bool | `false` | Make X11 windows that open asking for the full screen size (borderless games and the like) fullscreen instead of squeezing them into a column. Windows that request fullscreen are always honoured |

A config reload resets `togglefit` and `placement` overrides back to `focus_fit_method` and `new_window_placement`.

### Example

Lua:

```lua
hl.config({
    plugin = {
        hyprscrolling = {
            column_width             = 0.5,
            fullscreen_on_one_column = false,
            focus_fit_method         = 0,
            follow_focus             = 1,
            column_widths            = "0.333, 0.5, 0.667, 1.0",
            collapsed_width          = 30,
            focus_history            = true,
            auto_width_rules         = "firefox:0.7, kitty:0.3, code-oss:0.6",
            peek_width               = 120,
            stretch_to_fill          = true,
            fullscreen_screen_sized  = true,
        },
    },
})
```

hyprlang:

```
plugin {
    hyprscrolling {
        column_width = 0.5
        fullscreen_on_one_column = false
        focus_fit_method = 0
        follow_focus = 1
        column_widths = 0.333, 0.5, 0.667, 1.0
        collapsed_width = 30
        focus_history = true
        auto_width_rules = firefox:0.7, kitty:0.3, code-oss:0.6
        peek_width = 120
        stretch_to_fill = true
        fullscreen_screen_sized = true
    }
}
```

---

## Layout Messages

Send commands with the layout message dispatcher: `hl.dsp.layout("<message>")` in Lua, or `layoutmsg, <message>` in hyprlang.

### Focus

| Message | Description |
|---|---|
| `focus l/r/u/d [nowrap]` | Move focus in direction (`t`/`b` are aliases for `u`/`d`). Wraps at the edges when `focus_wrap` is on, unless `nowrap` is given (useful for scroll-wheel binds) |
| `focusback` | Go back in focus history |
| `focusfwd` | Go forward in focus history |

### Window Movement

| Message | Description |
|---|---|
| `movewindowto l/r/u/d` | Move window to adjacent column/stack, keeping its vertical position. Moving past the first/last column gives the window its own column |
| `promote` | Promote window to its own new column |
| `placement column/stack/toggle` | Switch where new windows open (see `new_window_placement`) on all workspaces until the next config reload. Shows a short notification |

### Column Operations

| Message | Params | Description |
|---|---|---|
| `swapcol l/r` | `l` or `r` | Swap current column with its left/right neighbor. Wraps unless followed by `nowrap` |
| `colresize` | `0.5`, `+0.2`, `-0.2`, `+conf`, `-conf`, `all 0.5` | Resize current column width (or all columns). `+conf`/`-conf` cycles through `column_widths` |
| `rowresize` | `0.5`, `+0.1`, `-0.1`, `+conf`, `-conf` | Resize current window height within its column. `+conf`/`-conf` cycles through `window_heights` |
| `movecoltoworkspace` | `1`, `+1`, `-1`, `special`, etc. | Move entire current column to a workspace |
| `togglecollapse` | — | Fold / expand the current column |
| `collapse` | — | Fold the current column |
| `expand` | — | Expand the current column |

### Scrolling

| Message | Params | Description |
|---|---|---|
| `move` | `+col` (or `col`), `-col`, `+200`, `-200` | Scroll layout horizontally by columns or pixels |

### Fit Operations

| Message | Params | Description |
|---|---|---|
| `fit` | `active`, `visible`, `all`, `toend`, `tobeg` | Resize/arrange columns to fit the screen |
| `togglefit` | — | Cycle `focus_fit_method` through center (0) → fit (1) → gap-free center (2) → center … |

### View Modes

| Message | Description |
|---|---|
| `zen` | Show only the focused column (focus mode). Follows focus and new windows; toggle to exit |
| `overview` | Toggle the overview: the workspace zooms out to show every column and window in place. Click a window (or move the highlight with arrows/hjkl/wheel and press Enter/Space) to focus it and zoom back in; Esc, Tab or a click on empty space closes. By finger, flick a window up to close it. Drag a window onto another column to stack it there, or near a column's edge / past the ends to give it its own column. Q or Delete (or the button on the highlighted one) closes a window. Works from fullscreen too: the fullscreen window zooms out with the rest and stays fullscreen behind a floating window you pick (as with a quick Alt+Tab) and only leaves fullscreen for a tiled one; picked again, it covers everything as before. Super with a number or Page Up/Down, Super+L, Super+S, Print, Ctrl+Alt+Delete, Ctrl+Shift+Escape and the volume, brightness and media keys keep their meaning. Right-click a window (or press the Menu key, or hold a finger on it) for: focus, fullscreen, float, move to workspace, close, column width, window height, own column, move column left/right, pin/unpin, collapse/expand |
| `overview pull begin` / `overview pull PX` / `overview pull share S` / `overview release VEL` | The overview under a finger (used by hyprflow's touchscreen gestures): `begin` starts it at rest, `PX` is how far the finger has come up in logical px (the focused window's lower edge stays under it), `share` sets it as a part of the way (0 to 1), and `release` lets go at VEL px/ms (up is positive): it opens past 40 % of the way or with a flick, or falls back |
| `overview pull along S` / `overview pull back PX` / `overview release along VEL` | The same as a share of the way whichever way it goes (a touchpad's swipe opens or closes it); `back` takes the open overview in again with the fingers |
| `scroll begin` / `scroll along PX` / `scroll release VEL` | The columns under the fingers: `PX` is how far they moved from `begin` (right positive), `release` lets go at VEL px/ms; the strip glides on to the nearest place where a column rests, and the focus stays where it is if that window is still wholly shown. `begin` fails where nothing scrolls (everything fits, zen, fullscreen) |
| `overview close` | Close the overview; nothing when it isn't open |
| `reveal` | Bring the focused window fully into view |
| `overview_confirm` | Pick the highlighted window and close the overview |
| `overview switch` / `overview switch prev` | Alt+Tab: open the overview with the most recently used window selected (or step to the next / previous one in that order); releasing Alt switches to it and closes. Tapped (released within 150 ms) it switches without showing anything. Bind it to `ALT + TAB` |
| `pin left` | Pin current column to the left screen edge (stays fixed while scrolling) |
| `pin right` | Pin current column to the right screen edge |
| `unpin` | Remove pin from current column |

---

## Example Keybindings

A full hyprlang example is in [`scrolling.conf`](./scrolling.conf). A starting point in Lua:

```lua
local function lm(msg) return hl.dsp.layout(msg) end

-- Focus movement
hl.bind("SUPER + H", lm("focus l"))
hl.bind("SUPER + L", lm("focus r"))
hl.bind("SUPER + K", lm("focus u"))
hl.bind("SUPER + J", lm("focus d"))

-- Window movement
hl.bind("SUPER + SHIFT + H", lm("movewindowto l"))
hl.bind("SUPER + SHIFT + L", lm("movewindowto r"))
hl.bind("SUPER + SHIFT + K", lm("movewindowto u"))
hl.bind("SUPER + SHIFT + J", lm("movewindowto d"))
hl.bind("SUPER + P", lm("promote"))
hl.bind("SUPER + Y", lm("placement toggle")) -- new windows: own column <-> stack

-- Column resize
hl.bind("SUPER + equal", lm("colresize +0.05"))
hl.bind("SUPER + minus", lm("colresize -0.05"))
hl.bind("SUPER + bracketright", lm("colresize +conf"))
hl.bind("SUPER + bracketleft", lm("colresize -conf"))

-- niri-style mouse wheel: Super+wheel moves through the windows of the column,
-- Super+Shift+wheel moves between columns (no wrap-around at the ends)
hl.bind("SUPER + mouse_down", lm("focus d nowrap"))
hl.bind("SUPER + mouse_up", lm("focus u nowrap"))
hl.bind("SUPER + SHIFT + mouse_down", lm("focus r nowrap"))
hl.bind("SUPER + SHIFT + mouse_up", lm("focus l nowrap"))

-- Fit, zen, overview
hl.bind("SUPER + F", lm("fit active"))
hl.bind("SUPER + T", lm("togglefit"))
hl.bind("SUPER + Z", lm("zen"))
hl.bind("SUPER + Tab", lm("overview"))
```

The same in hyprlang:

```
bind = SUPER, H, layoutmsg, focus l
bind = SUPER, L, layoutmsg, focus r
bind = SUPER, K, layoutmsg, focus u
bind = SUPER, J, layoutmsg, focus d

bind = SUPER SHIFT, H, layoutmsg, movewindowto l
bind = SUPER SHIFT, L, layoutmsg, movewindowto r
bind = SUPER SHIFT, K, layoutmsg, movewindowto u
bind = SUPER SHIFT, J, layoutmsg, movewindowto d
bind = SUPER, P, layoutmsg, promote

bind = SUPER, equal, layoutmsg, colresize +0.05
bind = SUPER, minus, layoutmsg, colresize -0.05
bind = SUPER, bracketright, layoutmsg, colresize +conf
bind = SUPER, bracketleft, layoutmsg, colresize -conf

bind = SUPER, F, layoutmsg, fit active
bind = SUPER, T, layoutmsg, togglefit
bind = SUPER, Z, layoutmsg, zen
bind = SUPER, Tab, layoutmsg, overview
```

---

## Build Systems

Three build systems are included — pick whichever fits your setup. All produce `hyprscrolling.so`.

| File | Command |
|---|---|
| `Makefile` | `make` |
| `CMakeLists.txt` | `cmake -B build && cmake --build build` |
| `meson.build` | `meson setup build && ninja -C build` |

---

## License

BSD-3-Clause for code from upstream hyprscrolling, MIT for this fork's changes. See [LICENSE](./LICENSE).
