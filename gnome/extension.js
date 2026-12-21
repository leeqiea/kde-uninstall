import Gio from 'gi://Gio';
import GLib from 'gi://GLib';

import {Extension, InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import {AppMenu} from 'resource:///org/gnome/shell/ui/appMenu.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

export default class UninstallExtension extends Extension {
    enable() {
        const items = this._items = new Map();
        const uninstall = path => this._uninstall(path);
        this._injections = new InjectionManager();
        this._injections.overrideMethod(AppMenu.prototype, 'open', original => function (...args) {
            const desktopPath = this._app?.get_app_info()?.get_filename();
            const previous = items.get(this);
            if (previous && previous.desktopPath !== desktopPath)
                previous.item.destroy();

            if (desktopPath && !items.has(this)) {
                const item = this.addAction('卸载', () => uninstall(desktopPath));
                items.set(this, {item, desktopPath});
                item.connect('destroy', () => items.delete(this));
            }
            return original.apply(this, args);
        });
    }

    _uninstall(desktopPath) {
        if (this._request)
            return;

        try {
            const binary = GLib.build_filenamev([GLib.get_home_dir(), '.local', 'bin', 'gnome-uninstall']);
            const child = Gio.Subprocess.new([binary, '--uninstall-desktop', desktopPath],
                Gio.SubprocessFlags.NONE);
            this._request = child;
            child.wait_async(null, (process, result) => {
                try {
                    process.wait_finish(result);
                } finally {
                    if (this._request === process)
                        this._request = null;
                }
            });
        } catch (error) {
            Main.notifyError('gnome-uninstall', error.message);
        }
    }

    disable() {
        this._request = null;
        this._injections?.clear();
        this._injections = null;
        for (const {item} of this._items?.values() ?? [])
            item.destroy();
        this._items = null;
    }
}
