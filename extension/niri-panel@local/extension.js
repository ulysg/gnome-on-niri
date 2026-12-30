import GLib from 'gi://GLib';
import Niri from 'gi://Niri';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

export default class NiriPanelExtension extends Extension {
    enable() {
        this._started = false;
        this._hidden = [];
        this._startupId = 0;
        this._timerId = 0;

        this._hideShellBackground();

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

    _start() {
        if (this._started)
            return;
        this._started = true;

        this._hideShellBackground();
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
