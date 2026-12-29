# bloodbar

Lightweight Wayland layer-shell bar for niri, written in [Blood](https://github.com/anomalyco/blood) with a small C host (Wayland + Cairo/Pango). Native popups, TOML config with hot reload, no GTK/Qt/Electron.

## Build and run

Requirements:

- [Blood](https://github.com/anomalyco/blood) 0.0.25 (`export PATH="$HOME/.blood/bin:$PATH"`)
- Clang and dev packages: `wayland-client`, `cairo`, `pangocairo`, `pango`, `glib-2.0`, `gobject-2.0`, `harfbuzz`, `dbus-1`, `libpulse`, `libudev`
- niri 26.04 or another compositor with `zwlr_layer_shell_v1`
- CLI tools: `wpctl`, `nmcli`, `brightnessctl`, `curl`, `playerctl`, `niri`, plus optional `rsvg-convert` for SVG tray theme icons (falls back to embedded SNI pixmaps)
- Fonts: `font` should be a Nerd Font family (default `JetBrainsMono Nerd Font Propo`) so bar icons render. `popup_font` can be any installed family with Regular/Bold (default `sans-serif`, resolved by fontconfig to the system sans font such as Noto Sans or Adwaita Sans)

```sh
export PATH="$HOME/.blood/bin:$PATH"
blood pkg lock
blood build
./bloodbar
```

Config lookup: `$BLOODBAR_CONFIG`, then `$XDG_CONFIG_HOME/bloodbar/config.toml` (or `~/.config/bloodbar/config.toml`), then `./config.toml`. The repository `config.toml` is an example, copy it to `~/.config/bloodbar/config.toml`. Only one layer-shell bar should reserve the same screen edge.

## Configuration

`config.toml` is watched with `inotify` and reloaded on save/overwrite (including atomic renames, with 1 s polling only if the watch cannot be set up). Invalid TOML keeps the previous config and logs a parse failure.

- `[bar]`: `position` (`left`/`right`/`top`/`bottom`), `size`, `margin_top/left/right/bottom`, `exclusive`, `layer` (`background`/`bottom`/`top`/`overlay`).
- `[style]`: colors (`background`, `foreground`, `accent`, `muted`, `error`), `font`, `popup_font`, `font_size`, `clock_size`, `clock_line_gap`, `padding` (cell padding fallback, default `5`, set `0` to remove), `drawer_duration_ms`.
- `[popup]`: global popup settings: `background`, `foreground`, `border`, `width`, `gap`, `duration_ms` (`0` disables animation), `scroll_step` (rows per wheel notch for scrollable lists, default `1`, clamped `0..16`, `0` disables scrolling), `open_delay_ms` (hover delay before a popup opens, default `150`, clamped `0..5000`, `0` opens immediately), `click_only` (default `false`; when `true`, popups open only on left click and hover neither opens, pins, nor schedules them; hover drawers still work). Legacy `[style] popup_*` keys still work as fallback.
- `[modules]`: `left`, `center`, `right` lists plus optional `center_before` and `center_after` stacks placed next to the centered group. For vertical bars `left` is the top group, `center` the middle, `right` the bottom, `center_before` sits above `center`, `center_after` below it. For horizontal bars they are left/center/right, `center_before` sits left of `center`, `center_after` right of it.
- `[module]` overrides for any module: `size`, `gap`, `line_gap`, `padding`, `color`. Dotted names work as `[volume.sink]` or `["volume.sink"]`.
- Module actions: `click` (`[volume.sink]`, `[volume.source]`, `[system-icon]`, `[system-expander]`, empty string disables), `scroll = true` + `scroll_step` in percent for `volume.sink`, `volume.source`, `backlight`, and `popup = false` to disable a module popup.
- `[module.popup]`: per-module popup overrides: `width`, `height` (`0` = auto), `rows`, `scroll_step`, `background`, `foreground`, `border`, `click_only` (overrides `[popup] click_only` for that popup). Works for `network`, `notifications`, `volume.sink`, `volume.source`, `backlight`, `date`, `weather`, `tray-expander`. Audio uses the style of the opening volume module.
- `[weather]`: `location` (city for Open-Meteo geocoding, empty = auto by IP via `ip-api.com`), `update_interval` in seconds (default `900`, `60..86400`). Data comes from Open-Meteo Forecast API (no key), fetched in the background with `curl`.
- `[tray]`: `show_passive` (default `false`, alias `show_passive_items`).
- `[actions]`: legacy fallbacks `volume_click`, `system_click` for module `click`.

## Modules

| Module | Behavior |
|---|---|
| `workspaces` | niri workspaces via IPC (`$NIRI_SOCKET`), click focuses workspace, workspaces without windows are dimmed |
| `clock` | Time, vertical `HH`/`MM`, horizontal `HH:MM` |
| `date` | Date, hover opens month calendar with weekday grid, accent weekends/today, month arrows and height fit to week count, `[date] popup = false` disables |
| `weather` | Open-Meteo icon + temperature, hover popup with current conditions, feels-like, humidity, wind (m/s), rain chance, pressure, sunrise/sunset and 5-day forecast |
| `media` | Now playing via `playerctl`: in horizontal bars shows status icon and `Title - Artist`, in vertical bars only play/pause icon (hidden when no player). Left click toggles play/pause, right click plays next track, mouse wheel switches tracks in both orientations (accumulates `scroll_step` units per track, default 5). Popup shows player, title, artist, album and previous/play-pause/next controls. Updates from MPRIS D-Bus signals with a 10 s fallback poll |
| `tray-expander` | Hover drawer with StatusNotifierItem icons (up to 8). Horizontal arrow sits before icons and moves with the drawer. Click activates item or opens DBusMenu (submenus, Back), menu header shows SNI app `Title`/`Id` |
| `network` | Wi-Fi/Ethernet/off via `nmcli`, hover/click opens fixed 9-row Wi-Fi popup with scroll, refresh action and click-to-connect |
| `system-expander` | Hover drawer with `cpu`, `memory`, `temperature`. Horizontal right-block keeps header fixed and expands children left. Header click runs `[system-expander] click` (fallback `[system-icon] click`/`system_click`), child icons ignore click |
| `system` / `cpu` / `memory` / `temperature` | Always-visible metrics from `/proc` and `/sys/class/thermal` |
| `system-icon` | Terminal icon, click runs `[system-icon] click` (default `alacritty -e btop`) |
| `backlight` | Brightness from `/sys/class/backlight/*` with udev updates, hover/click opens slider popup, optional wheel control via `scroll = true` |
| `volume.sink` / `volume.source` | Volume/mute via `wpctl`, hover opens audio popup, click runs `click` (default `pavucontrol`), right click toggles mute, optional `scroll_step` wheel control |
| `battery` | Charge/status from `/sys/class/power_supply/BAT*` |
| `language` | niri keyboard layout (`US`/`RU`), click switches next layout |
| `notifications` | Bell, universal `org.freedesktop.Notifications` daemon if name is free, otherwise session-bus monitor for standard `Notify` calls (works with mako/dunst/swaync/etc.). Persistent list in `~/.local/state/bloodbar/notifications.bin`, per-item `×`, `Clear all`, scrollable rows with app icon, app name, cleaned single-line summary/body |

Vertical bars render two-line metric cells (value above icon), horizontal bars render value and icon inline. Popup surface namespace is `bloodbar-popup` (bar is `bloodbar`), popups request blur via `ext-background-effect-v1` over the visible content rect. Hover/click opens popups, leaving popup/bar closes them after a short grace period. Clicking a tray icon closes an open tray menu first.

## Project layout

- `main.blood`: event loop, timers, hot reload, animations
- `config.blood`, `config_tests.blood`: config parsing and tests
- `modules.blood`, `modules_tests.blood`: data collection/parsers and tests
- `ui.blood`, `wayland.blood`: layout, drawing, input, FFI bindings
- `c/bar.c`: Wayland layer-shell, SHM, Cairo/Pango, pointer events
- `c/tray.c`: StatusNotifierWatcher/Host, SNI icons, DBusMenu
- `c/notif.c`: built-in notification daemon and session-bus monitor
- `packaging/bloodbar.service`: example systemd user unit for `~/.local/bin/bloodbar`

## Known limitations

- No keyboard input in popups (no Wi-Fi password entry, Escape does not close).
- External notification daemon history from before bloodbar started is not imported, only notifications seen after start (plus saved `notifications.bin`) are shown.
- Weather uses Open-Meteo only (no MET Norway fallback), metric units only, no hourly forecast or location map, auto-location uses `ip-api.com`.
- Tray menus support DBusMenu/Back, no arbitrary `exec` modules.
- Multi-monitor positioning uses one logical screen size, fractional scaling is untested.
- No rounded corners/shadows by design, styles live in TOML only.
- No installer or autostart is enabled automatically. Install the binary to `~/.local/bin/bloodbar`, copy `packaging/bloodbar.service` to `~/.config/systemd/user/bloodbar.service` and enable it manually.
