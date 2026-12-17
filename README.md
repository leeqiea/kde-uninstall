# KDE Uninstall

KDE Uninstall 是一个给 KDE Plasma 和 GNOME 应用启动器添加“卸载”右键按钮的小工具。

安装后，在 KDE Plasma 的应用启动器中右键点击“卸载”，可在确认框中查看目标并确认执行。GNOME 的应用菜单允许复制卸载命令，也能在确认后直接执行文件卸载。

新版不会再给每个应用 `.desktop` 文件写入 `Actions=`，所以不会在底部任务管理器或图标任务管理器的右键菜单里显示“卸载”。如果之前运行过旧版安装，新版 `--install` 会自动清理旧版写入的任务栏菜单项。

## 支持的应用来源

识别顺序如下，命中一个就停止：

1. **Flatpak**：通过启动器的运行命令、`X-Flatpak` 和导出文件核对已安装记录。只有安装位置、架构和分支能唯一确定时才生成命令，保留按应用 ID 共用的数据
2. **Snap**：通过 `X-SnapInstanceName`、snapd 目录、`/snap/bin/xxx` 或 `snap run xxx` 识别，命令先用 `snap save` 创建手动快照，再卸载软件。重新安装后可以通过 `snap restore` 恢复配置
3. **Steam 游戏**：通过 `steam://uninstall/<id>` 打开卸载界面，在 Steam 客户端中确认
4. **系统包**：pacman、apt/dpkg、rpm/dnf/zypper、xbps、apk、eopkg。查询启动器、符号链接目标和实际程序文件。同名系统启动器必须指向同一个程序，才用于判断包归属
5. **浏览器网页应用**：带 `--app-id=`/`--app=` 的启动器只删启动器和图标，不会卸载浏览器
6. **Wine 程序**：打开对应前缀的 `wine uninstaller`，在其中选择应用并确认卸载
7. **pipx**：程序位于 pipx venv 中时执行 `pipx uninstall`
8. **AppImage**：家目录、`/opt`、`/usr/local` 下任意位置的 `.AppImage`
9. **未知来源**：可确认程序路径时，删除通过校验的单个程序文件，或删除 `/opt` 下确认只属于该应用的解压目录
10. **仅清理启动器**：程序已经不存在、`Exec=` 无法解析，或程序文件无法安全删除时，只列出启动器

Flatpak 版 Steam 的游戏快捷方式会交给该 Steam 客户端确认。受支持的 Flatpak 浏览器创建的网页应用只清理启动器和专用图标。

`java -jar x.jar`、`python3 x.py`、`node`、`electron`、`wine x.exe`、`appimage-run` 等解释器启动的应用，会以被运行的文件作为卸载目标，**不会**把 java、python、wine 等运行时当作应用卸载。`gamemoderun`、`prime-run`、`mangohud`、`firejail` 等包装命令会被跳过。

`Exec=` 只做静态解析，不会执行。

### 删除范围

AppImage 以程序文件为目标。识别 `/opt` 解压安装时，会跟踪 PATH、符号链接和包装脚本中的绝对命令路径。启动命令失效时，也会检查 `TryExec=`、`Icon=`、`Path=` 和同一用户正在运行的程序。

只有目录名、程序身份和目录内容一致，且目录树没有系统包归属时，才会删除完整安装目录。像 `/opt/google` 这样的厂商目录只检查其应用子目录。公共目录或包含多个应用的目录仍只考虑已确认的单个程序文件。

删除 AppImage、独立程序文件或整个安装目录时，会一并清理本次选中且通过安全校验的 `.desktop` 启动器。删除单个程序文件时，也会清理启动命令中指向该文件且通过校验的符号链接。其他启动器、安装目录外的图标和用户配置会保留。找不到可安全删除的程序时，可单独清理启动器。

桌面确认框会列出待删除的文件或目录。文件卸载由 `kde-uninstall --remove-paths` 执行，程序在删除前会重新校验目标及包归属。整目录删除还会重新核对启动器和目录内容。归属明确的系统包使用包管理器的常规卸载命令，保留配置并避免请求递归清理依赖。

## 构建

构建需要 Qt 6 或 Qt 5 的 Widgets 开发库。

```bash
cmake -S . -B build
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

测试覆盖 AppImage、未知来源程序、配置保留、解释器负载、网页应用、Steam/Wine/Flatpak 启动器、包归属判断和路径校验。如果系统安装了 `bwrap`，测试还会在隔离的 `/opt` 中验证路径追踪、整目录删除和删除前复核。该测试需要允许用户命名空间。

## 添加“卸载”按钮

### GNOME Shell 51

在 GNOME 会话中运行 `./build/kde-uninstall --install` 会安装 GNOME Shell 扩展。只安装 GNOME 集成可以运行：

```bash
./build/kde-uninstall --install-gnome
```

GNOME 后端安装到 `~/.local/bin/gnome-uninstall`，扩展安装到 `${XDG_DATA_HOME:-$HOME/.local/share}/gnome-shell/extensions/kde-uninstall@local`。首次安装或更新后，注销并重新登录。如果扩展尚未启用，运行：

```bash
gnome-extensions enable kde-uninstall@local
```

打开“显示应用”，右键应用图标，「卸载」会显示在菜单末尾。点击后可直接复制卸载命令。

### KDE Plasma

```bash
./build/kde-uninstall --install
```

执行后程序会写入：

- `~/.local/bin/kde-uninstall`
- `~/.local/share/plasma/kickeractions/kde-uninstall.desktop`

然后打开 KDE 应用启动器，右键某个应用，菜单中会出现“卸载”。底部任务管理器或图标任务管理器的右键菜单不会显示这个按钮。

如果菜单没有立即刷新，可以运行：

```bash
kbuildsycoca6 --noincremental
```

KDE 5 使用：

```bash
kbuildsycoca5 --noincremental
```

## 移除“卸载”按钮

```bash
~/.local/bin/kde-uninstall --restore
```

GNOME 也可以运行 `~/.local/bin/gnome-uninstall --restore`。这会移除本工具安装的 Plasma 启动器动作和 GNOME Shell 扩展，并清理旧版曾经写入的用户级 `.desktop` 动作。

## 使用说明

正常使用只需要运行一次安装命令：

```bash
./build/kde-uninstall --install
```

之后通过应用启动器右键菜单查看命令。Plasma 确认卸载后会执行所显示的命令。需要交互的包管理器会打开终端，请在终端内审阅卸载详情。也可以直接在终端生成命令：

```bash
./build/kde-uninstall --print-uninstall-command /path/to/app.desktop
```

Steam 和 Wine 的命令会打开各自的卸载界面。

## 注意事项

安装菜单集成只写当前用户目录，不修改 KDE Plasma 源码。运行涉及系统包或系统目录的卸载命令时，可能需要通过 `pkexec` 或 `sudo` 提权。

Plasma 通过 `plasma/kickeractions` 添加按钮，不同启动器样式中的具体排序由 Plasma 决定。GNOME 通过 Shell 扩展向应用菜单添加按钮。
