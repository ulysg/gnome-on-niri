import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Niri from 'gi://Niri';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as Panel from 'resource:///org/gnome/shell/ui/panel.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import * as SystemActions from 'resource:///org/gnome/shell/misc/systemActions.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

function restoreHostEnv() {
    const waylandDisplay = GLib.getenv('NIRI_PANEL_WAYLAND_DISPLAY');
    if (waylandDisplay)
        GLib.setenv('WAYLAND_DISPLAY', waylandDisplay, true);

    const dbusAddress = GLib.getenv('NIRI_PANEL_HOST_DBUS_SESSION_BUS_ADDRESS');
    if (dbusAddress)
        GLib.setenv('DBUS_SESSION_BUS_ADDRESS', dbusAddress, true);

    GLib.setenv('XDG_CURRENT_DESKTOP', 'GNOME', true);
}

const SESSION_MANAGER_XML = `
<node>
  <interface name="org.gnome.SessionManager">
    <method name="Setenv">
      <arg type="s" direction="in"/>
      <arg type="s" direction="in"/>
    </method>
    <method name="Logout">
      <arg type="u" direction="in"/>
    </method>
    <method name="Shutdown"/>
    <method name="Reboot"/>
    <method name="Suspend"/>
    <method name="CanShutdown">
      <arg type="u" direction="out"/>
    </method>
    <method name="CanReboot">
      <arg type="u" direction="out"/>
    </method>
    <method name="CanSuspend">
      <arg type="u" direction="out"/>
    </method>
    <method name="IsInhibited">
      <arg type="u" direction="in"/>
      <arg type="b" direction="out"/>
    </method>
    <property name="SessionIsActive" type="b" access="read"/>
  </interface>
</node>`;

function systemdAvailable() {
    return GLib.find_program_in_path('systemctl') !== null &&
        GLib.file_test('/run/systemd/system', GLib.FileTest.EXISTS);
}

function suspendAvailable() {
    try {
        const [ok, contents] = GLib.file_get_contents('/sys/power/state');
        if (!ok)
            return false;
        return new TextDecoder().decode(contents).split(/\s+/).includes('mem');
    } catch {
        return false;
    }
}

function spawnHostCommand(argv) {
    try {
        const launcher = new Gio.SubprocessLauncher({
            flags: Gio.SubprocessFlags.STDOUT_SILENCE |
                   Gio.SubprocessFlags.STDERR_SILENCE,
        });
        launcher.spawnv(argv);
    } catch (e) {
        logError(e, `niri-panel: failed to run ${argv.join(' ')}`);
    }
}

function lockSession() {
    let command = GLib.getenv('NIRI_PANEL_LOCK_COMMAND');
    if (!command) {
        if (GLib.find_program_in_path('swaylock'))
            command = 'swaylock -f';
        else if (GLib.find_program_in_path('gtklock'))
            command = 'gtklock';
        else if (GLib.find_program_in_path('hyprlock'))
            command = 'hyprlock';
        else
            command = 'loginctl lock-session';
    }

    try {
        GLib.spawn_command_line_async(command);
    } catch (e) {
        logError(e, `niri-panel: failed to lock screen with '${command}'`);
    }
}

function logoutSession() {
    const sessionId = GLib.getenv('XDG_SESSION_ID');
    if (sessionId && /^[A-Za-z0-9._-]+$/.test(sessionId)) {
        spawnHostCommand(['loginctl', 'terminate-session', sessionId]);
        return;
    }

    const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
    spawnHostCommand([niriBin, 'msg', 'action', 'quit', '--skip-confirmation']);
}

class SessionManagerShim {
    get SessionIsActive() {
        return true;
    }

    Setenv(_name, _value) {
    }

    Logout(_flags) {
        logoutSession();
    }

    Shutdown() {
        if (systemdAvailable())
            spawnHostCommand(['systemctl', 'poweroff']);
    }

    Reboot() {
        if (systemdAvailable())
            spawnHostCommand(['systemctl', 'reboot']);
    }

    Suspend() {
        if (systemdAvailable() && suspendAvailable())
            spawnHostCommand(['systemctl', 'suspend']);
    }

    CanShutdown() {
        return systemdAvailable() ? 3 : 0;
    }

    CanReboot() {
        return systemdAvailable() ? 3 : 0;
    }

