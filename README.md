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
  `exclusive_zone` (top-anchored, no scaling/multi-output yet);
- shows GNOME's Activities workspace dots synced to Niri workspaces via
  `niri msg --json event-stream`.

`gnome-shell/` and `mutter/` are pristine submodules pinned to tag **51.2**.
All our code lives in the parent repository.

## Layout

```text
native/       C GObject-Introspection addon (Niri.start/stop/capture_stage)
extension/    tiny GJS extension enabling the presenter in niri-panel mode
share/        niri-panel session mode JSON
bin/          launcher
scripts/      build helper
```

## Build

Requirements: GLib/GIO, GObject introspection, Wayland client,
Mutter 51.2 development packages (`mutter-clutter-51`, `mutter-cogl-51`,
`mutter-mtk-51`), and `wayland-scanner`.

```sh
./scripts/build.sh
```

By default the addon is built against the installed GNOME Shell/Mutter 51.2.
To build the unmodified submodules into `build/prefix` instead:

```sh
./scripts/build.sh --from-source
```

## Run

The launcher must see the host Niri Wayland socket (`WAYLAND_DISPLAY`) and
needs to know the output size:

```sh
NIRI_PANEL_WIDTH=1920 NIRI_PANEL_HEIGHT=1080 ./bin/gnome-on-niri-panel
```

It runs `gnome-shell` headless in a private session bus by default
(`NIRI_PANEL_SHARED_BUS=1` to use the current session bus).

## Current limitations

- Pointer and basic keyboard input work; IME/compose/dead-key and advanced
  keyboard features are not handled yet.
- Live capture is throttled to ~30 Hz and uses Clutter redraw-clip damage
  regions to capture only changed rectangles; the full SHM buffer is still
  uploaded from a master image each commit.
- Assumes one top-anchored panel at scale 1 and a virtual monitor matching the
  host output size.
- Exclusive-zone height is fixed to the initial panel height.
- Workspace indicator requires the `niri` CLI in `PATH` and `NIRI_SOCKET` in the
  shell environment (`NIRI_PANEL_NIRI_BIN` can override the binary).
