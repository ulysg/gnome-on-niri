import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Niri from 'gi://Niri';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

function restoreHostEnv() {
    const waylandDisplay = GLib.getenv('NIRI_PANEL_WAYLAND_DISPLAY');
    if (waylandDisplay)
        GLib.setenv('WAYLAND_DISPLAY', waylandDisplay, true);

    const dbusAddress = GLib.getenv('NIRI_PANEL_HOST_DBUS_SESSION_BUS_ADDRESS');
    if (dbusAddress)
        GLib.setenv('DBUS_SESSION_BUS_ADDRESS', dbusAddress, true);
    else
        GLib.unsetenv('DBUS_SESSION_BUS_ADDRESS');

    const xdgConfigHome = GLib.getenv('NIRI_PANEL_HOST_XDG_CONFIG_HOME');
    if (xdgConfigHome)
        GLib.setenv('XDG_CONFIG_HOME', xdgConfigHome, true);
    else
        GLib.unsetenv('XDG_CONFIG_HOME');

    const gsettingsBackend = GLib.getenv('NIRI_PANEL_HOST_GSETTINGS_BACKEND');
    if (gsettingsBackend)
        GLib.setenv('GSETTINGS_BACKEND', gsettingsBackend, true);
    else
        GLib.unsetenv('GSETTINGS_BACKEND');

    GLib.setenv('XDG_CURRENT_DESKTOP', 'GNOME', true);
}

export default class NiriPanelExtension extends Extension {
    enable() {
        restoreHostEnv();
        this._started = false;
        this._hidden = [];
        this._startupId = 0;
        this._timerId = 0;
        this._niriProc = null;
        this._niriStdout = null;
        this._niriCancellable = null;
        this._niriWorkspaces = [];
        this._niriFocusedId = null;
        this._workspaceStateInitialized = false;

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
            this._updateWorkspaceIndicator(1, 0);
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
            if (event.WorkspaceActivated.focused) {
                const id = event.WorkspaceActivated.id;
                this._niriFocusedId = id;
                for (const workspace of this._niriWorkspaces)
                    workspace.is_focused = workspace.id === id;
            }
            this._applyNiriWorkspaces();
        }
    }

    _findWorkspaceIndicators() {
        const activities = Main.panel.statusArea.activities;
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

    _updateWorkspaceIndicator(count, activeIndex) {
        const indicator = this._findWorkspaceIndicators();
        if (!indicator?._workspacesAdjustment)
            return;

        const adjustment = indicator._workspacesAdjustment;
        if (adjustment.upper !== count)
            adjustment.upper = count;
        if (adjustment.value === activeIndex)
            return;

        if (!this._workspaceStateInitialized) {
            adjustment.value = activeIndex;
            this._workspaceStateInitialized = true;
        } else {
            adjustment.ease(activeIndex, {
                duration: 250,
                mode: Clutter.AnimationMode.EASE_OUT_CUBIC,
            });
        }
    }

    _applyNiriWorkspaces() {
        if (this._niriWorkspaces.length === 0)
            return;

        let focused = this._niriFocusedId !== null
            ? this._niriWorkspaces.find(w => w.id === this._niriFocusedId)
            : null;
        if (!focused)
            focused = this._niriWorkspaces.find(w => w.is_focused);

        const output = focused?.output ?? this._niriWorkspaces[0].output;
        let workspaces = this._niriWorkspaces;
        if (output)
            workspaces = workspaces.filter(w => w.output === output);
        if (workspaces.length === 0)
            workspaces = this._niriWorkspaces;

        workspaces = [...workspaces].sort((a, b) =>
            (a.idx ?? 0) - (b.idx ?? 0) || a.id - b.id);

        let activeIndex = this._niriFocusedId !== null
            ? workspaces.findIndex(w => w.id === this._niriFocusedId)
            : -1;
        if (activeIndex < 0)
            activeIndex = workspaces.findIndex(w => w.is_focused);
        if (activeIndex < 0)
            activeIndex = workspaces.findIndex(w => w.is_active);
        if (activeIndex < 0)
            activeIndex = 0;

        this._updateWorkspaceIndicator(workspaces.length, activeIndex);
    }

    _start() {
        if (this._started)
            return;
        this._started = true;

        this._hideShellBackground();
        this._applyNiriWorkspaces();
        try {
            Niri.start(global.stage, Main.panel);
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
        this._workspaceStateInitialized = false;

        Niri.stop();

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
