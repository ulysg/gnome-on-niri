# AGENTS.md

## Context

This repository (`gnome-on-niri`) makes the **original GNOME Shell top bar** from
`gnome-shell/` appear as a Wayland `wlr-layer-shell` surface on the Niri compositor.

Read [`PLAN.md`](./PLAN.md) first. It contains the architecture, milestones,
constraints, and current status.

Key architecture:

- `gnome-shell/` and `mutter/` are **pristine git submodules** pinned to tag `51.2`.
  Do not modify files inside them.
- Our code lives in the parent repo:
  - `native/`: in-process C GObject-Introspection addon (`libniri-panel.so` +
    `Niri-1.0.typelib`). It captures raw BGRA from the headless Clutter stage,
    owns the Niri layer-shell surfaces, and later handles input.
  - `extension/niri-panel@local/`: tiny GJS extension (hides background, waits
    for startup, starts the native presenter in `niri-panel` mode, and syncs
    the Activities workspace dots with Niri via `niri msg --json event-stream`).
  - `share/gnome-shell/modes/niri-panel.json`: custom GNOME Shell session mode.
  - `bin/gnome-on-niri-panel`: launcher.
  - `scripts/build.sh`: builds the native addon (and optionally the submodules).
- Current milestone: panel rendered on a transparent full-output layer surface,
  exclusive-zone reservation works, live raw capture updates on stage paint,
  pointer and keyboard input are forwarded via Clutter virtual input devices
  (keyboard keysyms are translated from the host XKB keymap), and input region /
  keyboard interactivity switches between panel-only/no keyboard focus normally and
  full-surface/exclusive only while modal/menu grabs are active. Activities workspace
  dots are synced to Niri workspaces per output. The launcher auto-detects all
  Niri outputs (logical size, host scale, output name) and runs the headless shell
  with one virtual monitor per output at an integer render scale >= the host scale.
- GNOME Shell runs headless:
  `gnome-shell --headless --no-x11 --wayland --wayland-display=... --virtual-monitor WxH@60 --mode=niri-panel`.
- The addon connects to the **host** Niri Wayland display via
  `NIRI_PANEL_WAYLAND_DISPLAY` (set by the launcher before GNOME Shell starts its
  own headless Wayland compositor).
- The launcher connects headless GNOME Shell to the **host** session bus through
  a filtered `xdg-dbus-proxy` policy, temporarily sets/restores
  `org.gnome.desktop.interface scaling-factor`, and starts `gsd-rfkill` if needed.
- The extension optionally provides an `org.gnome.SessionManager` shim backed by
  `systemctl`/`loginctl` for Quick Settings power actions, and overrides the lock
  action to run `NIRI_PANEL_LOCK_COMMAND`/a detected locker/`loginctl lock-session`.
- GNOME notifications are enabled via GNOME Shell's own notification helper
  (`org.gnome.Shell.Notifications` → `org.freedesktop.Notifications`), with the
  extension forwarding the visible banner rectangle to the native input region.
- The extension shows GNOME's volume OSD by watching the default Gvc stream and
  brightness OSD by polling `/sys/class/backlight/*/brightness`. The Activities
  button/overview toggle is redirected to `niri msg action toggle-overview`, and
  scrolling on the Activities button is redirected to
  `focus-workspace-up`/`focus-workspace-down`.

## Rules for coding agents

- **Read `PLAN.md` before making changes.**
- **Be as minimal as possible.** Write the smallest code/diff that solves the
  current step. Avoid speculative features, new abstractions, refactors, or new
  dependencies unless strictly required. Prefer extending existing files/functions.
- Do **not** modify `gnome-shell/` or `mutter/` submodules. Keep all changes in the
  parent repository. If a GNOME source change ever becomes unavoidable, keep it as
  a patch in the parent repo, not a submodule edit.
- Do not copy or reimplement the GNOME panel/HUD. Reuse original GNOME Shell code.
- Do not reintroduce PNG/screenshot capture. Use raw premultiplied BGRA via the
  native capture path.
- Keep existing layer-shell behavior working: transparent full-output panel surface,
  separate transparent exclusive-zone reservation surface, panel-only input region
  normally and full-surface input region only while modal/menu grabs are active.
- Keep changes incremental and testable. Prefer one small milestone at a time.
- Keep logs prefixed with `niri-panel:`. Errors should be reported through `GError`
  back to the extension and logged there.
- Follow existing style: GNU-style C formatting in native C; 4-space indentation in
  JS; no unnecessary comments.
- Update `README.md` and/or `PLAN.md` only when behavior or status actually changes.
- Do **not** run `git commit` unless the user explicitly asks. The user prefers to
  review and commit changes themselves.
- Do not modify pinned submodule commits/tags.
- Do not assume root/network/display access. In the container, the host Wayland
  socket and `/dev/dri` may be absent; build/test what is possible and tell the user
  what needs to be run on the host. Ask before installing packages if needed.

## Quick build / run / test

```sh
./scripts/build.sh          # build native addon against installed GNOME/Mutter 51.2
./bin/gnome-on-niri-panel   # run on host Niri (needs host WAYLAND_DISPLAY socket)
```

Host launcher:

```sh
./bin/gnome-on-niri-panel
```

Auto-detection uses `niri msg --json outputs`. Optional overrides:
`NIRI_PANEL_WIDTH`/`NIRI_PANEL_HEIGHT` (logical), `NIRI_PANEL_SCALE`
(render scale), `NIRI_PANEL_OUTPUT`, `NIRI_PANEL_NIRI_BIN`.

Useful checks in the container (no host Wayland socket required):

- build: `./scripts/build.sh`
- script syntax: `bash -n scripts/build.sh bin/gnome-on-niri-panel`
- headless extension smoke test with private `XDG_RUNTIME_DIR` and
  `dbus-run-session`, using `--headless --no-x11 --wayland --mode=niri-panel`.
  Without a host display, `Niri.start()` should fail cleanly with
  “Unable to connect to Wayland display …”, not crash.

Optional from-source build of the pristine submodules (needs full build deps):

```sh
./scripts/build.sh --from-source
```
