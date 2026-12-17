import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Pango from 'gi://Pango';
import St from 'gi://St';

import {Extension, InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import {AppMenu} from 'resource:///org/gnome/shell/ui/appMenu.js';
import {MessageDialogContent} from 'resource:///org/gnome/shell/ui/dialog.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {ModalDialog} from 'resource:///org/gnome/shell/ui/modalDialog.js';

function readLine(stream) {
    return new Promise((resolve, reject) => {
        stream.read_line_async(GLib.PRIORITY_DEFAULT, null, (self, result) => {
            try {
                const [line] = self.read_line_finish_utf8(result);
                resolve(line);
            } catch (error) {
                reject(error);
            }
        });
    });
}

function decodeField(field) {
    const bytes = Uint8Array.from(field.match(/../g) ?? [], pair => parseInt(pair, 16));
    return new TextDecoder().decode(bytes);
}

function createDialog(preview, note, fileRemoval) {
    const dialog = new ModalDialog();
    const content = new MessageDialogContent({
        title: fileRemoval ? '确认卸载' : '卸载命令',
        description: note,
    });
    content.set_width(510);
    dialog.contentLayout.add_child(content);

    const label = new St.Label({text: preview, style: 'font-family: monospace;'});
    label.clutter_text.line_wrap = true;
    label.clutter_text.line_wrap_mode = Pango.WrapMode.WORD_CHAR;
    label.clutter_text.ellipsize = Pango.EllipsizeMode.NONE;
    const commandLayout = new St.BoxLayout({orientation: Clutter.Orientation.VERTICAL});
    commandLayout.add_child(label);
    const scroll = new St.ScrollView({
        width: 510,
        style: 'max-height: 230px;',
        hscrollbar_policy: St.PolicyType.NEVER,
    });
    scroll.set_child(commandLayout);
    dialog.contentLayout.add_child(scroll);
    return dialog;
}

async function executeRemoval(command) {
    const [, commandArgs] = GLib.shell_parse_argv(command);
    let args = commandArgs;
    if (args[0] === 'sudo') {
        const gnomeTerminal = GLib.find_program_in_path('gnome-terminal');
        const terminal = GLib.find_program_in_path('x-terminal-emulator');
        if (gnomeTerminal)
            args = [gnomeTerminal, '--wait', '--', ...args];
        else if (terminal)
            args = [terminal, '-e', ...args];
        else
            throw new Error('需要终端输入管理员密码。可以复制命令到终端执行。');
    }
    const process = Gio.Subprocess.new(args, Gio.SubprocessFlags.STDERR_PIPE);
    const error = await new Promise((resolve, reject) => {
        process.communicate_utf8_async(null, null, (self, result) => {
            try {
                const [, , stderr] = self.communicate_utf8_finish(result);
                resolve(stderr);
            } catch (failure) {
                reject(failure);
            }
        });
    });
    if (!process.get_successful())
        throw new Error(error?.trim() || '卸载命令执行失败。');
}

export default class UninstallExtension extends Extension {
    enable() {
        const items = this._items = new Map();
        const requestCommand = path => this._requestCommand(path);
        this._injections = new InjectionManager();
        this._injections.overrideMethod(AppMenu.prototype, 'open', original => function (...args) {
            const desktopPath = this._app?.get_app_info()?.get_filename();
            const previous = items.get(this);
            if (previous && previous.desktopPath !== desktopPath)
                previous.item.destroy();

            if (desktopPath && !items.has(this)) {
                const item = this.addAction('卸载', () => requestCommand(desktopPath));
                items.set(this, {item, desktopPath});
                item.connect('destroy', () => items.delete(this));
            }
            return original.apply(this, args);
        });
    }

    async _requestCommand(desktopPath) {
        if (this._request)
            return;

        const request = this._request = {dialog: null};
        try {
            const binary = GLib.build_filenamev([GLib.get_home_dir(), '.local', 'bin', 'gnome-uninstall']);
            const child = Gio.Subprocess.new([binary, '--uninstall-shell', desktopPath],
                Gio.SubprocessFlags.STDOUT_PIPE);
            const output = new Gio.DataInputStream({base_stream: child.get_stdout_pipe()});
            const line = await readLine(output);
            if (this._request !== request)
                return;
            if (!line)
                throw new Error('卸载工具没有返回命令。');

            const [action, encodedCommand, encodedNote, encodedTargets] = line.split(' ');
            if (action === 'error')
                throw new Error(decodeField(encodedCommand));
            if (action !== 'command' || !encodedCommand || encodedNote === undefined)
                throw new Error('无法读取卸载命令。');

            const command = decodeField(encodedCommand);
            const dialog = createDialog(encodedTargets ? decodeField(encodedTargets) : command,
                decodeField(encodedNote), Boolean(encodedTargets));
            request.dialog = dialog;
            let confirmed = false;
            await new Promise(resolve => {
                dialog.connect('destroy', () => resolve());
                dialog.addButton({
                    label: '复制命令',
                    action: () => {
                        St.Clipboard.get_default().set_text(St.ClipboardType.CLIPBOARD, command);
                        dialog.close();
                    },
                });
                dialog.addButton({
                    label: '关闭',
                    key: Clutter.KEY_Escape,
                    action: () => dialog.close(),
                });
                if (encodedTargets) {
                    dialog.addButton({
                        label: '卸载',
                        action: () => {
                            confirmed = true;
                            dialog.close();
                        },
                    });
                }
                if (!dialog.open())
                    dialog.destroy();
            });
            if (confirmed && this._request === request)
                await executeRemoval(command);
        } catch (error) {
            if (this._request === request)
                Main.notifyError('gnome-uninstall', error.message);
        } finally {
            if (this._request === request)
                this._request = null;
        }
    }

    disable() {
        const request = this._request;
        this._request = null;
        request?.dialog?.close();
        this._injections?.clear();
        this._injections = null;
        for (const {item} of this._items?.values() ?? [])
            item.destroy();
        this._items = null;
    }
}