    CanSuspend() {
        return systemdAvailable() && suspendAvailable() ? 3 : 0;
    }

    IsInhibited(_flags) {
        return false;
    }
}

export default class NiriPanelExtension extends Extension {
    enable() {
        restoreHostEnv();
        this._hostBus = null;
        this._sessionManagerExport = null;
        this._systemActions = null;
        this._messageTray = null;
        this._bannerBin = null;
        this._bannerActor = null;
        this._bannerSignalIds = [];
        this._bannerActorSignalIds = [];
        this._bannerRectKey = null;
        this._volumeOutput = null;
        this._volumeControl = null;
        this._volumeControlSignalIds = [];
        this._volumeStream = null;
        this._volumeStreamSignalIds = [];
        this._volumeLast = null;
        this._volumeReady = false;
        this._volumeReadyId = 0;
        this._volumeRetryId = 0;
        this._volumeRetryCount = 0;
        this._backlights = [];
        this._brightnessTimerId = 0;
        this._overview = null;
        this._originalOverviewToggle = null;
        this._originalUpdateHotCorners = null;
        this._originalCheckHoveredMenu = null;
        this._activitiesScrollIds = [];
        this._panels = [];
        this._extraPanels = [];
        this._keyboardIndicators = [];
        this._originalCloseQuickSettings = null;
        this._originalCloseCalendar = null;
        this._outputs = this._parsePanelOutputs();
        this._workspaceScrollLocked = false;
        this._workspaceScrollCooldownId = 0;
        this._workspaceScrollAccum = 0;
        this._setupSessionManager();
        this._setupSystemActions();
        this._setupNotificationInput();
        this._setupVolumeOSD();
        this._setupBrightnessOSD();
        this._setupOverview();
        this._disableHotCorners();
        this._disableMenuHoverSwitch();
        this._setupPanels();
        this._setupWorkspaceScroll();
        this._started = false;
        this._hidden = [];
        this._startupId = 0;
        this._timerId = 0;
        this._niriProc = null;
        this._niriStdout = null;
        this._niriCancellable = null;
        this._niriWorkspaces = [];
        this._niriFocusedId = null;

        this._hideShellBackground();
        this._startNiriWorkspaceWatcher();

        this._startupId = Main.layoutManager.connect('startup-complete', () => {
            this._start();
        });

        if (!Main.layoutManager._startingUp) {
            GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
                this._start();
                return GLib.SOURCE_REMOVE;
            });
        } else {
            // Fallback in case startup-complete was already emitted or missed.
            this._timerId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 2000, () => {
                this._timerId = 0;
                this._start();
                return GLib.SOURCE_REMOVE;
            });
        }
    }

    _setupSessionManager() {
        const address = GLib.getenv('NIRI_PANEL_HOST_DBUS_SESSION_BUS_ADDRESS');
        if (!address)
            return;

        try {
            this._hostBus = Gio.DBusConnection.new_for_address_sync(
                address,
                Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
                null, null);
        } catch (e) {
            logError(e, 'niri-panel: failed to connect to host session bus');
            return;
        }

        const shim = new SessionManagerShim();
        this._sessionManagerExport =
            Gio.DBusExportedObject.wrapJSObject(SESSION_MANAGER_XML, shim);
        this._sessionManagerExport.export(
            this._hostBus, '/org/gnome/SessionManager');

        let ownerResult = 0;
        try {
            const reply = this._hostBus.call_sync(
                'org.freedesktop.DBus',
                '/org/freedesktop/DBus',
                'org.freedesktop.DBus',
                'RequestName',
                new GLib.Variant('(su)', ['org.gnome.SessionManager', 0]),
                null,
                Gio.DBusCallFlags.NONE,
                -1,
                null);
            ownerResult = reply.get_child_value(0).get_uint32();
        } catch (e) {
            logError(e, 'niri-panel: failed to own org.gnome.SessionManager');
        }

        if (ownerResult !== 1 && ownerResult !== 4) {
            this._sessionManagerExport.unexport();
            this._sessionManagerExport = null;
            this._hostBus.close_sync(null);
            this._hostBus = null;
        }
    }

    _setupSystemActions() {
        const actions = SystemActions.getDefault();
        this._systemActions = actions;
        this._originalUpdateLockScreen = actions._updateLockScreen;
        this._originalActivateLockScreen = actions.activateLockScreen;

        actions._updateLockScreen = function () {
            const showLock =
                !Main.sessionMode.isLocked && !Main.sessionMode.isGreeter;
            const allowLockScreen =
                !this._lockdownSettings.get_boolean('disable-lock-screen');
            this._actions.get('lock-screen').available =
                showLock && allowLockScreen;
            this.notify('can-lock-screen');
        };
        actions.activateLockScreen = () => {
            Main.panel?.closeQuickSettings();
            lockSession();
        };
        actions._updateLockScreen();
        actions.forceUpdate();
    }

    _setupOverview() {
        this._overview = Main.overview;
        this._originalOverviewToggle = Main.overview.toggle;
        Main.overview.toggle = () => {
            const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
            Niri.clear_keyboard_focus();
            spawnHostCommand([niriBin, 'msg', 'action', 'toggle-overview']);
        };
    }

    _disableHotCorners() {
        const layoutManager = Main.layoutManager;
        this._originalUpdateHotCorners = layoutManager._updateHotCorners;
        layoutManager._updateHotCorners = () => {
            layoutManager._destroyHotCorners();
        };
        layoutManager._destroyHotCorners();
    }

    _disableMenuHoverSwitch() {
        const proto = PopupMenu.PopupMenuManager.prototype;
        this._originalCheckHoveredMenu = proto._checkHoveredMenu;
        proto._checkHoveredMenu = () => {};
    }

    _parsePanelOutputs() {
        const raw = GLib.getenv('NIRI_PANEL_OUTPUTS') ?? '';
        const outputs = [];
        for (const line of raw.split('\n')) {
            if (!line)
                continue;
            const [name, width, height, renderScale, hostScale] =
                line.split(';');
            const w = Number(width);
            const h = Number(height);
            const rs = Number(renderScale);
            const hs = Number(hostScale);
            if (!Number.isFinite(w) || !Number.isFinite(h) ||
                !Number.isFinite(rs) || !Number.isFinite(hs))
                continue;
            outputs.push({
                name: name ?? '',
                width: w,
                height: h,
                renderScale: Math.max(1, Math.round(rs)),
                hostScale: hs,
            });
        }
        return outputs;
    }

    _outputForMonitor(monitor) {
        if (this._outputs.length === 0 || !monitor)
            return null;

        const monitorManager = global.backend.get_monitor_manager();
        for (const logicalMonitor of monitorManager.get_logical_monitors()) {
            if (logicalMonitor.get_number() !== monitor.index)
                continue;
            for (const metaMonitor of logicalMonitor.get_monitors()) {
                const serial = metaMonitor.get_serial();
                if (!serial || !/^0x[0-9a-f]+$/i.test(serial))
                    continue;
                const index = parseInt(serial, 16);
                if (this._outputs[index])
                    return this._outputs[index];
            }
        }

        return this._outputs.find(o =>
            o.width === monitor.width && o.height === monitor.height) ??
            this._outputs[monitor.index] ??
            this._outputs[0];
    }

    _setupPanels() {
        const layoutManager = Main.layoutManager;
        const monitors = layoutManager.monitors;

        this._panels = [];
        this._extraPanels = [];
        this._keyboardIndicators = [];

        for (const monitor of monitors) {
            const isPrimary = monitor.index === layoutManager.primaryIndex;
            let panel = isPrimary ? Main.panel : null;

            if (!panel) {
                panel = new Panel.Panel();
                layoutManager.panelBox.remove_child(panel);
                layoutManager.addChrome(panel, {
                    affectsStruts: false,
                    trackFullscreen: false,
                });
                panel.set_position(monitor.x, monitor.y);
                panel.set_size(monitor.width, -1);
                this._extraPanels.push(panel);
            }

            const indicator = panel.statusArea.keyboard ?? null;
            if (indicator) {
                indicator.hide();
                this._keyboardIndicators.push(indicator);
            }

            this._panels.push({
                panel,
                monitor,
                output: this._outputForMonitor(monitor),
                workspaceInitialized: false,
            });
        }

        if (this._panels.length === 0) {
            const panel = Main.panel;
            const indicator = panel.statusArea.keyboard ?? null;
            if (indicator) {
                indicator.hide();
                this._keyboardIndicators.push(indicator);
            }
            this._panels.push({
                panel,
                monitor: layoutManager.primaryMonitor,
                output: this._outputs[0] ?? null,
                workspaceInitialized: false,
            });
        }

        this._originalCloseQuickSettings = Main.panel.closeQuickSettings;
        this._originalCloseCalendar = Main.panel.closeCalendar;
        Main.panel.closeQuickSettings = () => {
            for (const entry of this._panels) {
                if (entry.panel === Main.panel)
                    this._originalCloseQuickSettings.call(entry.panel);
                else
                    entry.panel.closeQuickSettings();
            }
        };
        Main.panel.closeCalendar = () => {
            for (const entry of this._panels) {
                if (entry.panel === Main.panel)
                    this._originalCloseCalendar.call(entry.panel);
                else
                    entry.panel.closeCalendar();
            }
        };
    }

    _setupWorkspaceScroll() {
        this._activitiesScrollIds = [];
        for (const entry of this._panels) {
            const activities = entry.panel.statusArea.activities;
            if (!activities)
                continue;
            const id = activities.connect('scroll-event',
                (_actor, event) => this._handleWorkspaceScroll(event));
            this._activitiesScrollIds.push([activities, id]);
        }
    }

    _handleWorkspaceScroll(event) {
        if (event.type() !== Clutter.EventType.SCROLL)
            return Clutter.EVENT_PROPAGATE;

        const direction = event.get_scroll_direction();
        let action = null;
        if (direction === Clutter.ScrollDirection.UP ||
            direction === Clutter.ScrollDirection.LEFT) {
            action = 'focus-workspace-up';
        } else if (direction === Clutter.ScrollDirection.DOWN ||
                   direction === Clutter.ScrollDirection.RIGHT) {
            action = 'focus-workspace-down';
        } else if (direction === Clutter.ScrollDirection.SMOOTH) {
            const [dx, dy] = event.get_scroll_delta();
            const delta = Math.abs(dy) >= Math.abs(dx) ? dy : dx;
            this._workspaceScrollAccum += delta;
            if (Math.abs(this._workspaceScrollAccum) < 10)
                return Clutter.EVENT_STOP;
            action = this._workspaceScrollAccum > 0
                ? 'focus-workspace-down'
                : 'focus-workspace-up';
            this._workspaceScrollAccum = 0;
        } else {
            return Clutter.EVENT_PROPAGATE;
        }

        if (this._workspaceScrollLocked)
            return Clutter.EVENT_STOP;

        this._workspaceScrollLocked = true;
        this._workspaceScrollCooldownId = GLib.timeout_add_once(
            GLib.PRIORITY_DEFAULT, 150, () => {
                this._workspaceScrollLocked = false;
                this._workspaceScrollCooldownId = 0;
            });

        const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
        spawnHostCommand([niriBin, 'msg', 'action', action]);
        return Clutter.EVENT_STOP;
    }

    _closeActiveMenus() {
        for (const entry of this._panels)
            entry.panel?.menuManager?.activeMenu?.close();
    }

    _setupVolumeOSD() {
        if (this._volumeControl)
            return true;

        const indicator = Main.panel?.statusArea?.quickSettings?._volumeOutput;
        const control = indicator?._control;
        if (!control) {
            if (this._volumeRetryCount++ < 50 && !this._volumeRetryId) {
                this._volumeRetryId = GLib.timeout_add(
                    GLib.PRIORITY_DEFAULT, 100, () => {
                        this._volumeRetryId = 0;
                        this._setupVolumeOSD();
                        return GLib.SOURCE_REMOVE;
                    });
            }
            return false;
        }

        this._volumeOutput = indicator;
        this._volumeControl = control;

        const sync = () => this._syncVolumeStream();
        this._volumeControlSignalIds.push(
            [control, control.connect('default-sink-changed', sync)],
            [control, control.connect('state-changed', sync)]);

        this._syncVolumeStream();

        this._volumeReady = false;
        this._volumeReadyId = GLib.timeout_add(
            GLib.PRIORITY_DEFAULT, 750, () => {
                this._volumeReady = true;
                this._volumeReadyId = 0;
                return GLib.SOURCE_REMOVE;
            });
        return true;
    }

    _clearVolumeStream() {
        for (const [obj, id] of this._volumeStreamSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Stream may already be disposed.
            }
        }
        this._volumeStreamSignalIds = [];
        this._volumeStream = null;
        this._volumeLast = null;
    }

    _syncVolumeStream() {
        const stream = this._volumeControl?.get_default_sink() ?? null;
        if (stream === this._volumeStream)
            return;

        this._clearVolumeStream();
        if (!stream)
            return;

        this._volumeStream = stream;
        this._volumeLast = {
            volume: stream.volume,
            muted: stream.is_muted,
        };
        const onChanged = () => this._onVolumeStreamChanged();
        this._volumeStreamSignalIds.push(
            [stream, stream.connect('notify::volume', onChanged)],
            [stream, stream.connect('notify::is-muted', onChanged)]);
    }

    _onVolumeStreamChanged() {
        const stream = this._volumeStream;
        if (!stream)
            return;

        const volume = stream.volume;
        const muted = stream.is_muted;
        if (this._volumeLast &&
            this._volumeLast.volume === volume &&
            this._volumeLast.muted === muted)
            return;

        this._volumeLast = {volume, muted};
        if (!this._volumeReady ||
            this._volumeOutput?._output?._inDrag ||
            !this._volumeOutput?._output?.stream)
            return;

        this._volumeOutput._output.showOSD();
    }

    _readSysfsNumber(path) {
        try {
            const [, contents] = GLib.file_get_contents(path);
            const value = parseInt(new TextDecoder().decode(contents).trim(), 10);
            return Number.isNaN(value) ? null : value;
        } catch {
            return null;
        }
    }

    _setupBrightnessOSD() {
        this._backlights = [];

        try {
            const dir = Gio.File.new_for_path('/sys/class/backlight');
            const enumerator = dir.enumerate_children(
                'standard::name', Gio.FileQueryInfoFlags.NONE, null);
            let info;
            while ((info = enumerator.next_file(null)) !== null) {
                const base = `/sys/class/backlight/${info.get_name()}`;
                const max = this._readSysfsNumber(`${base}/max_brightness`);
                const current = this._readSysfsNumber(`${base}/brightness`);
                if (max > 0 && current !== null) {
                    this._backlights.push({
                        path: `${base}/brightness`,
                        max,
                        last: current,
                    });
                }
            }
            enumerator.close(null);
        } catch {
            return;
        }

        if (this._backlights.length === 0)
            return;

        this._brightnessTimerId = GLib.timeout_add(
            GLib.PRIORITY_DEFAULT, 250, () => {
                let level = null;
                for (const backlight of this._backlights) {
                    const current = this._readSysfsNumber(backlight.path);
                    if (current === null || current === backlight.last)
                        continue;
                    backlight.last = current;
                    level = Math.clamp(current / backlight.max, 0, 1);
                }

                if (level !== null) {
                    Main.osdWindowManager.showAll(
                        Gio.Icon.new_for_string('display-brightness-symbolic'),
                        null, level, 1.0);
                }
                return GLib.SOURCE_CONTINUE;
            });
    }

    _setupNotificationInput() {
        const tray = Main.messageTray;
        if (!tray || !tray._bannerBin)
            return;

        this._messageTray = tray;
        this._bannerBin = tray._bannerBin;

        const update = () => this._updateNotificationInput();
        const signals = [
            [tray, 'notify::visible'],
            [this._bannerBin, 'notify::allocation'],
            [this._bannerBin, 'notify::position'],
            [this._bannerBin, 'notify::size'],
            [this._bannerBin, 'notify::mapped'],
            [this._bannerBin, 'notify::visible'],
            [this._bannerBin, 'notify::opacity'],
            [this._bannerBin, 'notify::scale-x'],
            [this._bannerBin, 'notify::scale-y'],
        ];
        for (const [obj, signal] of signals)
            this._bannerSignalIds.push([obj, obj.connect(signal, update)]);

        this._updateNotificationInput();
    }

    _disconnectBannerActor() {
        for (const [obj, id] of this._bannerActorSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Banner actor may already be destroyed.
            }
        }
        this._bannerActorSignalIds = [];
        this._bannerActor = null;
    }

    _setNotificationInputRect(rect) {
        const key = rect ? rect.join(',') : '0,0,0,0';
        if (this._bannerRectKey === key)
            return;

        this._bannerRectKey = key;
        if (rect)
            Niri.set_input_rect(rect[0], rect[1], rect[2], rect[3]);
        else
            Niri.set_input_rect(0, 0, 0, 0);
    }

    _updateNotificationInput() {
        const tray = this._messageTray;
        const bin = this._bannerBin;
        if (!tray || !bin)
            return;

        const banner = tray._banner ?? null;
        if (banner !== this._bannerActor) {
            this._disconnectBannerActor();
            if (banner) {
                this._bannerActor = banner;
                const update = () => this._updateNotificationInput();
                const signals = [
                    'notify::allocation',
                    'notify::position',
                    'notify::size',
                    'notify::mapped',
                    'notify::visible',
                    'notify::scale-x',
                    'notify::scale-y',
                ];
                for (const signal of signals) {
                    this._bannerActorSignalIds.push(
                        [banner, banner.connect(signal, update)]);
                }
                this._bannerActorSignalIds.push([banner, banner.connect('destroy', () => {
                    if (this._bannerActor === banner) {
                        this._bannerActor = null;
                        this._bannerActorSignalIds = [];
                        this._setNotificationInputRect(null);
                    }
                })]);
            }
        }

        if (!banner || !tray.visible || !banner.mapped || bin.opacity <= 0) {
            this._setNotificationInputRect(null);
            return;
        }

        const [x, y] = banner.get_transformed_position();
        const [width, height] = banner.get_transformed_size();
        if (!Number.isFinite(x) || !Number.isFinite(y) ||
            !Number.isFinite(width) || !Number.isFinite(height) ||
            width <= 0 || height <= 0) {
            this._setNotificationInputRect(null);
            return;
        }

        this._setNotificationInputRect([
            Math.round(x), Math.round(y),
            Math.ceil(width), Math.ceil(height),
        ]);
    }

    _hideShellBackground() {
        const layoutManager = Main.layoutManager;
        for (const actor of [layoutManager._backgroundGroup, layoutManager._systemBackground]) {
            if (!actor)
                continue;
            if (actor.visible) {
                actor.hide();
                if (!this._hidden.includes(actor))
                    this._hidden.push(actor);
            }
        }
    }

    _startNiriWorkspaceWatcher() {
        const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
        const launcher = new Gio.SubprocessLauncher({
            flags: Gio.SubprocessFlags.STDOUT_PIPE |
                   Gio.SubprocessFlags.STDERR_SILENCE,
        });

        try {
            this._niriProc = launcher.spawnv([niriBin, 'msg', '--json', 'event-stream']);
        } catch (e) {
            logError(e, 'niri-panel: failed to start niri workspace watcher');
            for (const entry of this._panels)
                this._updateWorkspaceIndicator(entry, 1, 0);
            return;
        }

        this._niriCancellable = new Gio.Cancellable();
        this._niriStdout = new Gio.DataInputStream({
            base_stream: this._niriProc.get_stdout_pipe(),
        });
        log('niri-panel: listening for niri workspace events');
        this._readNiriEvent();
    }

    _readNiriEvent() {
        if (!this._niriStdout || !this._niriCancellable)
            return;

        this._niriStdout.read_line_async(GLib.PRIORITY_DEFAULT, this._niriCancellable,
            (stream, res) => {
                if (!this._niriStdout || this._niriCancellable?.is_cancelled())
                    return;

                let line;
                try {
                    [line] = stream.read_line_finish_utf8(res);
                } catch (e) {
                    if (e.matches && e.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                        return;
                    logError(e, 'niri-panel: failed to read niri workspace event');
                    return;
                }

                if (line === null || line === undefined) {
                    log('niri-panel: niri workspace event stream closed');
                    return;
                }

                this._handleNiriEvent(line);
                this._readNiriEvent();
            });
    }

    _handleNiriEvent(line) {
        let event;
        try {
            event = JSON.parse(line);
        } catch (e) {
            log(`niri-panel: invalid niri event: ${e.message}`);
            return;
        }

        if (event.WorkspacesChanged) {
            this._niriWorkspaces = event.WorkspacesChanged.workspaces ?? [];
            this._niriFocusedId =
                this._niriWorkspaces.find(w => w.is_focused)?.id ?? null;
            this._applyNiriWorkspaces();
        } else if (event.WorkspaceActivated) {
            const {id, focused} = event.WorkspaceActivated;
            const workspace = this._niriWorkspaces.find(w => w.id === id);
            if (workspace) {
                for (const other of this._niriWorkspaces) {
                    if (other.output === workspace.output)
                        other.is_active = other.id === id;
                    if (focused)
                        other.is_focused = other.id === id;
                }
            }
            if (focused)
                this._niriFocusedId = id;
            this._applyNiriWorkspaces();
        } else if (event.WindowFocusChanged) {
            const id = event.WindowFocusChanged.id;
            if (id !== null && id !== undefined)
                this._closeActiveMenus();
        } else if (event.OverviewOpenedOrClosed) {
            if (event.OverviewOpenedOrClosed.is_open) {
                this._closeActiveMenus();
                Niri.clear_keyboard_focus();
            }
        }
    }

    _findWorkspaceIndicators(panel) {
        const activities = panel.statusArea.activities;
        if (!activities)
            return null;

        const stack = [activities];
        while (stack.length > 0) {
            const actor = stack.pop();
            if (actor._workspacesAdjustment)
                return actor;
            if (actor.get_children) {
                for (const child of actor.get_children())
                    stack.push(child);
            }
        }
        return null;
    }

    _updateWorkspaceIndicator(entry, count, activeIndex) {
        const indicator = this._findWorkspaceIndicators(entry.panel);
        if (!indicator?._workspacesAdjustment)
            return;

        const adjustment = indicator._workspacesAdjustment;
        if (adjustment.upper !== count)
            adjustment.upper = count;

        if (!entry.workspaceInitialized) {
            adjustment.value = activeIndex;
            entry.workspaceInitialized = true;
            return;
        }

        if (adjustment.value === activeIndex)
            return;

        adjustment.ease(activeIndex, {
            duration: 250,
            mode: Clutter.AnimationMode.EASE_OUT_CUBIC,
        });
    }

    _applyNiriWorkspaces() {
        if (this._niriWorkspaces.length === 0)
            return;

        for (const entry of this._panels) {
            const outputName = entry.output?.name ?? '';
            let workspaces = this._niriWorkspaces;

            if (outputName) {
                workspaces = workspaces.filter(w => w.output === outputName);
                if (workspaces.length === 0)
                    continue;
            } else {
                let focused = this._niriFocusedId !== null
                    ? this._niriWorkspaces.find(w =>
                        w.id === this._niriFocusedId)
                    : null;
                if (!focused)
                    focused = this._niriWorkspaces.find(w => w.is_focused);

                const output = focused?.output ??
                    this._niriWorkspaces[0].output;
                if (output)
                    workspaces = workspaces.filter(w => w.output === output);
                if (workspaces.length === 0)
                    workspaces = this._niriWorkspaces;
            }

            workspaces = [...workspaces].sort((a, b) =>
                (a.idx ?? 0) - (b.idx ?? 0) || a.id - b.id);

            let activeIndex = -1;
            if (outputName) {
                activeIndex = workspaces.findIndex(w => w.is_active);
                if (activeIndex < 0 && this._niriFocusedId !== null) {
                    activeIndex = workspaces.findIndex(
                        w => w.id === this._niriFocusedId);
                }
                if (activeIndex < 0)
                    activeIndex = workspaces.findIndex(w => w.is_focused);
            } else {
                activeIndex = this._niriFocusedId !== null
                    ? workspaces.findIndex(w =>
                        w.id === this._niriFocusedId)
                    : -1;
                if (activeIndex < 0)
                    activeIndex = workspaces.findIndex(w => w.is_focused);
                if (activeIndex < 0)
                    activeIndex = workspaces.findIndex(w => w.is_active);
            }
            if (activeIndex < 0)
                activeIndex = 0;

            this._updateWorkspaceIndicator(entry,
                workspaces.length, activeIndex);
        }
    }

    _buildOutputSpec() {
        const parts = [];
        for (const entry of this._panels) {
            const output = entry.output;
            const monitor = entry.monitor;
            if (!output || !monitor)
                continue;
            parts.push([
                output.name,
                output.renderScale,
                monitor.x,
                monitor.y,
                monitor.width,
                monitor.height,
            ].join(':'));
        }
        return parts.join(';');
    }

    _start() {
        if (this._started)
            return;
        this._started = true;

        this._hideShellBackground();
        this._applyNiriWorkspaces();
        try {
            Niri.start(global.stage, Main.panel, this._buildOutputSpec());
        } catch (e) {
            logError(e, 'niri-panel: failed to start presenter');
        }
    }

    disable() {
        if (this._startupId) {
            Main.layoutManager.disconnect(this._startupId);
            this._startupId = 0;
        }
        if (this._timerId) {
            GLib.source_remove(this._timerId);
            this._timerId = 0;
        }

        if (this._niriCancellable) {
            this._niriCancellable.cancel();
            this._niriCancellable = null;
        }
        if (this._niriStdout) {
            try {
                this._niriStdout.close(null);
            } catch {
                // Stream may already be closed.
            }
            this._niriStdout = null;
        }
        if (this._niriProc) {
            try {
                this._niriProc.force_exit();
            } catch {
                // Process may already have exited.
            }
            this._niriProc = null;
        }
        this._niriWorkspaces = [];
        this._niriFocusedId = null;

        if (this._systemActions) {
            this._systemActions._updateLockScreen =
                this._originalUpdateLockScreen;
            this._systemActions.activateLockScreen =
                this._originalActivateLockScreen;
            this._systemActions._updateLockScreen();
            this._systemActions = null;
        }
        if (this._sessionManagerExport) {
            this._sessionManagerExport.unexport();
            this._sessionManagerExport = null;
        }
        if (this._hostBus) {
            try {
                this._hostBus.close_sync(null);
            } catch {
                // Connection may already be closed.
            }
            this._hostBus = null;
        }

        for (const [obj, id] of this._bannerSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Actor may already be destroyed.
            }
        }
        this._bannerSignalIds = [];
        this._disconnectBannerActor();
        this._messageTray = null;
        this._bannerBin = null;
        this._setNotificationInputRect(null);

        if (this._volumeRetryId) {
            GLib.source_remove(this._volumeRetryId);
            this._volumeRetryId = 0;
        }
        if (this._volumeReadyId) {
            GLib.source_remove(this._volumeReadyId);
            this._volumeReadyId = 0;
        }
        this._clearVolumeStream();
        for (const [obj, id] of this._volumeControlSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Volume control may already be disposed.
            }
        }
        this._volumeControlSignalIds = [];
        this._volumeControl = null;
        this._volumeOutput = null;
        if (this._brightnessTimerId) {
            GLib.source_remove(this._brightnessTimerId);
            this._brightnessTimerId = 0;
        }
        this._backlights = [];

        if (this._overview && this._originalOverviewToggle) {
            this._overview.toggle = this._originalOverviewToggle;
            this._overview = null;
            this._originalOverviewToggle = null;
        }
        if (this._originalUpdateHotCorners) {
            Main.layoutManager._updateHotCorners =
                this._originalUpdateHotCorners;
            Main.layoutManager._updateHotCorners();
            this._originalUpdateHotCorners = null;
        }
        if (this._originalCheckHoveredMenu) {
            PopupMenu.PopupMenuManager.prototype._checkHoveredMenu =
                this._originalCheckHoveredMenu;
            this._originalCheckHoveredMenu = null;
        }

        for (const [activities, id] of this._activitiesScrollIds) {
            try {
                activities.disconnect(id);
            } catch {
                // Actor may already be destroyed.
            }
        }
        this._activitiesScrollIds = [];
        if (this._workspaceScrollCooldownId) {
            GLib.source_remove(this._workspaceScrollCooldownId);
            this._workspaceScrollCooldownId = 0;
        }
        this._workspaceScrollLocked = false;
        this._workspaceScrollAccum = 0;

        Niri.stop();

        for (const indicator of this._keyboardIndicators) {
            try {
                indicator.show();
            } catch {
                // Actor may already be destroyed during shutdown.
            }
        }
        this._keyboardIndicators = [];

        if (this._originalCloseQuickSettings) {
            Main.panel.closeQuickSettings =
                this._originalCloseQuickSettings;
            this._originalCloseQuickSettings = null;
        }
        if (this._originalCloseCalendar) {
            Main.panel.closeCalendar = this._originalCloseCalendar;
            this._originalCloseCalendar = null;
        }

        for (const panel of this._extraPanels) {
            try {
                Main.layoutManager.removeChrome(panel);
                panel.destroy();
            } catch {
                // Actor may already be destroyed during shutdown.
            }
        }
        this._extraPanels = [];
        this._panels = [];

        for (const actor of this._hidden) {
            try {
                actor.show();
            } catch {
                // Actor may already be destroyed during shutdown.
            }
        }
        this._hidden = [];
    }
}
