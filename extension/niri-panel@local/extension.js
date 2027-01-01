import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Meta from 'gi://Meta';
import Shell from 'gi://Shell';
import St from 'gi://St';
import Niri from 'gi://Niri';

import * as AppDisplay from 'resource:///org/gnome/shell/ui/appDisplay.js';
import * as Dash from 'resource:///org/gnome/shell/ui/dash.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as Panel from 'resource:///org/gnome/shell/ui/panel.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import * as Search from 'resource:///org/gnome/shell/ui/search.js';
import * as SearchController from 'resource:///org/gnome/shell/ui/searchController.js';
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

function openNiriScreenshot(action = 'screenshot') {
    const command = GLib.getenv('NIRI_PANEL_SCREENSHOT_COMMAND');
    if (command) {
        try {
            GLib.spawn_command_line_async(command);
        } catch (e) {
            logError(e, `niri-panel: failed to run screenshot command '${command}'`);
        }
        return;
    }

    const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
    spawnHostCommand([niriBin, 'msg', 'action', action]);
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
        this._bannerRect = null;
        this._inputRectsKey = null;
        this._dash = null;
        this._dashBox = null;
        this._dashVisible = false;
        this._dashAnimId = 0;
        this._dashSignalIds = [];
        this._searchBackdrop = null;
        this._searchMonitor = null;
        this._searchBox = null;
        this._searchEntry = null;
        this._searchEntryBin = null;
        this._searchController = null;
        this._searchVisible = false;
        this._searchSignalIds = [];
        this._searchKeyFocusId = 0;
        this._searchKeyboardFocused = false;
        this._appGridBox = null;
        this._appDisplay = null;
        this._appGridVisible = false;
        this._appGridSignalIds = [];
        this._clipboardSelection = null;
        this._clipboardOwnerId = 0;
        this._clipboardText = null;
        this._clipboardSyncingFromHost = false;
        this._clipboardWatcherProc = null;
        this._clipboardWatcherStdout = null;
        this._clipboardWatcherCancellable = null;
        this._clipboardSyncProc = null;
        this._clipboardWriteProc = null;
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
        this._originalOverviewHide = null;
        this._niriOverviewOpen = false;
        this._originalScreenshotOpen = null;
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
        this._setupScreenshot();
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
        this._niriWindows = new Map();
        this._niriRunningApps = new Map();
        this._niriAppOverrides = new Map();
        this._niriAppCache = new Map();
        this._unresolvedNiriAppIds = new Set();
        this._setupDash();
        this._setupSearch();
        this._setupAppGrid();
        this._setupClipboard();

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
        this._originalOverviewHide = Main.overview.hide;
        Main.overview.hide = () => {
            if (!this._niriOverviewOpen)
                return;
            const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
            Niri.clear_keyboard_focus();
            spawnHostCommand([niriBin, 'msg', 'action', 'toggle-overview']);
        };
    }

    _setupScreenshot() {
        if (!Main.screenshotUI?.open)
            return;

        this._originalScreenshotOpen = Main.screenshotUI.open;
        Main.screenshotUI.open = (mode, ...args) => {
            if (mode === undefined || mode === 0) {
                openNiriScreenshot();
                return Promise.resolve();
            }
            return this._originalScreenshotOpen.call(
                Main.screenshotUI, mode, ...args);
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

    _setupDash() {
        const layoutManager = Main.layoutManager;

        this._dashBox = new St.Widget({
            name: 'niri-dash-overlay',
            reactive: true,
            visible: false,
            layout_manager: new Clutter.BinLayout(),
        });
        layoutManager.addChrome(this._dashBox, {
            affectsStruts: false,
            trackFullscreen: false,
        });

        this._dash = new Dash.Dash();
        this._dash.x_expand = true;
        this._dash.y_expand = true;
        this._dashBox.add_child(this._dash);

        const appSystem = Shell.AppSystem.get_default();
        const getRunning = appSystem.get_running.bind(appSystem);
        this._dash._appSystem = {
            get_running: () => {
                const running = getRunning();
                const seen = new Set(running.map(app => app.get_id()));
                for (const entry of this._niriRunningApps.values()) {
                    const id = entry.app.get_id();
                    if (seen.has(id))
                        continue;
                    seen.add(id);
                    running.push(entry.app);
                }
                return running;
            },
        };

        const update = () => this._updateInputRects();
        const actors = [
            this._dashBox,
            this._dash,
            this._dash._dashContainer,
            this._dash._box,
        ];
        for (const actor of actors) {
            if (!actor)
                continue;
            for (const signal of [
                'notify::allocation',
                'notify::position',
                'notify::size',
                'notify::mapped',
                'notify::visible',
            ]) {
                this._dashSignalIds.push(
                    [actor, actor.connect(signal, update)]);
            }
        }

        const onItemChanged = (_box, item) => {
            this._hookDashItem(item);
            if (this._dashVisible)
                this._layoutDash(this._dashMonitor());
        };
        for (const signal of ['child-added', 'child-removed']) {
            const id = this._dash._box.connect(signal, onItemChanged);
            this._dashSignalIds.push([this._dash._box, id]);
        }
        for (const item of this._dash._box.get_children())
            this._hookDashItem(item);

        const iconSizeId = this._dash.connect('icon-size-changed', () => {
            if (this._dashVisible)
                this._layoutDash(this._dashMonitor());
        });
        this._dashSignalIds.push([this._dash, iconSizeId]);
    }

    _setupSearch() {
        const layoutManager = Main.layoutManager;

        this._searchBackdrop = new St.Widget({
            name: 'niri-search-backdrop',
            reactive: true,
            visible: false,
            style: 'background-color: rgba(0, 0, 0, 0.75);',
        });
        this._searchBackdrop.connect('button-press-event', () => {
            if (this._searchController?.searchActive)
                this._searchController.reset();
            else if (this._dash?.showAppsButton.checked)
                this._dash.showAppsButton.checked = false;
            return Clutter.EVENT_STOP;
        });
        layoutManager.addChrome(this._searchBackdrop, {
            affectsStruts: false,
            trackFullscreen: false,
        });
        if (layoutManager.uiGroup && layoutManager.panelBox) {
            layoutManager.uiGroup.set_child_below_sibling(
                this._searchBackdrop, layoutManager.panelBox);
        }

        this._searchBox = new St.BoxLayout({
            name: 'niri-search-overlay',
            orientation: Clutter.Orientation.VERTICAL,
            reactive: false,
            visible: false,
        });
        layoutManager.addChrome(this._searchBox, {
            affectsStruts: false,
            trackFullscreen: false,
        });

        this._searchEntry = new Search.SearchEntry({
            style_class: 'search-entry',
            hint_text: _('Type to search'),
            track_hover: true,
            can_focus: true,
        });
        this._searchEntry.set_offscreen_redirect(
            Clutter.OffscreenRedirect.ALWAYS);
        this._searchEntryBin = new St.Bin({
            child: this._searchEntry,
            x_expand: true,
            x_align: Clutter.ActorAlign.CENTER,
        });
        this._searchBox.add_child(this._searchEntryBin);
        this._searchEntry.connect('notify::mapped', () => {
            if (!this._searchVisible ||
                global.stage.get_key_focus() !== this._searchEntry)
                this._searchEntry.clutter_text.set_cursor_visible(false);
        });

        this._searchController = new SearchController.SearchController(
            this._searchEntry, this._dash.showAppsButton);
        this._searchController.visible = false;
        this._searchBox.add_child(this._searchController);
        this._searchController.connect('notify::search-active', () => {
            this._searchController.visible =
                this._searchController.searchActive;
            this._updateOverlayVisibility();
        });

        const update = () => this._updateInputRects();
        const actors = [
            this._searchBox,
            this._searchEntry,
            this._searchController,
        ];
        for (const actor of actors) {
            for (const signal of [
                'notify::allocation',
                'notify::position',
                'notify::size',
                'notify::mapped',
                'notify::visible',
            ]) {
                this._searchSignalIds.push(
                    [actor, actor.connect(signal, update)]);
            }
        }

        this._searchKeyFocusId = global.stage.connect(
            'notify::key-focus', () => this._updateSearchKeyboardFocus());
    }

    _setupAppGrid() {
        const layoutManager = Main.layoutManager;

        this._appGridBox = new St.Widget({
            name: 'niri-app-grid-overlay',
            reactive: true,
            visible: false,
            layout_manager: new Clutter.BinLayout(),
        });
        layoutManager.addChrome(this._appGridBox, {
            affectsStruts: false,
            trackFullscreen: false,
        });
        if (this._searchBox && layoutManager.uiGroup) {
            layoutManager.uiGroup.set_child_below_sibling(
                this._appGridBox, this._searchBox);
        }

        this._appDisplay = new AppDisplay.AppDisplay();
        this._disableAppViewDrag(this._appDisplay);
        this._appDisplay.addFolderDialog = dialog => {
            layoutManager.uiGroup.add_child(dialog);
            dialog.connect('open-state-changed', (o, isOpen) => {
                this._appDisplay._currentDialog?.disconnectObject(
                    this._appDisplay);
                this._appDisplay._currentDialog = null;
                if (isOpen) {
                    this._appDisplay._currentDialog = dialog;
                    this._appDisplay._currentDialog.connectObject('destroy',
                        () => (this._appDisplay._currentDialog = null),
                        this._appDisplay);
                }
                this._appDisplay._displayingDialog = isOpen;
            });
        };
        this._appGridBox.add_child(this._appDisplay);

        this._appGridBox.connect('captured-event', (_actor, event) => {
            if (event.type() !== Clutter.EventType.BUTTON_PRESS)
                return Clutter.EVENT_PROPAGATE;

            const source = global.stage.get_event_actor(event);
            if (!this._isAppGridBackground(source))
                return Clutter.EVENT_PROPAGATE;

            if (this._dash?.showAppsButton.checked)
                this._dash.showAppsButton.checked = false;
            return Clutter.EVENT_STOP;
        });

        const checkedId = this._dash.showAppsButton.connect(
            'notify::checked', () => {
                if (this._dash.showAppsButton.checked &&
                    this._searchEntry?.text)
                    this._searchController?.reset();
                this._updateOverlayVisibility();
            });
        this._appGridSignalIds.push(
            [this._dash.showAppsButton, checkedId]);
    }

    _isAppGridBackground(source) {
        let actor = source;
        while (actor && actor !== this._appGridBox) {
            if (actor instanceof St.Button)
                return false;
            actor = actor.get_parent();
        }
        return true;
    }

    _setupClipboard() {
        const selection = global.display.get_selection?.();
        if (selection) {
            this._clipboardSelection = selection;
            this._clipboardOwnerId = selection.connect('owner-changed',
                (_selection, selectionType) => {
                    if (selectionType !==
                        Meta.SelectionType.SELECTION_CLIPBOARD)
                        return;
                    this._onShellClipboardChanged();
                });
        }

        this._startClipboardWatcher();
        this._syncHostClipboard();
    }

    _startClipboardWatcher() {
        const wlPaste = GLib.find_program_in_path('wl-paste');
        if (!wlPaste) {
            log('niri-panel: wl-paste not found; clipboard sync disabled');
            return;
        }

        const launcher = new Gio.SubprocessLauncher({
            flags: Gio.SubprocessFlags.STDOUT_PIPE |
                   Gio.SubprocessFlags.STDERR_SILENCE,
        });
        try {
            this._clipboardWatcherProc = launcher.spawnv([
                wlPaste, '--no-newline', '--type', 'text', '--watch',
                'sh', '-c', 'base64 -w0; echo',
            ]);
        } catch (e) {
            logError(e, 'niri-panel: failed to start clipboard watcher');
            return;
        }

        this._clipboardWatcherCancellable = new Gio.Cancellable();
        this._clipboardWatcherStdout = new Gio.DataInputStream({
            base_stream: this._clipboardWatcherProc.get_stdout_pipe(),
        });
        this._readClipboardWatcher();
    }

    _readClipboardWatcher() {
        if (!this._clipboardWatcherStdout ||
            !this._clipboardWatcherCancellable)
            return;

        this._clipboardWatcherStdout.read_line_async(
            GLib.PRIORITY_DEFAULT, this._clipboardWatcherCancellable,
            (stream, res) => {
                if (!this._clipboardWatcherStdout ||
                    this._clipboardWatcherCancellable?.is_cancelled())
                    return;

                let line;
                try {
                    [line] = stream.read_line_finish_utf8(res);
                } catch (e) {
                    if (e.matches && e.matches(Gio.IOErrorEnum,
                        Gio.IOErrorEnum.CANCELLED))
                        return;
                    logError(e, 'niri-panel: failed to read host clipboard');
                    return;
                }

                if (line === null || line === undefined)
                    return;
                this._handleHostClipboardLine(line);
                this._readClipboardWatcher();
            });
    }

    _handleHostClipboardLine(line) {
        const encoded = line.trim();
        if (!encoded)
            return;

        let bytes;
        try {
            bytes = GLib.base64_decode(encoded);
        } catch {
            return;
        }
        if (!bytes || bytes.length === 0)
            return;

        this._applyHostClipboardText(new TextDecoder().decode(bytes));
    }

    _syncHostClipboard() {
        if (this._clipboardSyncProc)
            return;

        const wlPaste = GLib.find_program_in_path('wl-paste');
        if (!wlPaste)
            return;

        const launcher = new Gio.SubprocessLauncher({
            flags: Gio.SubprocessFlags.STDOUT_PIPE |
                   Gio.SubprocessFlags.STDERR_SILENCE,
        });
        let proc;
        try {
            proc = launcher.spawnv([
                wlPaste, '--no-newline', '--type', 'text',
            ]);
        } catch {
            return;
        }

        this._clipboardSyncProc = proc;
        proc.communicate_utf8_async(null, null, (p, res) => {
            if (this._clipboardSyncProc === p)
                this._clipboardSyncProc = null;

            let stdout;
            try {
                [, stdout] = p.communicate_utf8_finish(res);
            } catch {
                return;
            }
            if (typeof stdout === 'string' && stdout.length > 0)
                this._applyHostClipboardText(stdout);
        });
    }

    _applyHostClipboardText(text) {
        if (text === this._clipboardText)
            return;

        this._clipboardText = text;
        this._clipboardSyncingFromHost = true;
        try {
            St.Clipboard.get_default().set_text(
                St.ClipboardType.CLIPBOARD, text);
        } catch (e) {
            logError(e, 'niri-panel: failed to set shell clipboard');
        } finally {
            this._clipboardSyncingFromHost = false;
        }
    }

    _onShellClipboardChanged() {
        if (this._clipboardSyncingFromHost)
            return;

        St.Clipboard.get_default().get_text(St.ClipboardType.CLIPBOARD,
            (_clipboard, text) => {
                if (typeof text !== 'string' || text.length === 0)
                    return;
                if (text === this._clipboardText)
                    return;

                this._clipboardText = text;
                this._writeHostClipboard(text);
            });
    }

    _writeHostClipboard(text) {
        const wlCopy = GLib.find_program_in_path('wl-copy');
        if (!wlCopy)
            return;

        const launcher = new Gio.SubprocessLauncher({
            flags: Gio.SubprocessFlags.STDIN_PIPE |
                   Gio.SubprocessFlags.STDOUT_SILENCE |
                   Gio.SubprocessFlags.STDERR_SILENCE,
        });
        let proc;
        try {
            proc = launcher.spawnv([
                wlCopy, '--type', 'text/plain;charset=utf-8',
            ]);
        } catch (e) {
            logError(e, 'niri-panel: failed to run wl-copy');
            return;
        }

        this._clipboardWriteProc = proc;
        proc.communicate_utf8_async(text, null, (p, res) => {
            if (this._clipboardWriteProc === p)
                this._clipboardWriteProc = null;
            try {
                p.communicate_utf8_finish(res);
            } catch {
                // Ignore wl-copy failures.
            }
        });
    }

    _destroyClipboard() {
        if (this._clipboardSelection && this._clipboardOwnerId) {
            try {
                this._clipboardSelection.disconnect(this._clipboardOwnerId);
            } catch {
                // Selection may already be gone.
            }
        }
        this._clipboardSelection = null;
        this._clipboardOwnerId = 0;

        if (this._clipboardWatcherCancellable) {
            this._clipboardWatcherCancellable.cancel();
            this._clipboardWatcherCancellable = null;
        }
        if (this._clipboardWatcherStdout) {
            try {
                this._clipboardWatcherStdout.close(null);
            } catch {
                // Stream may already be closed.
            }
            this._clipboardWatcherStdout = null;
        }
        if (this._clipboardWatcherProc) {
            try {
                this._clipboardWatcherProc.force_exit();
            } catch {
                // Process may already have exited.
            }
            this._clipboardWatcherProc = null;
        }
        if (this._clipboardSyncProc) {
            try {
                this._clipboardSyncProc.force_exit();
            } catch {
                // Process may already have exited.
            }
            this._clipboardSyncProc = null;
        }
        if (this._clipboardWriteProc) {
            try {
                this._clipboardWriteProc.force_exit();
            } catch {
                // Process may already have exited.
            }
            this._clipboardWriteProc = null;
        }
        this._clipboardText = null;
        this._clipboardSyncingFromHost = false;
    }

    _disableAppIconDrag(icon) {
        if (!icon?._draggable)
            return;
        try {
            icon.remove_action(icon._draggable.startGesture);
        } catch {
            // Draggable may already be gone.
        }
        icon._draggable = null;
    }

    _disableAppViewDrag(view) {
        if (!view)
            return;
        if (!view._niriDragDisabled) {
            view._niriDragDisabled = true;
            view.connect('view-loaded',
                () => this._disableAppViewDrag(view));
        }
        for (const item of view._items?.values?.() ?? [])
            this._disableAppIconDrag(item);
        for (const folder of view._folderIcons ?? []) {
            if (folder.view)
                this._disableAppViewDrag(folder.view);
        }
    }

    _layoutSearch(monitor) {
        if (!this._searchBox || !monitor)
            return;

        this._searchMonitor = monitor;
        const width = Math.max(1, Math.min(1044, monitor.width - 48));
        const panelHeight = Main.panel?.height ?? 32;
        const top = monitor.y + Math.max(panelHeight + 24,
            Math.round(monitor.height * 0.06));
        const bottomReserve = Math.max(120,
            Math.round(monitor.height * 0.18));
        const height = Math.max(1,
            monitor.height - (top - monitor.y) - bottomReserve);
        this._searchBox.set_position(
            monitor.x + Math.round((monitor.width - width) / 2), top);
        this._searchBox.set_size(width, height);

        if (this._searchBackdrop) {
            this._searchBackdrop.set_position(monitor.x, monitor.y);
            this._searchBackdrop.set_size(monitor.width, monitor.height);
        }

        if (this._appGridBox) {
            const [, entryHeight] =
                this._searchEntry.get_preferred_height(width);
            const gridTop = top + Math.max(48, Math.round(entryHeight)) + 12;
            const gridWidth = Math.max(1, monitor.width - 48);
            const gridHeight = Math.max(1,
                monitor.height - (gridTop - monitor.y) - bottomReserve);
            this._appGridBox.set_position(monitor.x + 24, gridTop);
            this._appGridBox.set_size(gridWidth, gridHeight);
        }
    }

    _updateOverlayVisibility() {
        const searchActive = !!this._searchController?.searchActive;
        const gridChecked = !!this._dash?.showAppsButton.checked;
        const showGrid = this._searchVisible && gridChecked && !searchActive;

        if (this._appGridBox) {
            if (showGrid) {
                this._appGridBox.show();
                this._layoutSearch(this._dashMonitor());
            } else {
                this._appGridBox.hide();
            }
        }
        this._appGridVisible = showGrid;

        if (this._searchBackdrop) {
            this._searchBackdrop.visible =
                this._searchVisible && (searchActive || showGrid);
        }
        this._updateInputRects();
    }

    _showSearch() {
        if (!this._searchBox || this._searchVisible)
            return;

        this._searchVisible = true;
        this._searchController?.prepareToEnterOverview();
        this._searchBox.show();
        this._layoutSearch(this._dashMonitor());
        this._updateSearchKeyboardFocus();
        this._updateOverlayVisibility();
        this._syncHostClipboard();
    }

    _hideSearch() {
        if (!this._searchBox || !this._searchVisible)
            return;

        this._searchVisible = false;
        this._setSearchKeyboardFocus(false);
        if (this._dash?.showAppsButton.checked)
            this._dash.showAppsButton.checked = false;
        this._searchController?.prepareToLeaveOverview();
        this._searchController?.reset();
        this._searchBox.hide();
        this._appDisplay?.goToPage(0, false);
        this._updateOverlayVisibility();
    }

    _updateSearchKeyboardFocus() {
        this._setSearchKeyboardFocus(this._searchVisible);
    }

    _setSearchKeyboardFocus(focused) {
        if (this._searchKeyboardFocused === focused)
            return;

        this._searchKeyboardFocused = focused;
        Niri.set_keyboard_focus(focused);
    }

    _actorInputRect(actor) {
        if (!actor || !actor.visible || actor.opacity <= 0)
            return null;

        const [x, y] = actor.get_transformed_position();
        const [width, height] = actor.get_transformed_size();
        if (!Number.isFinite(x) || !Number.isFinite(y) ||
            !Number.isFinite(width) || !Number.isFinite(height) ||
            width <= 0 || height <= 0)
            return null;

        return [
            Math.round(x), Math.round(y),
            Math.ceil(width), Math.ceil(height),
        ];
    }

    _searchInputRects() {
        if (!this._searchVisible || !this._searchBox)
            return [];

        if (this._searchController?.searchActive || this._appGridVisible) {
            const monitor = this._searchMonitor ?? this._dashMonitor();
            if (monitor) {
                return [[
                    monitor.x, monitor.y,
                    monitor.width, monitor.height,
                ]];
            }
        }

        const rects = [];
        const entryRect = this._actorInputRect(this._searchEntry);
        if (entryRect)
            rects.push(entryRect);
        return rects;
    }

    _destroyAppGrid() {
        for (const [obj, id] of this._appGridSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Actor may already be destroyed.
            }
        }
        this._appGridSignalIds = [];

        if (this._appGridBox) {
            try {
                Main.layoutManager.removeChrome(this._appGridBox);
                this._appGridBox.destroy();
            } catch {
                // Actor may already be destroyed.
            }
            this._appGridBox = null;
        }
        this._appDisplay = null;
        this._appGridVisible = false;
    }

    _destroySearch() {
        if (this._searchKeyFocusId) {
            global.stage.disconnect(this._searchKeyFocusId);
            this._searchKeyFocusId = 0;
        }
        for (const [obj, id] of this._searchSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Actor may already be destroyed.
            }
        }
        this._searchSignalIds = [];

        if (this._searchBox) {
            try {
                Main.layoutManager.removeChrome(this._searchBox);
                this._searchBox.destroy();
            } catch {
                // Actor may already be destroyed.
            }
            this._searchBox = null;
        }
        if (this._searchBackdrop) {
            try {
                Main.layoutManager.removeChrome(this._searchBackdrop);
                this._searchBackdrop.destroy();
            } catch {
                // Actor may already be destroyed.
            }
            this._searchBackdrop = null;
        }
        this._searchMonitor = null;
        this._searchEntry = null;
        this._searchEntryBin = null;
        this._searchController = null;
        this._searchVisible = false;
        this._searchKeyboardFocused = false;
    }

    _lookupNiriApp(appId, pid = 0) {
        const key = appId ? `id:${appId}` : `pid:${pid}`;
        if (this._niriAppCache.has(key))
            return this._niriAppCache.get(key);

        const appSystem = Shell.AppSystem.get_default();
        let app = null;

        if (appId) {
            const id = appId.endsWith('.desktop') ? appId : `${appId}.desktop`;
            app = appSystem.lookup_app(id) ??
                appSystem.lookup_desktop_wmclass(appId) ??
                appSystem.lookup_startup_wmclass(appId);

            if (!app) {
                const lowerId = id.toLowerCase();
                const lower = appId.toLowerCase();
                for (const info of appSystem.get_installed()) {
                    const infoId = info.get_id();
                    if (!infoId)
                        continue;
                    const wmClass = info.get_string?.('StartupWMClass');
                    if (infoId.toLowerCase() !== lowerId &&
                        (!wmClass || wmClass.toLowerCase() !== lower))
                        continue;
                    app = appSystem.lookup_app(infoId);
                    if (app)
                        break;
                }
            }
        }

        if (!app && pid > 0)
            app = this._lookupNiriAppByPid(pid);

        if (app) {
            this._niriAppCache.set(key, app);
        } else if (!this._unresolvedNiriAppIds.has(key)) {
            this._unresolvedNiriAppIds.add(key);
            log(`niri-panel: no desktop app found for Niri window app_id '${appId ?? ''}' pid ${pid}`);
        }

        return app;
    }

    _lookupNiriAppByPid(pid) {
        const names = new Set();
        try {
            const exe = GLib.file_read_link(`/proc/${pid}/exe`);
            if (exe)
                names.add(GLib.path_get_basename(exe).toLowerCase());
        } catch {
            // Process may have exited or be inaccessible.
        }
        try {
            const [ok, bytes] = GLib.file_get_contents(`/proc/${pid}/comm`);
            if (ok)
                names.add(new TextDecoder().decode(bytes).trim().toLowerCase());
        } catch {
            // Ignore inaccessible process metadata.
        }
        if (names.size === 0)
            return null;

        const appSystem = Shell.AppSystem.get_default();
        for (const info of appSystem.get_installed()) {
            const id = info.get_id();
            if (!id)
                continue;
            const appName = id.replace(/\.desktop$/, '').split('.').pop().toLowerCase();
            const executable = (info.get_executable?.() ?? '')
                .split('/').pop().toLowerCase();
            if (!names.has(appName) && !names.has(executable))
                continue;
            const app = appSystem.lookup_app(id);
            if (app)
                return app;
        }
        return null;
    }

    _niriWindowsForApp(app) {
        const id = app.get_id();
        const windows = [];
        for (const window of this._niriWindows.values()) {
            if (this._lookupNiriApp(window.app_id, window.pid)?.get_id() === id)
                windows.push(window);
        }
        return windows;
    }

    _niriWindowForApp(app) {
        const windows = this._niriWindowsForApp(app);
        return windows.find(w => w.is_focused) ?? windows[0] ?? null;
    }

    _createNiriWindowProxy(window) {
        return {
            _niriWindowId: window.id,
            title: window.title ?? '',
            skip_taskbar: false,
            get_workspace: () => ({
                index: () => global.workspace_manager.get_active_workspace_index(),
            }),
            activate: () => this._focusNiriWindow(window, true),
            connectObject: () => {},
            disconnectObject: () => {},
        };
    }

    _focusNiriWindow(window, closeOverview) {
        const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
        spawnHostCommand([niriBin, 'msg', 'action', 'focus-window',
            '--id', String(window.id)]);
        if (!closeOverview || !this._dashVisible)
            return;
        this._hideDash();
        spawnHostCommand([niriBin, 'msg', 'action', 'toggle-overview']);
    }

    _restoreNiriApp(app) {
        delete app.state;
        delete app.activate;
        delete app.request_quit;
        delete app.get_windows;
    }

    _syncNiriApps() {
        const next = new Map();

        for (const window of this._niriWindows.values()) {
            const app = this._lookupNiriApp(window.app_id, window.pid);
            if (!app)
                continue;

            const id = app.get_id();
            if (!next.has(id))
                next.set(id, {app});
        }

        for (const [id, entry] of this._niriAppOverrides) {
            if (next.has(id))
                continue;
            this._restoreNiriApp(entry.app);
            this._niriAppOverrides.delete(id);
            entry.app.notify('state');
            entry.app.emit('windows-changed');
        }

        for (const [id, entry] of next) {
            if (this._niriAppOverrides.has(id))
                continue;

            const app = entry.app;
            Object.defineProperty(app, 'state', {
                configurable: true,
                get: () => Shell.AppState.RUNNING,
            });
            app.activate = () => {
                const window = this._niriWindowForApp(app);
                if (window)
                    this._focusNiriWindow(window, false);
            };
            app.request_quit = () => {
                const windows = this._niriWindowsForApp(app);
                const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
                for (const window of windows) {
                    spawnHostCommand([niriBin, 'msg', 'action', 'close-window',
                        '--id', String(window.id)]);
                }
                return windows.length > 0;
            };
            app.get_windows = () => this._niriWindowsForApp(app)
                .map(window => this._createNiriWindowProxy(window));

            this._niriAppOverrides.set(id, {app});
            app.notify('state');
        }

        for (const entry of this._niriAppOverrides.values())
            entry.app.emit('windows-changed');

        this._niriRunningApps = next;
        if (this._dash)
            this._dash._queueRedisplay();
    }

    _clearNiriApps() {
        for (const entry of this._niriAppOverrides.values()) {
            this._restoreNiriApp(entry.app);
            entry.app.notify('state');
        }
        this._niriAppOverrides.clear();
        this._niriRunningApps = new Map();
        this._niriWindows = new Map();
        this._niriAppCache = new Map();
        this._unresolvedNiriAppIds = new Set();
    }

    _hookDashItem(item) {
        const icon = item?.child?._delegate;
        if (!icon || typeof icon.activate !== 'function' ||
            icon._niriActivateHooked)
            return;

        icon._niriActivateHooked = true;
        this._disableAppIconDrag(icon);
        const original = icon.activate.bind(icon);
        icon.activate = (...args) => {
            original(...args);
            if (!this._dashVisible)
                return;
            this._hideDash();
            const niriBin = GLib.getenv('NIRI_PANEL_NIRI_BIN') || 'niri';
            spawnHostCommand([niriBin, 'msg', 'action', 'toggle-overview']);
        };
    }

    _dashMonitor() {
        const layoutManager = Main.layoutManager;
        let focused = this._niriFocusedId !== null
            ? this._niriWorkspaces.find(w => w.id === this._niriFocusedId)
            : null;
        if (!focused)
            focused = this._niriWorkspaces.find(w => w.is_focused);
        const outputName = focused?.output;
        if (outputName) {
            const entry = this._panels.find(e => e.output?.name === outputName);
            if (entry?.monitor)
                return entry.monitor;
        }
        const primary = this._panels.find(e =>
            e.monitor?.index === layoutManager.primaryIndex);
        return primary?.monitor ?? layoutManager.primaryMonitor;
    }

    _layoutDash(monitor) {
        if (!this._dash || !this._dashBox || !monitor)
            return;

        const showApps = this._dash._showAppsIcon;
        if (showApps?.icon) {
            const size = this._dash.iconSize + 12;
            showApps.icon.set_size(size, size);
        }

        const maxHeight = Math.max(1, Math.round(monitor.height * 0.16));
        this._dash.setMaxSize(monitor.width, maxHeight);
        const [, preferredHeight] = this._dash.get_preferred_height(monitor.width);
        const height = Math.max(1, Math.min(Math.round(preferredHeight), maxHeight));
        this._dashBox.set_position(monitor.x,
            monitor.y + monitor.height - height);
        this._dashBox.set_size(monitor.width, height);
    }

    _showDash() {
        if (!this._dash || !this._dashBox || this._dashVisible)
            return;

        this._dashVisible = true;
        const wasVisible = this._dashBox.visible;
        this._dashBox.show();
        this._layoutDash(this._dashMonitor());

        const animate = St.Settings.get().enable_animations;
        const duration = animate ? 100 : 0;
        this._dashAnimId++;

        if (duration > 0) {
            if (!wasVisible)
                this._dash.opacity = 0;
            this._dash.ease({
                opacity: 255,
                duration,
                mode: Clutter.AnimationMode.EASE_OUT_QUAD,
            });
        } else {
            this._dash.opacity = 255;
        }
        this._updateInputRects();
    }

    _hideDash(animate = true) {
        if (!this._dashBox || !this._dashVisible)
            return;

        this._dashVisible = false;
        this._closeDashMenus();
        this._updateInputRects();

        if (!this._dash) {
            this._dashBox.hide();
            return;
        }

        const animId = ++this._dashAnimId;
        const duration = animate && St.Settings.get().enable_animations ? 100 : 0;
        if (duration > 0) {
            this._dash.ease({
                opacity: 0,
                duration,
                mode: Clutter.AnimationMode.EASE_IN_QUAD,
                onComplete: () => {
                    if (this._dashAnimId === animId && !this._dashVisible &&
                        this._dashBox)
                        this._dashBox.hide();
                },
            });
        } else {
            this._dash.opacity = 255;
            this._dashBox.hide();
        }
    }

    _closeDashMenus() {
        if (!this._dash?._box)
            return;

        for (const item of this._dash._box.get_children()) {
            const icon = item.child?._delegate;
            if (icon?._menu?.isOpen)
                icon._menu.close({animate: false});
        }
    }

    _dashInputRect() {
        if (!this._dashVisible || !this._dashBox || !this._dash)
            return null;

        const actor = this._dash._dashContainer ?? this._dash._box;
        if (!actor)
            return null;

        const width = Math.round(actor.width);
        const height = Math.round(actor.height);
        const boxWidth = Math.round(this._dashBox.width);
        const boxHeight = Math.round(this._dashBox.height);
        if (width <= 0 || height <= 0 || boxWidth <= 0 || boxHeight <= 0)
            return null;

        return [
            Math.round(this._dashBox.x + (boxWidth - width) / 2),
            Math.round(this._dashBox.y + (boxHeight - height) / 2),
            width,
            height,
        ];
    }

    _destroyDash() {
        for (const [obj, id] of this._dashSignalIds) {
            try {
                obj.disconnect(id);
            } catch {
                // Actor may already be destroyed.
            }
        }
        this._dashSignalIds = [];

        if (this._dashBox) {
            try {
                Main.layoutManager.removeChrome(this._dashBox);
                this._dashBox.destroy();
            } catch {
                // Actor may already be destroyed.
            }
            this._dashBox = null;
        }
        this._dash = null;
        this._dashVisible = false;
    }

    _updateInputRects() {
        const rects = [];
        if (this._bannerRect)
            rects.push(this._bannerRect);

        if (this._dashVisible) {
            const dashRect = this._dashInputRect();
            if (dashRect)
                rects.push(dashRect);
        }

        for (const rect of this._searchInputRects())
            rects.push(rect);

        const key = rects.map(r => r.join(',')).join(';');
        if (key === this._inputRectsKey)
            return;

        this._inputRectsKey = key;
        Niri.set_input_rects(new GLib.Variant('a(iiii)', rects));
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
        this._bannerRect = rect;
        this._updateInputRects();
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
        } else if (event.WindowsChanged) {
            this._niriWindows = new Map();
            for (const window of event.WindowsChanged.windows ?? [])
                this._niriWindows.set(window.id, window);
            this._syncNiriApps();
        } else if (event.WindowOpenedOrChanged) {
            const window = event.WindowOpenedOrChanged.window;
            if (window)
                this._niriWindows.set(window.id, window);
            this._syncNiriApps();
        } else if (event.WindowClosed) {
            this._niriWindows.delete(event.WindowClosed.id);
            this._syncNiriApps();
        } else if (event.WindowFocusChanged) {
            const id = event.WindowFocusChanged.id;
            for (const window of this._niriWindows.values())
                window.is_focused = window.id === id;
            if (id !== null && id !== undefined)
                this._closeActiveMenus();
        } else if (event.OverviewOpenedOrClosed) {
            const isOpen = event.OverviewOpenedOrClosed.is_open;
            this._setNiriOverviewState(isOpen);
            if (isOpen) {
                this._closeActiveMenus();
                Niri.clear_keyboard_focus();
                this._showDash();
                this._showSearch();
            } else {
                this._hideDash();
                this._hideSearch();
            }
        }
    }

    _setNiriOverviewState(isOpen) {
        if (this._niriOverviewOpen === isOpen)
            return;

        this._niriOverviewOpen = isOpen;
        this._overview?.emit(isOpen ? 'showing' : 'hiding');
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
        this._inputRectsKey = null;
        try {
            Niri.start(global.stage, Main.panel, this._buildOutputSpec());
        } catch (e) {
            logError(e, 'niri-panel: failed to start presenter');
        }
        this._updateInputRects();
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
        this._clearNiriApps();
        this._destroyClipboard();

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
        this._hideDash(false);
        this._hideSearch();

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

        this._setNiriOverviewState(false);
        if (this._originalScreenshotOpen && Main.screenshotUI) {
            Main.screenshotUI.open = this._originalScreenshotOpen;
            this._originalScreenshotOpen = null;
        }
        if (this._overview && this._originalOverviewToggle) {
            this._overview.toggle = this._originalOverviewToggle;
            this._originalOverviewToggle = null;
        }
        if (this._overview && this._originalOverviewHide) {
            this._overview.hide = this._originalOverviewHide;
            this._originalOverviewHide = null;
        }
        this._overview = null;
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
        this._destroyAppGrid();
        this._destroyDash();
        this._destroySearch();
        this._inputRectsKey = null;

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
