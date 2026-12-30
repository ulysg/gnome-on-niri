# gnome-on-niri

Presents the original GNOME Shell top bar as a Wayland layer-shell surface on
[Niri](https://github.com/YaLTeR/niri).

## Milestone 0 status

Minimal proof of life:

- runs GNOME Shell headless with a virtual monitor in a custom `niri-panel` mode;
- hides the desktop background/startup visuals;
- captures the top strip once as raw premultiplied BGRA (no PNG);
- presents it on a transparent layer-shell surface with an empty input region
  (click-through, no input forwarding yet);
- reserves the panel height with a separate transparent layer surface using
  `exclusive_zone` (top-anchored, no scaling/multi-output yet).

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

- Input is not forwarded; the surface is click-through.
- Panel is captured once at startup (not live yet).
- Assumes one top-anchored panel at scale 1 and a virtual monitor matching the
  host output size.
- Exclusive-zone height is fixed to the initial panel height.
