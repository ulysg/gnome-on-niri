# gnome-on-niri

Presents the original GNOME Shell top bar as a Wayland layer-shell surface on
[Niri](https://github.com/YaLTeR/niri).

## Current status

- runs GNOME Shell headless with a virtual monitor in a custom `niri-panel` mode;
- hides the desktop background/startup visuals;
- captures raw premultiplied BGRA (no PNG) and updates frames live on stage paint;
- presents a transparent layer-shell surface with pointer input forwarded into
  headless GNOME Shell;
- pointer and keyboard input are forwarded into headless GNOME Shell; keyboard
  keys are translated with the host XKB keymap;
- input region is panel-only normally and full-surface while a menu/modal grab is
  active (so click-outside closes menus);
- reserves the panel height with a separate transparent layer surface using
  `exclusive_zone`;
- auto-detects every Niri output's logical size and scale from
  `niri msg --json outputs` and presents a panel on each output at its own
  integer render scale (HiDPI and fractional host scales are supported by
  rendering at `ceil(scale)` and using `wl_surface` buffer scale; headless
  monitors share the highest render scale);
- shows GNOME's Activities workspace dots synced to Niri workspaces via
  `niri msg --json event-stream`; clicking Activities toggles the Niri overview
  via `niri msg action toggle-overview`, and scrolling on the Activities button
  switches Niri workspaces via `focus-workspace-up`/`focus-workspace-down`;
  GNOME's hover hot corner is disabled so hovering the top-left corner does not
  trigger the overview, hovering another panel button while a menu is open does
  not switch menus, and an open panel menu closes when Niri focuses a window or
  another layer surface takes keyboard focus;
- shows GNOME notifications (banners over Niri apps and the notification list in
  the calendar popup) using GNOME Shell's original notification daemon;
- shows GNOME's volume and brightness OSD when the host volume or backlight
  changes (e.g. from Niri media/brightness key bindings);
- redirects GNOME's screenshot button/UI to Niri's screenshot action
  (`niri msg action screenshot`, overridable with
  `NIRI_PANEL_SCREENSHOT_COMMAND`);
- shows GNOME's original overview Dash at the bottom center while Niri's
  overview is open (fading in and out quickly), including pinned favorites and
  running apps tracked from
  Niri's window list; clicking a running app focuses its Niri window and closes
  the overview, while right-clicking lists all of that app's Niri windows and
  stopped favorites launch normally; the Show Apps button shows GNOME's
  original app grid over the same dark backdrop (with folders, pages, and
  keyboard navigation);
- shows GNOME's search entry and results in the overview using its original
  search UI: application search works out of the box, and file search works
  when a host search provider such as Nautilus is installed and enabled; typing
  starts a search immediately and focuses the entry on the first keystroke, and
  a translucent dark backdrop dims the Niri overview while results are shown;
- bridges the text clipboard between the host Niri session and headless GNOME
  Shell via `wl-paste`/`wl-copy`, so Ctrl+V works in the search entry, folder
  rename, and other shell text fields, and copying from shell UI updates the
  host clipboard;
- when Niri's overview opens, the top bar fades to GNOME's transparent overview
  style and the Activities button becomes selected, matching GNOME Shell's
  overview appearance.

`gnome-shell/` and `mutter/` are pristine submodules pinned to tag **51.2**.
All our code lives in the parent repository.

## Layout

```text
native/       C GObject-Introspection addon (Niri.start/stop/capture_stage)
extension/    tiny GJS extension enabling the presenter in niri-panel mode
share/        niri-panel session mode JSON and example systemd unit
bin/          launcher
scripts/      build helper
```

## Build

Requirements: GLib/GIO, GObject introspection, Wayland client,
Mutter 51.2 development packages (`mutter-clutter-51`, `mutter-cogl-51`,
`mutter-mtk-51`), and `wayland-scanner`. At runtime the launcher also uses
`xdg-dbus-proxy`, `gsd-rfkill`, and systemd's `systemctl`/`loginctl`.

```sh
./scripts/build.sh
```

By default the addon is built against the installed GNOME Shell/Mutter 51.2.
To build the unmodified submodules into `build/prefix` instead:

```sh
./scripts/build.sh --from-source
```

## Run

The launcher must see the host Niri Wayland socket (`WAYLAND_DISPLAY`):

```sh
./bin/gnome-on-niri
```

It queries `niri msg --json outputs` to detect all outputs' logical size, host
scale, and name, then launches headless GNOME Shell with a matching virtual
monitor and buffer scale for each output. If auto-detection is not possible, you
can still set `NIRI_PANEL_WIDTH`, `NIRI_PANEL_HEIGHT` (both logical), and
optionally `NIRI_PANEL_SCALE` (render scale) or `NIRI_PANEL_OUTPUT` manually.

Niri session instances (`niri --session`) own `org.gnome.Shell` for the
xdg-desktop-portal GNOME interfaces. The launcher preloads a small shim so
GNOME Shell can take over that name with `REPLACE_EXISTING` while the panel runs;
Niri reacquires it when the panel exits.

The launcher exposes the host session bus to headless GNOME Shell through a
filtered `xdg-dbus-proxy` policy, so host-integrated services (calendar/EDS,
GNOME Weather, GNOME Clocks, dconf) work without taking over host notification
or session names. It temporarily sets `org.gnome.desktop.interface
scaling-factor` to the render scale and restores it on exit, and starts
`gsd-rfkill` if no `org.gnome.SettingsDaemon.Rfkill` service is running. The
Quick Settings settings button opens GNOME Control Center (`allowSettings` is
enabled in the session mode). Apps launched from the panel are spawned with the
host Wayland display, host session bus, host GSettings configuration, and
`XDG_CURRENT_DESKTOP=GNOME`, so GNOME Settings opens as a normal Niri window.

## Systemd user service

An example user unit is provided at
`share/systemd/user/gnome-on-niri.service`. It assumes the launcher is
installed at `/usr/bin/gnome-on-niri`; for a checkout, adjust `ExecStart`
to the absolute path of `bin/gnome-on-niri` and copy the unit to
`~/.config/systemd/user/`.

The unit restarts on failure and stops with `graphical-session.target`. It only
starts when the systemd user environment contains `WAYLAND_DISPLAY` and
`NIRI_SOCKET`; if Niri does not import them, run
`systemctl --user import-environment WAYLAND_DISPLAY NIRI_SOCKET
XDG_CURRENT_DESKTOP` from the Niri session (or use Niri's systemd integration).

## Current limitations

- Pointer and basic keyboard input work; IME/compose/dead-key and advanced
  keyboard features are not handled yet.
- Live capture is throttled to ~60 Hz and uses Clutter redraw-clip damage
  regions to capture only changed rectangles; only damaged regions are copied
  into the SHM buffers, though each output still keeps a full master image.
- Presents one top-anchored panel on each Niri output; output hotplug,
  resolution, and scale changes are detected and restart the headless shell
  automatically (brief panel interruption).
- Fractional host scales are rendered at the next integer scale factor and
  scaled by the compositor (supersampled rather than fractional-buffer-exact).
- Exclusive-zone height is fixed to the initial panel height.
- Workspace indicator requires the `niri` CLI in `PATH` and `NIRI_SOCKET` in the
  shell environment (`NIRI_PANEL_NIRI_BIN` can override the binary).
- Overview file search depends on a host search provider (for example GNOME
  Files/Nautilus) being installed and enabled in
  `org.gnome.desktop.search-providers`.
- Clipboard sync is text-only and requires `wl-clipboard` (`wl-paste` and
  `wl-copy`) on the host; rich content/images are not bridged.
- Drag-and-drop reordering in the Dash and app grid is disabled (GNOME's DnD
  paths assume the full overview); basic launching, folders, pages, and keyboard
  navigation are supported.
