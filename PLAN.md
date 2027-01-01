# GNOME Shell Top Bar as a Layer-Shell Surface on Niri — Plan

Status: **milestone 0 + exclusive zone + pointer/live-update + Niri workspace indicator
+ keyboard forwarding + damage-clipped capture + auto output sizing/HiDPI rendering
implemented** (submodules pinned to 51.2; native addon builds against installed GNOME
Shell/Mutter 51.2; panel visible and exclusive on Niri host; pointer and XKB-translated
keyboard input forwarded; Activities workspace dots synced with Niri IPC; live capture
uses Clutter redraw clips instead of full-stage captures; launcher auto-detects focused
Niri output logical size/scale and renders at an integer scale factor with Wayland
buffer scale; host session-bus integration via filtered xdg-dbus-proxy enables
calendar/weather/clocks/dconf and Settings launches; GNOME notifications enabled
with clickable banner input regions; multi-output panels presented on all detected
Niri outputs; output hotplug/resolution/scale changes automatically restart the headless
shell; GNOME's overview Dash is shown at the bottom while Niri's overview is open,
including running apps tracked from Niri's window list, the overview also shows GNOME's
search entry/results (apps plus host remote providers such as Nautilus for files) and
the app grid on the same dim backdrop, with type-to-search focusing the entry on first
input, text clipboard sync between the host and headless shell via wl-clipboard, and
the panel uses GNOME's transparent overview style with the Activities button selected).

Target: GNOME Shell **51.2**, used as a git submodule and kept **unmodified**, with our code
outside it wherever possible. First deliverable is intentionally very small: show the panel
once on Niri, transparent and click-through.

## 1. Constraints

- Reuse the original GNOME panel code from `gnome-shell/` (`js/ui/panel.js`, indicators,
  QuickSettings, DateMenu, theme, St/Clutter widgets).
- Do not copy/reimplement the panel.
- Keep `gnome-shell/` and `mutter/` as **pristine git submodules**; put our changes in the
  parent repository.
- Use the v1 architecture: **one GNOME Shell process running headless**, with the
  layer-shell presenter **inside that process** (raw framebuffer access, no external helper,
  no PNG round-trip).
- Minimal code first; add input/menus/exclusive-zone in later milestones.
- No changes to Niri; use standard `wlr-layer-shell-unstable-v1`.

## 2. Current environment check

- Container is now **Fedora 45 Toolbox**, mostly empty:
  - present: `gcc`, `git`, `pkg-config`, `dnf`, `sudo`
  - missing: `meson`, `ninja`, `gjs`, `gnome-shell`, `wayland-scanner`, all `-devel`
    packages needed to build Mutter/GNOME Shell
- No host runtime devices visible in container yet:
  - `/dev/dri` missing
  - `/run/user/1000/wayland-1` missing
- Host/current GNOME Shell version: **51.2**.
- Existing `./gnome-shell` checkout is `51.1-120-g796d77171` (development, expects Mutter
  API **52**), **not** 51.2. The local repository does contain tag `51.2`
  (`3b1f72337`).
- GNOME Shell tag **51.2** expects Mutter API **51** and `mutter >= 51.0`.
  Mutter tag **51.2** has `libmutter_api_version = '51'`, so the matching pair is:
  - `gnome-shell` tag `51.2`
  - `mutter` tag `51.2`
- Parent directory is not a git repo yet; `gnome-shell` currently has its own `.git`.

## 3. Repository layout

Initialize a Git repository in the project root and make the GNOME sources submodules:

```text
gnome-on-niri/
├── .git/
├── .gitmodules
├── PLAN.md
├── README.md
├── gnome-shell/                 # git submodule, pinned tag 51.2, unmodified
├── mutter/                      # git submodule, pinned tag 51.2, unmodified
├── native/                      # our in-process presenter (C + GObject typelib)
│   ├── niri-presenter.c/.h
│   ├── niri-panel-native.c/.h   # minimal capture helper initially
│   ├── meson.build (or Makefile)
│   └── protocols/               # vendored wlr-layer-shell XML
├── extension/niri-panel@local/  # tiny GJS extension (outside submodule)
│   ├── metadata.json
│   └── extension.js
├── share/gnome-shell/modes/
│   └── niri-panel.json
├── bin/gnome-on-niri            # launcher
├── scripts/build.sh             # configure/build unmodified submodules + addon
└── build/                       # ignored build output / local prefix
```

Migration plan for Git:
1. `git init` in the parent directory.
2. Convert the existing `gnome-shell` clone into a proper submodule pinned at `51.2`
   (preserve history via `.git/modules` or re-add from its existing remote).
3. Add `mutter` as a submodule pinned at `51.2`.
4. Commit only parent-repo files; submodules remain clean checkouts at the pinned tags.

If a source patch inside GNOME becomes unavoidable later, keep it as a patch file under
`patches/` applied to a build copy, not as committed edits in the submodule. The initial
milestones should need **zero patches**.

## 4. How changes stay outside GNOME Shell (while keeping v1 performance)

We still run **one headless GNOME Shell process with in-process raw capture and layer-shell
presentation**, but integrate it as a runtime-loaded addon instead of editing GNOME source:

```text
Niri (host Wayland compositor)
 │
 ├── normal Niri apps (managed by Niri)
 │
 └── built unmodified gnome-shell 51.2 (headless, --mode=niri-panel)
      ├── original GNOME panel JS/widgets/theme (from submodule)
      ├── extension/niri-panel@local (tiny GJS extension from parent repo)
      │    ├── hides desktop background/startup visuals
      │    ├── waits for startup-complete
      │    └── starts the native presenter
      └── native/libniri-panel.so + Niri-1.0.typelib (GObject-Introspection addon)
           ├── connects to host Niri as a layer-shell client
           ├── captures raw BGRA pixels from Clutter stage in-process
           ├── presents transparent wl_shm surface
           ├── injects input via Clutter virtual devices
           └── manages input region/exclusive zone/keyboard interactivity
```

- The addon is loaded by the extension via `import Niri from 'gi://Niri'`; launcher sets
  `GI_TYPELIB_PATH` and `LD_LIBRARY_PATH` (or installs the addon into a local prefix).
- The extension is enabled only in `niri-panel` mode via the mode JSON's
  `enabledExtensions`.
- No files in `gnome-shell/` or `mutter/` are modified.
- No external helper process and no PNG encode/decode; the addon runs inside GNOME Shell,
  so it has direct access to the stage/Clutter and raw pixels.

### Why this hybrid?

It keeps the advantages of v1:
- in-process raw framebuffer access, no PNG, no IPC pixel copies;
- direct layer-shell presentation and direct Clutter virtual input injection;
- minimal moving parts (one shell process).

At the same time it satisfies the repo constraint:
- `gnome-shell` and `mutter` submodules stay pristine;
- all our code is in the parent repo;
- no rebuild of patched sources needed when updating code (only addon rebuild).

### Raw capture path

From the earlier prototype on GNOME Shell 48.8, we know:
- `clutter_stage_paint_to_buffer(stage, rect, scale, data, stride,
  COGL_PIXEL_FORMAT_BGRA_8888_PRE, NULL, CLUTTER_PAINT_FLAG_CLEAR|NO_CURSORS, &error)`
  returns raw transparent BGRA when the background is hidden.
- Test result: 800×600 stage produced 1,920,000 raw bytes; alpha nonzero only on the top
  bar (`y=0..31`), transparent elsewhere. No PNG.
- The addon can call this public Clutter API directly, or later read the stage FBO after
  paint for better damage performance. No Mutter patch is required for milestone 0.

## 5. Minimal milestone 0 (first code)

Goal: **panel visible once on Niri, transparent, click-through; no input**.

Code surface should stay tiny:

1. **`native/niri-panel-native.c` (~80 lines)**
   - Export `Niri.capture_stage(stage, x, y, w, h, scale) -> GLib.Bytes` raw BGRA.
   - Uses public Clutter symbols (`clutter_stage_paint_to_buffer`,
     `clutter_stage_get_capture_final_size`).
   - Or combine into presenter library initially.

2. **`native/niri-presenter.c` (~150–250 lines)**
   - Export a `Niri.Presenter` GObject with `start(stage, panel_actor)` (or one function
     `niri_start(stage, panel_actor)`).
   - Connect to host Niri Wayland display (saved before shell starts).
   - Create one transparent layer-shell surface (`TOP` layer, anchored top/left/right/bottom,
     full output size, `exclusive_zone = -1`) and one SHM buffer.
   - Capture the top strip once (`stage width × panel height`) with raw BGRA, copy to SHM,
     set empty input region, attach and commit.
   - No input forwarding, no exclusive-zone reservation surface, no modal handling, no
     scale/multi-output, no damage tracking yet.
   - Clean shutdown on helper/presenter stop.

3. **`extension/niri-panel@local/extension.js` (~30–50 lines)**
   - Enabled only in `niri-panel` mode.
   - Hide `Main.layoutManager._backgroundGroup` and `_systemBackground`.
   - Wait for `startup-complete`.
   - Call `Niri.start(global.stage, Main.panel)` (or presenter start).
   - Nothing else for milestone 0.

4. **`share/gnome-shell/modes/niri-panel.json` (~30 lines)**
   - Mode flags from section 6; panel layout minimal (`dateMenu` center, `quickSettings`
     right initially).

5. **`bin/gnome-on-niri` + `scripts/build.sh` (~60 lines total)**
   - Build unmodified Mutter 51.2 + GNOME Shell 51.2 into `build/prefix` (or use existing
     prefix), build our native addon + typelib.
   - Launch built gnome-shell with:
     ```sh
     gnome-shell --headless --no-x11 --wayland \
       --wayland-display=gnome-panel-inner \
       --virtual-monitor WxH@60 \
       --mode=niri-panel
     ```
     plus `XDG_DATA_DIRS`, `GI_TYPELIB_PATH`, `LD_LIBRARY_PATH`.
   - Save host `WAYLAND_DISPLAY` and output size via env/args first (`niri msg` optional
     later).

Stop after milestone 0 and inspect the result together before adding input.

## 6. Session mode (`niri-panel.json`)

Initial values:

```json
{
  "hasOverview": false,
  "hasWindows": false,
  "hasWorkspaces": false,
  "hasNotifications": false,
  "hasWmMenus": false,
  "hasRunDialog": false,
  "allowScreencast": false,
  "allowSettings": false,
  "showCalendarEvents": true,
  "showWelcomeDialog": false,
  "isLocked": false,
  "components": [],
  "enabledExtensions": ["niri-panel@local"],
  "stylesheetName": "gnome-shell.css",
  "colorScheme": "prefer-dark",
  "panel": {
    "left": [],
    "center": ["dateMenu"],
    "right": ["quickSettings"]
  },
  "panelStyle": null
}
```

Because submodules stay unmodified, the extension is responsible for hiding the background
and waiting for startup rather than adding mode guards in `layout.js`/`main.js`.

## 7. Later milestones (after milestone 0)

1. **Visible & updating**
   - Capture on panel/menu changes (signals/timer), send frames to layer surface; clear
     stale areas; maybe input still click-through.

2. **Pointer + menus**
   - Addon attaches virtual pointer to headless seat (`Clutter.Seat.create_virtual_device`
     or C equivalent).
   - Layer-shell pointer events → Clutter events, coordinates mapped.
   - Input region: panel rect normally; full surface while modal/popup active; restore
     after close.
   - Test Quick Settings/Calendar click, sliders, outside-click close.

3. **Keyboard + exclusive zone**
   - Keyboard virtual device, XKB keymap/modifiers/keysyms.
   - Keyboard interactivity on-demand/exclusive.
   - Reservation surface for exclusive zone / panel height.
   - Test tiled/maximized/fullscreen behavior.

4. **Polish**
   - Damage-triggered FBO capture/frame callbacks; scale/HiDPI; multi-output; output resize;
     session-bus/service cleanup; systemd/Niri startup; restart; docs/tests.

## 8. Dependencies needed in the container

Currently missing; please install the build dependencies (Fedora 45). If source repos are
enabled, `sudo dnf builddep -y mutter gnome-shell` may cover most; otherwise install:

```sh
sudo dnf install -y \
  meson ninja-build gcc gcc-c++ pkgconf-pkg-config git python3 gettext \
  glib2-devel gobject-introspection-devel girepository-devel \
  gjs gjs-devel \
  wayland-devel wayland-protocols-devel wayland-utils \
  libxkbcommon-devel xkeyboard-config-devel \
  libdrm-devel mesa-libgbm-devel mesa-libEGL-devel mesa-libGLES-devel \
  libinput-devel libudev-devel libgudev-devel libdisplay-info-devel \
  libei-devel libeis-devel lcms2-devel colord-devel graphene-devel \
  libwacom-devel libcanberra-devel libstartup-notification-devel \
  gtk4-devel gtk3-devel \
  libX11-devel libXext-devel libXfixes-devel libXcomposite-devel \
  libXdamage-devel libXrandr-devel libXi-devel \
  gsettings-desktop-schemas-devel gnome-desktop4-devel \
  gcr4-devel libsecret-devel libecal-devel libedataserver-devel \
  libxml2-devel polkit-devel json-glib-devel librsvg2-devel \
  pango-devel cairo-devel gdk-pixbuf2-devel \
  libpipewire-devel systemd-devel atk-bridge-devel \
  glycin-devel sassc
```

Notes:
- `libnm-devel` can be skipped if we configure GNOME Shell with
  `-Dnetworkmanager=false -Dportal_helper=false -Dcamera_monitor=false`.
- We can disable tests/docs/man with `-Dtests=false -Dman=false -Dgtk_doc=false
  -Dextensions_tool=false` to reduce build time/dependencies.
- Some package names may differ slightly in Fedora 45 (e.g. `girepository-devel` vs
  `gobject-introspection-devel`); `dnf` can tell us what is available.
- Runtime for headless software rendering may need Mesa (`mesa-dri-drivers`,
  `mesa-libEGL`, `mesa-libGLES`) if not pulled in; no `/dev/dri` is fine for surfaceless
  rendering, but Niri testing requires host socket/DRM access.

Also needed:
- Permission to initialize the parent Git repo and convert `gnome-shell`/add `mutter` as
  submodules pinned at tag `51.2`.
- Network access to fetch Mutter 51.2 source and vendor `wlr-layer-shell-unstable-v1.xml`.
- For testing against Niri: either bind-mount `/run/user/1000` and `/dev/dri` into the
  container, or run the built launcher on the host. Currently neither is visible in the
  container.

## 9. Questions for validation

1. Confirm the hybrid implementation: **unmodified `gnome-shell`/`mutter` submodules @
   51.2 + parent-repo native GI presenter addon + tiny extension**. This keeps v1's
   in-process raw capture/performance while keeping all changes outside the submodules.
2. Confirm we can initialize the parent Git repo and pin `gnome-shell` and `mutter` to tag
   `51.2` (replacing the current 51.1-120 checkout in the submodule).
3. Please install the dependencies above (or tell me which alternatives you prefer) and
   confirm network/source access.
4. Confirm milestone 0 is only: panel renders once at startup, transparent, click-through,
   no input/exclusive zone/scaling.
5. How should testing reach Niri: bind-mount `/run/user/1000` and `/dev/dri`, or run the
   launcher on the host?
