#include "kde_uninstall/package_manager.h"

#include "kde_uninstall/command.h"
#include "kde_uninstall/constants.h"
#include "kde_uninstall/desktop_file.h"
#include "kde_uninstall/paths.h"
#include "kde_uninstall/string_utils.h"
#include "remove_files_script.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace kde_uninstall {

using Env = std::map<std::string, std::optional<std::string>>;

// ---------------------------------------------------------------------------
// 解析 Exec= 字段。只解析内容，绝不执行启动命令来查找安装位置。
// ---------------------------------------------------------------------------

std::vector<std::string> parseDesktopExec(const std::string &exec) {
    std::vector<std::string> tokens;
    std::string current;
    char quote = 0;
    bool escaped = false;
    bool started = false;
    for (char c : exec) {
        if (escaped) {
            current.push_back(c);
            escaped = false;
        } else if (c == '\\' && quote != '\'') {
            escaped = true;
            started = true;
        } else if ((c == '"' || c == '\'') && (!quote || quote == c)) {
            quote = quote ? 0 : c;
            started = true;
        } else if (std::isspace(static_cast<unsigned char>(c)) && !quote) {
            if (started) {
                tokens.push_back(current);
                current.clear();
                started = false;
            }
        } else {
            current.push_back(c);
            started = true;
        }
    }
    if (quote || escaped) {
        return {};
    }
    if (started) {
        tokens.push_back(current);
    }
    return tokens;
}

bool looksLikeEnvAssignment(const std::string &token) {
    auto eq = token.find('=');
    if (eq == std::string::npos || eq == 0 ||
        !(std::isalpha(static_cast<unsigned char>(token[0])) || token[0] == '_')) {
        return false;
    }
    for (std::size_t i = 1; i < eq; ++i) {
        unsigned char c = token[i];
        if (!(std::isalnum(c) || c == '_')) {
            return false;
        }
    }
    return true;
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

// 只改变实际程序运行方式的包装命令。
bool isTransparentWrapper(const std::string &name) {
    static const std::set<std::string> names = {
        "gamemoderun", "prime-run", "mangohud", "nohup", "firejail", "optirun", "primusrun", "pvkrun", "strangle"};
    return names.count(lowerAscii(name)) != 0;
}

// 跳过 env、shell 等包装命令，返回从实际程序开始的命令词元。
std::optional<std::vector<std::string>> commandFromTokens(const std::vector<std::string> &tokens,
                                                          Env &env,
                                                          int depth = 0) {
    if (depth > 4) {
        return std::nullopt;
    }
    auto take = [&env](const std::string &token) {
        auto eq = token.find('=');
        env[token.substr(0, eq)] = token.substr(eq + 1);
    };
    std::size_t i = 0;
    while (i < tokens.size() && looksLikeEnvAssignment(tokens[i])) {
        take(tokens[i++]);
    }
    if (i == tokens.size() || tokens[i].empty() || tokens[i][0] == '%') {
        return std::nullopt;
    }
    const std::string name = basenameOf(tokens[i]);
    if (name == "env") {
        ++i;
        while (i < tokens.size()) {
            const auto &arg = tokens[i];
            if (arg == "--") {
                ++i;
                break;
            }
            if (looksLikeEnvAssignment(arg)) {
                take(arg);
                ++i;
            } else if (arg == "-i" || arg == "--ignore-environment") {
                env.clear();
                env["PATH"] = std::nullopt;
                ++i;
            } else if (arg == "-u" || arg == "--unset" || startsWith(arg, "--unset=")) {
                std::string key;
                if (startsWith(arg, "--unset=")) {
                    key = arg.substr(sizeof("--unset=") - 1);
                } else {
                    if (++i == tokens.size()) {
                        return std::nullopt;
                    }
                    key = tokens[i];
                }
                env[key] = std::nullopt;
                ++i;
            } else if (!arg.empty() && arg[0] == '-') {
                return std::nullopt;
            } else {
                break;
            }
        }
    } else if (name == "sh" || name == "bash" || name == "dash" || name == "zsh") {
        ++i;
        if (i < tokens.size() && (tokens[i] == "-c" || tokens[i] == "-lc")) {
            if (++i == tokens.size()) {
                return std::nullopt;
            }
            auto script = trim(tokens[i]);
            if (endsWith(script, " \"$@\"")) {
                script.resize(script.size() - (sizeof(" \"$@\"") - 1));
            }
            if (script.find_first_of(";&|<>`$\n\r") != std::string::npos) {
                return std::nullopt;
            }
            auto command = parseDesktopExec(script);
            if (!command.empty() && command.front() == "exec") {
                command.erase(command.begin());
            }
            return commandFromTokens(command, env, depth + 1);
        }
        if (i < tokens.size() && tokens[i] == "--") {
            ++i;
        }
        if (i == tokens.size() || tokens[i].empty() || tokens[i][0] == '-') {
            return std::nullopt;
        }
    } else if (isTransparentWrapper(name)) {
        ++i;
        while (i < tokens.size() && startsWith(tokens[i], "--") && tokens[i].find('=') != std::string::npos) {
            ++i;
        }
        if (i < tokens.size() && tokens[i] == "--") {
            ++i;
        } else if (i < tokens.size() && startsWith(tokens[i], "-")) {
            return std::nullopt;
        }
    } else {
        return std::vector<std::string>(tokens.begin() + static_cast<std::ptrdiff_t>(i), tokens.end());
    }
    return commandFromTokens(std::vector<std::string>(tokens.begin() + static_cast<std::ptrdiff_t>(i), tokens.end()),
                             env, depth + 1);
}

std::optional<std::string> executableFromDesktopExec(const std::string &exec) {
    Env env;
    auto command = commandFromTokens(parseDesktopExec(exec), env);
    if (!command) {
        return std::nullopt;
    }
    return command->front();
}

// ---------------------------------------------------------------------------
// 查询系统软件包归属
// ---------------------------------------------------------------------------

std::optional<std::string> firstPackageFromDpkgOutput(const std::string &output) {
    std::string line = firstLine(output);
    auto colon = line.find(": ");
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    std::string packages = line.substr(0, colon);
    auto comma = packages.find(',');
    if (comma != std::string::npos) {
        packages = packages.substr(0, comma);
    }
    packages = trim(packages);
    return packages.empty() ? std::nullopt : std::optional<std::string>(packages);
}

std::optional<std::string> firstPackageFromApkOutput(const std::string &output) {
    std::string line = firstLine(output);
    auto colon = line.find(':');
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    std::string pkg = trim(line.substr(0, colon));
    return pkg.empty() ? std::nullopt : std::optional<std::string>(pkg);
}

std::optional<std::string> firstPackageFromEopkgOutput(const std::string &output) {
    for (const auto &rawLine : split(output, '\n')) {
        std::string line = trim(rawLine);
        if (startsWith(line, "Package ")) {
            auto parts = split(line, ' ');
            if (parts.size() >= 2) {
                return parts[1];
            }
        }
    }
    return std::nullopt;
}

std::optional<std::pair<std::string, std::string>> nativeOwnerForPath(const fs::path &path,
                                                                     bool checkPacman = true) {
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        return std::nullopt;
    }
    std::string p = path.string();

    if (checkPacman && commandExists("pacman")) {
        auto result = runCapture({"pacman", "-Qqo", p});
        if (result.exitCode == 0 && !firstLine(result.output).empty()) {
            return std::make_pair("pacman", firstLine(result.output));
        }
    }
    if (commandExists("dpkg-query")) {
        auto result = runCapture({"dpkg-query", "-S", p});
        if (result.exitCode == 0) {
            if (auto pkg = firstPackageFromDpkgOutput(result.output)) {
                return std::make_pair("apt", *pkg);
            }
        }
    }
    if (commandExists("rpm")) {
        auto result = runCapture({"rpm", "-qf", "--queryformat", "%{NAME}\n", p});
        if (result.exitCode == 0 && !firstLine(result.output).empty()) {
            return std::make_pair("rpm", firstLine(result.output));
        }
    }
    if (commandExists("xbps-query")) {
        std::string pattern;
        for (char c : p) {
            if (c == '*' || c == '?' || c == '[' || c == '\\') {
                pattern += '\\';
            }
            pattern += c;
        }
        auto result = runCapture({"xbps-query", "-o", pattern});
        auto line = firstLine(result.output);
        if (auto separator = line.find(": "); result.exitCode == 0 && separator != std::string::npos) {
            auto name = runCapture({"xbps-uhelper", "getpkgname", line.substr(0, separator)});
            if (name.exitCode == 0 && !firstLine(name.output).empty()) {
                return std::make_pair("xbps", firstLine(name.output));
            }
        }
    }
    if (commandExists("apk")) {
        auto result = runCapture({"apk", "info", "--who-owns", p});
        if (result.exitCode == 0) {
            if (auto pkg = firstPackageFromApkOutput(result.output)) {
                return std::make_pair("apk", *pkg);
            }
        }
    }
    if (commandExists("eopkg")) {
        auto result = runCapture({"eopkg", "search-file", p});
        if (result.exitCode == 0) {
            if (auto pkg = firstPackageFromEopkgOutput(result.output)) {
                return std::make_pair("eopkg", *pkg);
            }
        }
    }

    return std::nullopt;
}

std::vector<std::string> withAdminPrivileges(std::vector<std::string> command) {
    if (::geteuid() == 0) {
        return command;
    }
    command.insert(command.begin(), commandExists("pkexec") ? "pkexec" : "sudo");
    return command;
}

// ---------------------------------------------------------------------------
// 路径处理辅助函数
// ---------------------------------------------------------------------------

// 保留 ASCII 字母、数字和所有非 ASCII 字节，确保中日韩名称仍可匹配。
std::string identityToken(const std::string &value) {
    std::string result;
    for (unsigned char c : lowerAscii(value)) {
        if (std::isalnum(c) || c >= 0x80) {
            result.push_back(static_cast<char>(c));
        }
    }
    return result;
}

// 例如，将 “Obsidian-1.5.3-x86_64” 简化为 “Obsidian”，将 “foo_v2” 简化为 “foo”。
std::string stripVersion(std::string value) {
    std::string lowered = lowerAscii(value);
    for (const char *suffix : {"-x86_64", "_x86_64", ".x86_64", "-amd64", "_amd64", "-x64", "-aarch64",
                               "-arm64", "-linux", "_linux"}) {
        auto pos = lowered.find(suffix);
        if (pos != std::string::npos && pos > 0) {
            value.resize(pos);
            lowered.resize(pos);
        }
    }
    for (std::size_t i = 1; i < value.size(); ++i) {
        char c = value[i];
        if (c != '-' && c != '_' && c != '.' && c != ' ') {
            continue;
        }
        std::size_t j = i + 1;
        if (j < value.size() && (value[j] == 'v' || value[j] == 'V')) {
            ++j;
        }
        if (j < value.size() && std::isdigit(static_cast<unsigned char>(value[j]))) {
            value.resize(i);
            break;
        }
    }
    return value;
}

bool extensionEquals(const fs::path &path, const std::string &extension) {
    return lowerAscii(path.extension().string()) == lowerAscii(extension);
}

bool hasAnyExtension(const fs::path &path, const std::vector<std::string> &extensions) {
    for (const auto &extension : extensions) {
        if (extensionEquals(path, extension)) {
            return true;
        }
    }
    return false;
}

bool lexicallyUnderOrEqual(const fs::path &path, const fs::path &root) {
    fs::path p = path.lexically_normal();
    fs::path r = root.lexically_normal();
    if (!p.is_absolute() || !r.is_absolute()) {
        return false;
    }
    auto pit = p.begin();
    auto rit = r.begin();
    for (; rit != r.end(); ++rit, ++pit) {
        if (pit == p.end() || *pit != *rit) {
            return false;
        }
    }
    return true;
}

bool lexicallyInside(const fs::path &path, const fs::path &root) {
    fs::path p = path.lexically_normal();
    fs::path r = root.lexically_normal();
    if (!lexicallyUnderOrEqual(p, r)) {
        return false;
    }
    return std::distance(p.begin(), p.end()) > std::distance(r.begin(), r.end());
}

bool isFileOrSymlink(const fs::path &path) {
    std::error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (ec) {
        return false;
    }
    return fs::is_regular_file(status) || fs::is_symlink(status);
}

bool hasContainedParent(const fs::path &path, const fs::path &root) {
    return lexicallyInside(path, root) &&
           lexicallyUnderOrEqual(canonicalIfPossible(path.parent_path()), canonicalIfPossible(root));
}

fs::path canonicalNormal(const fs::path &path) {
    return canonicalIfPossible(path).lexically_normal();
}

std::vector<fs::path> canonicalAll(std::vector<fs::path> paths) {
    std::vector<fs::path> result;
    for (const auto &path : paths) {
        auto canonical = canonicalNormal(path);
        if (std::find(result.begin(), result.end(), canonical) == result.end()) {
            result.push_back(canonical);
        }
    }
    return result;
}

bool isPublicDirName(const std::string &name) {
    static const std::set<std::string> publicNames = {
        "bin", "sbin", "share", "lib", "lib32", "lib64", "libx32", "libexec", "etc", "include", "var",
        "tmp", "cache", "doc", "docs", "man", "src", "local", "opt"};
    return publicNames.count(lowerAscii(name)) != 0;
}

bool isNamedContainer(const fs::path &path) {
    static const std::set<std::string> vendors = {"google", "jetbrains", "microsoft"};
    return vendors.count(lowerAscii(path.string())) != 0;
}

std::map<std::string, fs::path> xdgUserDirMap(const fs::path &home) {
    std::map<std::string, fs::path> dirs = {
        {"DESKTOP", home / "Desktop"},     {"DOWNLOAD", home / "Downloads"}, {"DOCUMENTS", home / "Documents"},
        {"MUSIC", home / "Music"},         {"PICTURES", home / "Pictures"},  {"VIDEOS", home / "Videos"},
        {"TEMPLATES", home / "Templates"}, {"PUBLICSHARE", home / "Public"}};
    std::error_code ec;
    fs::path config = home / ".config" / "user-dirs.dirs";
    if (!fs::exists(config, ec)) {
        return dirs;
    }
    try {
        for (const auto &raw : readLines(config)) {
            std::string line = trim(raw);
            if (!startsWith(line, "XDG_") || line.find("_DIR=") == std::string::npos) {
                continue;
            }
            auto eq = line.find('=');
            std::string key = line.substr(4, line.find("_DIR=") - 4);
            std::string value = trim(line.substr(eq + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                value = value.substr(1, value.size() - 2);
            }
            if (startsWith(value, "$HOME/")) {
                dirs[key] = home / value.substr(6);
            } else if (fs::path(value).is_absolute() && lexicallyInside(value, home)) {
                dirs[key] = fs::path(value);
            }
        }
    } catch (const std::exception &) {
    }
    return dirs;
}

// ---------------------------------------------------------------------------
// 带安全检查的删除程序也会执行这些检查。
// ---------------------------------------------------------------------------

bool isAllowedLooseLocation(const fs::path &path, const fs::path &ownerHome, const fs::path &ownerDataHome) {
    const auto home = canonicalNormal(ownerHome);
    if (lexicallyInside(path, home) || lexicallyInside(path, canonicalNormal(ownerDataHome))) {
        for (const auto &secret : {home / ".ssh", home / ".gnupg", home / ".pki"}) {
            if (lexicallyUnderOrEqual(path, secret)) {
                return false;
            }
        }
        return true;
    }
    return lexicallyInside(path, "/opt") || lexicallyInside(path, "/usr/local");
}

bool isUserSettingsPath(const fs::path &path, const fs::path &ownerHome) {
    const auto home = canonicalNormal(ownerHome);
    if (path.parent_path() == home && startsWith(path.filename().string(), ".")) {
        return true;
    }
    for (const auto &dir : {home / ".config", home / ".cache", home / ".local/state", home / ".var"}) {
        if (lexicallyUnderOrEqual(path, canonicalNormal(dir))) {
            return true;
        }
    }
    for (const auto *name : {"XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"}) {
        if (const char *dir = std::getenv(name); dir && fs::path(dir).is_absolute() &&
            lexicallyUnderOrEqual(path, canonicalNormal(dir))) {
            return true;
        }
    }
    return false;
}

// 一个不属于任何软件包的独立程序文件，或指向它的链接。
bool isSafeLooseFile(const fs::path &path,
                     const fs::path &ownerHome,
                     const fs::path &ownerDataHome,
                     bool requireExecutable) {
    const fs::path normalized = path.lexically_normal();
    if (!normalized.is_absolute() || !isFileOrSymlink(normalized) ||
        canonicalNormal(normalized.parent_path()) != normalized.parent_path() ||
        !isAllowedLooseLocation(normalized, ownerHome, ownerDataHome) || isUserSettingsPath(normalized, ownerHome)) {
        return false;
    }
    std::error_code ec;
    auto status = fs::status(normalized, ec);
    if (!ec && fs::exists(status)) {
        if (!fs::is_regular_file(status)) {
            return false;
        }
        const auto exec = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
        if (requireExecutable && (status.permissions() & exec) == fs::perms::none) {
            return false;
        }
    }
    return !nativeOwnerForPath(normalized).has_value();
}

bool isSafeAppImagePath(const fs::path &path, const fs::path &ownerHome, const fs::path &ownerDataHome) {
    return extensionEquals(path, ".appimage") && isSafeLooseFile(path, ownerHome, ownerDataHome, false);
}

bool isSafeDesktopPath(const fs::path &path,
                       const fs::path &ownerHome,
                       const fs::path &ownerDataHome,
                       bool allowSystemDesktop) {
    fs::path normalized = path.lexically_normal();
    if (!normalized.is_absolute() || !extensionEquals(normalized, ".desktop")) {
        return false;
    }
    if (fs::exists(normalized) && !isFileOrSymlink(normalized)) {
        return false;
    }

    if (hasContainedParent(normalized, ownerDataHome / "applications") ||
        hasContainedParent(normalized, ownerHome / ".local" / "share" / "applications") ||
        hasContainedParent(normalized, ownerHome / ".config" / "autostart") ||
        hasContainedParent(normalized, xdgUserDirMap(ownerHome)["DESKTOP"])) {
        return true;
    }

    if (!allowSystemDesktop) {
        return false;
    }

    if (hasContainedParent(normalized, fs::path("/usr/share/applications")) ||
        hasContainedParent(normalized, fs::path("/usr/local/share/applications"))) {
        return !fs::exists(normalized) || !nativeOwnerForPath(normalized).has_value();
    }

    return false;
}

bool hasIconExtension(const fs::path &path) {
    return hasAnyExtension(path, {".png", ".svg", ".svgz", ".xpm", ".ico", ".webp"});
}

bool isSystemIconPath(const fs::path &path) {
    return lexicallyInside(path, fs::path("/usr/share/icons")) ||
           lexicallyInside(path, fs::path("/usr/share/pixmaps")) ||
           lexicallyInside(path, fs::path("/usr/local/share/icons")) ||
           lexicallyInside(path, fs::path("/usr/local/share/pixmaps"));
}

bool isSafeIconPath(const fs::path &path, const fs::path &ownerHome, const fs::path &ownerDataHome) {
    fs::path normalized = path.lexically_normal();
    if (!normalized.is_absolute() || !hasIconExtension(normalized)) {
        return false;
    }
    if (fs::exists(normalized) && !isFileOrSymlink(normalized)) {
        return false;
    }

    if (hasContainedParent(normalized, ownerDataHome / "icons") ||
        hasContainedParent(normalized, ownerDataHome / "pixmaps") ||
        hasContainedParent(normalized, ownerHome / ".local" / "share" / "icons") ||
        hasContainedParent(normalized, ownerHome / ".local" / "share" / "pixmaps") ||
        hasContainedParent(normalized, ownerHome / "Applications")) {
        return true;
    }

    if (lexicallyInside(normalized, fs::path("/opt"))) {
        fs::path rel = normalized.lexically_relative(fs::path("/opt"));
        auto first = rel.begin();
        return first != rel.end() && !isPublicDirName(first->string()) &&
               canonicalIfPossible(normalized.parent_path()) == normalized.parent_path() &&
               (!fs::exists(normalized) || !nativeOwnerForPath(normalized).has_value());
    }

    if (isSystemIconPath(normalized)) {
        return canonicalIfPossible(normalized.parent_path()) == normalized.parent_path() &&
               (!fs::exists(normalized) || !nativeOwnerForPath(normalized).has_value());
    }

    return false;
}

std::vector<fs::path> commandLinkRoots(const fs::path &ownerHome) {
    return {ownerHome / ".local/bin", ownerHome / "bin", "/usr/local/bin",
            "/usr/local/sbin", "/usr/bin", "/opt/bin"};
}

bool isSafeCommandLink(const fs::path &path, const fs::path &ownerHome, const fs::path &ownerDataHome) {
    const auto normalized = path.lexically_normal();
    const auto roots = commandLinkRoots(ownerHome);
    if ((std::find(roots.begin(), roots.end(), normalized.parent_path()) == roots.end() &&
         !isAllowedLooseLocation(normalized, ownerHome, ownerDataHome)) ||
        canonicalIfPossible(normalized.parent_path()) != normalized.parent_path()) {
        return false;
    }
    std::error_code ec;
    return fs::is_symlink(fs::symlink_status(normalized, ec)) &&
           !nativeOwnerForPath(normalized).has_value();
}

bool pointsToApplication(const fs::path &path, const fs::path &application) {
    return canonicalNormal(path) == application;
}

bool isApplicationKind(const std::string &kind) {
    return kind == "appimage" || kind == "file";
}

// ---------------------------------------------------------------------------
// 分析启动器
// ---------------------------------------------------------------------------

bool isWineName(const std::string &name) {
    const auto n = lowerAscii(name);
    return n == "wine" || n == "wine64" || n == "wine-stable" || n == "wine-staging" || n == "wine-devel";
}

// 这些运行时负责运行应用文件，运行时软件包不属于应用本身。
bool isInterpreterName(const std::string &name) {
    static const std::set<std::string> names = {
        "java", "javaw", "node", "nodejs", "mono", "dotnet", "perl", "ruby", "php", "lua", "luajit", "love",
        "gjs", "qmlscene", "qml", "appimage-run", "steam-run", "tclsh", "wish", "godot", "godot4", "box64"};
    const auto n = lowerAscii(name);
    return names.count(n) || isWineName(n) || startsWith(n, "python") || startsWith(n, "pypy") ||
           startsWith(n, "electron") || startsWith(n, "java-");
}

// 这些程序负责打开其他内容，无法据此识别应用本身。
bool isLauncherToolName(const std::string &name) {
    static const std::set<std::string> names = {
        "flatpak", "snap", "steam", "xdg-open", "gtk-launch", "gtk4-launch", "gio", "kioclient", "kioclient5",
        "kioclient6", "kstart", "kstart5", "kstart6", "exo-open", "kde-open", "kde-open5", "kde-open6",
        "lutris", "heroic", "bottles", "bottles-cli", "pkexec", "sudo", "kdesu", "kdesudo", "systemd-run",
        "firefoxpwa", "nice", "ionice", "taskset", "bwrap", "distrobox", "toolbox", "konsole", "xterm",
        "gnome-terminal", "kitty", "alacritty"};
    return names.count(lowerAscii(name)) != 0;
}

struct LaunchInfo {
    std::vector<std::string> command; // 从实际程序开始
    Env env;
    std::optional<fs::path> program;  // 通过 PATH 查找，未规范化
    std::optional<fs::path> payload;  // 由解释器执行的文件
    bool sharedProgram = false;       // 解释器或启动工具
    bool webApp = false;
};

std::optional<fs::path> resolveCommandPath(const std::string &command,
                                           const std::vector<std::string> &lines,
                                           bool searchPath,
                                           const std::string *searchDirectories = nullptr,
                                           bool strictPath = true) {
    fs::path path(command);
    if (path.is_absolute()) {
        return path;
    }
    std::optional<fs::path> workingDir;
    if (auto value = getKey(lines, "Desktop Entry", "Path"); value && fs::path(trim(*value)).is_absolute()) {
        workingDir = fs::path(trim(*value));
    }
    if (command.find('/') != std::string::npos || !searchPath) {
        if (workingDir) {
            return *workingDir / path;
        }
        return std::nullopt;
    }
    if (searchDirectories) {
        for (const auto &entry : split(*searchDirectories, ':')) {
            if (!fs::path(entry).is_absolute()) {
                if (strictPath) {
                    return std::nullopt;
                }
                continue;
            }
            if (auto resolved = findExecutable((fs::path(entry) / path).string())) {
                return fs::path(*resolved);
            }
        }
        return std::nullopt;
    }
    if (auto resolved = findExecutable(command)) {
        return fs::path(*resolved);
    }
    return std::nullopt;
}

std::optional<std::string> interpreterPayloadArg(const std::vector<std::string> &command,
                                                 const std::string &interpreter) {
    const auto name = lowerAscii(interpreter);
    const bool python = startsWith(name, "python") || startsWith(name, "pypy");
    const bool java = name == "java" || name == "javaw" || startsWith(name, "java-");
    static const std::set<std::string> pythonSwitches = {
        "-B", "-E", "-I", "-O", "-OO", "-P", "-S", "-s", "-u", "-v"};
    for (std::size_t i = 1; i < command.size(); ++i) {
        const auto &arg = command[i];
        if (arg.empty() || arg[0] == '%') {
            return std::nullopt;
        }
        if ((java && arg == "-jar") || (!java && arg == "--")) {
            return i + 1 < command.size() ? std::optional<std::string>(command[i + 1]) : std::nullopt;
        }
        if ((java && (arg == "-cp" || arg == "-classpath" || arg == "--class-path")) ||
            (python && (arg == "-W" || arg == "-X"))) {
            ++i;
            continue;
        }
        if (python && (pythonSwitches.count(arg) || startsWith(arg, "-W") || startsWith(arg, "-X"))) {
            continue;
        }
        if (java && (startsWith(arg, "-D") || startsWith(arg, "-X"))) {
            continue;
        }
        return !java && arg[0] != '-' ? std::optional<std::string>(arg) : std::nullopt;
    }
    return std::nullopt;
}

std::optional<LaunchInfo> launchInfo(const std::vector<std::string> &lines,
                                    const std::string *desktopPathEnv = nullptr) {
    auto exec = getKey(lines, "Desktop Entry", "Exec");
    if (!exec) {
        return std::nullopt;
    }
    LaunchInfo info;
    auto command = commandFromTokens(parseDesktopExec(*exec), info.env);
    if (!command) {
        return std::nullopt;
    }
    info.command = *command;
    for (const auto &token : info.command) {
        if (startsWith(token, "--app-id=") || startsWith(token, "--app=")) {
            info.webApp = true;
        }
    }
    std::optional<std::string> searchPath;
    if (auto it = info.env.find("PATH"); it != info.env.end()) {
        searchPath = it->second.value_or("");
    }
    info.program = resolveCommandPath(info.command.front(), lines, true,
                                      searchPath ? &*searchPath : desktopPathEnv, searchPath.has_value());
    const auto name = basenameOf(info.command.front());
    const auto resolvedName = info.program ? canonicalNormal(*info.program).filename().string() : name;
    const auto &interpreter = isInterpreterName(name) ? name : resolvedName;
    if (isInterpreterName(interpreter)) {
        info.sharedProgram = true;
        if (auto arg = interpreterPayloadArg(info.command, interpreter)) {
            std::error_code ec;
            if (auto path = resolveCommandPath(*arg, lines, false); path && fs::is_regular_file(*path, ec)) {
                info.payload = path;
            }
        }
    } else if (isLauncherToolName(name) || isLauncherToolName(resolvedName) || info.webApp) {
        info.sharedProgram = true;
        info.webApp = info.webApp || lowerAscii(name) == "firefoxpwa" || lowerAscii(resolvedName) == "firefoxpwa";
    }
    return info;
}

// 如果能确定应用对应的文件，则返回该文件。
std::optional<fs::path> applicationFile(const LaunchInfo &info) {
    if (info.payload) {
        return info.payload;
    }
    if (!info.sharedProgram) {
        return info.program;
    }
    return std::nullopt;
}

std::optional<fs::path> applicationFileForDesktop(const std::vector<std::string> &lines) {
    auto info = launchInfo(lines);
    return info ? applicationFile(*info) : std::nullopt;
}

// 供只需要解析后程序路径的调用方使用。
std::optional<fs::path> desktopExecPath(const std::vector<std::string> &lines) {
    auto info = launchInfo(lines);
    return info ? info->program : std::nullopt;
}

// ---------------------------------------------------------------------------
// 收集卸载目标
// ---------------------------------------------------------------------------

void addRemovalTarget(std::vector<RemovalTarget> &targets,
                      const std::string &kind,
                      const fs::path &path) {
    std::string normalized = path.lexically_normal().string();
    for (const auto &target : targets) {
        if (target.path == normalized) {
            return;
        }
    }
    targets.push_back(RemovalTarget{kind, normalized});
}

bool iconLooksAppSpecific(const fs::path &path, const std::vector<std::string> &identities) {
    std::string iconId = identityToken(path.stem().string());
    if (iconId.size() < 3) {
        return false;
    }
    for (const auto &id : identities) {
        if (id.size() < 3) {
            continue;
        }
        if (iconId == id) {
            return true;
        }
        if (iconId.size() >= 4 && id.size() >= 4 &&
            (iconId.find(id) != std::string::npos || id.find(iconId) != std::string::npos)) {
            return true;
        }
    }
    return false;
}

struct PlanContext {
    std::vector<std::string> lines;
    fs::path desktopPath;
    fs::path sourcePath;
    std::string displayName;
    std::optional<LaunchInfo> launch;
    fs::path home;
    fs::path dataHome;
    std::string pathEnv;
};

std::vector<std::string> appIdentities(const PlanContext &ctx,
                                       const std::optional<fs::path> &application) {
    std::vector<std::string> identities;
    auto add = [&identities](const std::string &value) {
        for (const auto &candidate : {value, stripVersion(value)}) {
            std::string id = identityToken(candidate);
            if (!id.empty() && std::find(identities.begin(), identities.end(), id) == identities.end()) {
                identities.push_back(id);
            }
        }
    };
    for (const auto &desktop : {ctx.desktopPath, ctx.sourcePath}) {
        const auto stem = desktop.stem().string();
        add(stem);
        // org.example.App 等反向 DNS 格式的标识符也能匹配 “App”。
        if (std::count(stem.begin(), stem.end(), '.') >= 2) {
            add(stem.substr(stem.rfind('.') + 1));
        }
    }
    add(ctx.displayName);
    if (auto name = getKey(ctx.lines, "Desktop Entry", "Name")) {
        add(trim(*name));
    }
    if (auto wmClass = getKey(ctx.lines, "Desktop Entry", "StartupWMClass")) {
        add(trim(*wmClass));
    }
    if (ctx.launch && ctx.launch->program && !ctx.launch->sharedProgram) {
        add(ctx.launch->program->stem().string());
    }
    if (application) {
        add(application->stem().string());
        add(canonicalIfPossible(*application).stem().string());
    }
    return identities;
}

// /opt 下只允许选中独立应用，厂商目录本身不能成为卸载目标。
std::optional<fs::path> optDirectoryFor(const fs::path &path, bool allowDirectoryItself = false) {
    const fs::path opt = "/opt";
    if (!lexicallyInside(path, opt)) {
        return std::nullopt;
    }
    const auto relative = path.lexically_relative(opt);
    auto part = relative.begin();
    fs::path directory = opt / *part++;
    if (isNamedContainer(directory.filename())) {
        if (part == relative.end()) {
            return std::nullopt;
        }
        directory /= *part++;
    }
    if (isPublicDirName(directory.filename().string()) || startsWith(directory.filename().string(), ".") ||
        (!allowDirectoryItself && part == relative.end())) {
        return std::nullopt;
    }
    return directory;
}

std::optional<fs::path> canonicalFile(const fs::path &path) {
    std::error_code ec;
    auto canonical = fs::canonical(path, ec);
    if (ec || !fs::is_regular_file(canonical, ec)) {
        return std::nullopt;
    }
    return canonical;
}

std::string optName(const fs::path &path) {
    const fs::path name = stripVersion(path.filename().string());
    if (hasAnyExtension(name, {".app", ".appimage", ".sh", ".bin", ".jar", ".exe", ".py"})) {
        return identityToken(name.stem().string());
    }
    return identityToken(name.string());
}

std::vector<std::string> optIdentities(const PlanContext &ctx) {
    auto ids = appIdentities(ctx, std::nullopt);
    for (const std::string key : {"Name", "StartupWMClass"}) {
        if (auto value = getKey(ctx.lines, "Desktop Entry", key)) {
            ids.push_back(optName(trim(*value)));
        }
    }
    if (ctx.launch && !ctx.launch->sharedProgram) {
        ids.push_back(optName(ctx.launch->command.front()));
    }
    return ids;
}

bool matchesOptProgram(const fs::path &program, const std::string &id) {
    const auto name = optName(program);
    if (name == id) {
        return true;
    }
    // 一些软件把真正的程序放在启动命令旁边，例如 zed 和 zed-editor。
    const auto base = lowerAscii(program.filename().string());
    for (const std::string suffix : {"-editor", "-launcher", "-bin"}) {
        if (endsWith(base, suffix) && optName(base.substr(0, base.size() - suffix.size())) == id) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> readShellWrapper(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    char magic[2];
    if (!input.read(magic, sizeof(magic)) || magic[0] != '#' || magic[1] != '!') {
        return std::nullopt;
    }
    constexpr std::size_t maxScriptSize = 64 * 1024;
    std::string content(maxScriptSize + 1, '\0');
    input.read(content.data(), content.size());
    content.resize(static_cast<std::size_t>(input.gcount()));
    if (!input.eof() || content.size() > maxScriptSize || content.find('\0') != std::string::npos) {
        return std::nullopt;
    }
    const auto shebang = parseDesktopExec(firstLine(content));
    const auto shell = std::find_if(shebang.begin(), shebang.end(), [](const std::string &arg) {
        const auto name = basenameOf(arg);
        return name == "sh" || name == "bash" || name == "dash" || name == "zsh" || name == "ksh";
    });
    return shell == shebang.end() ? std::nullopt : std::optional<std::string>(std::move(content));
}

void traceOptPrograms(const fs::path &path, std::set<fs::path> &programs,
                      std::set<fs::path> &visiting, int depth = 0) {
    const auto file = canonicalFile(path);
    if (!file || depth == 8 || !visiting.insert(*file).second) {
        return;
    }
    std::set<fs::path> forwarded;
    if (auto script = readShellWrapper(*file)) {
        for (const auto &line : split(*script, '\n')) {
            auto tokens = parseDesktopExec(line);
            if (!tokens.empty() && tokens.front() == "exec") {
                tokens.erase(tokens.begin());
            }
            Env env;
            // 只接受命令位置的字面量路径，避免把注释、参数或变量里的路径当成程序。
            if (auto command = commandFromTokens(tokens, env);
                command && fs::path(command->front()).is_absolute() &&
                command->front().find_first_of("$`;&|<>") == std::string::npos) {
                traceOptPrograms(command->front(), forwarded, visiting, depth + 1);
            }
        }
    }
    if (forwarded.empty() && lexicallyInside(*file, "/opt")) {
        forwarded.insert(*file);
    }
    programs.merge(forwarded);
    visiting.erase(*file);
}

struct OptEvidence {
    std::set<fs::path> programs;
    std::set<fs::path> directories;
    bool fromExec = false;
};

OptEvidence optEvidence(const PlanContext &ctx, const std::optional<fs::path> &file) {
    OptEvidence evidence;
    std::set<fs::path> visiting;
    const auto addProgramDirectories = [&] {
        for (const auto &program : evidence.programs) {
            if (auto directory = optDirectoryFor(program)) {
                evidence.directories.insert(*directory);
            }
        }
    };
    if (file) {
        traceOptPrograms(*file, evidence.programs, visiting);
        if (!evidence.programs.empty()) {
            evidence.fromExec = true;
            addProgramDirectories();
            return evidence;
        }
        if (auto realFile = canonicalFile(*file); realFile && !readShellWrapper(*realFile)) {
            return evidence;
        }
    }

    const auto ids = optIdentities(ctx);
    const auto matchesLauncher = [&](const fs::path &program) {
        const auto directory = optDirectoryFor(program);
        return std::any_of(ids.begin(), ids.end(), [&](const auto &id) {
            return !id.empty() && (matchesOptProgram(program, id) || (directory && optName(*directory) == id));
        });
    };
    if (auto value = getKey(ctx.lines, "Desktop Entry", "TryExec")) {
        if (auto path = resolveCommandPath(trim(*value), ctx.lines, true, &ctx.pathEnv, false)) {
            std::set<fs::path> candidates;
            traceOptPrograms(*path, candidates, visiting);
            std::copy_if(candidates.begin(), candidates.end(), std::inserter(evidence.programs, evidence.programs.end()),
                         matchesLauncher);
        }
    }
    for (const std::string key : {"Icon", "Path"}) {
        auto value = getKey(ctx.lines, "Desktop Entry", key);
        if (!value || !fs::path(trim(*value)).is_absolute()) {
            continue;
        }
        std::error_code ec;
        auto path = fs::canonical(trim(*value), ec);
        const bool workingDirectory = key == "Path";
        if (!ec && (workingDirectory ? fs::is_directory(path, ec) : fs::is_regular_file(path, ec))) {
            if (auto directory = optDirectoryFor(path, workingDirectory)) {
                evidence.directories.insert(*directory);
            }
        }
    }

    struct stat homeStatus {};
    if (::stat(ctx.home.c_str(), &homeStatus) == 0) {
        std::error_code ec;
        // 只采用启动器所属用户的进程，且实际可执行文件名必须匹配应用。
        for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
            const auto pid = it->path().filename().string();
            struct stat processStatus {};
            if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos ||
                ::stat(it->path().c_str(), &processStatus) != 0 || processStatus.st_uid != homeStatus.st_uid) {
                continue;
            }
            std::error_code linkError;
            const auto exe = it->path() / "exe";
            const auto target = fs::read_symlink(exe, linkError);
            if (!linkError && lexicallyInside(target, "/opt") &&
                std::any_of(ids.begin(), ids.end(), [&target](const auto &id) {
                    return !id.empty() && matchesOptProgram(target, id);
                })) {
                if (auto realFile = canonicalFile(target); realFile && lexicallyInside(*realFile, "/opt") &&
                    fs::equivalent(*realFile, exe, linkError) && !linkError) {
                    evidence.programs.insert(*realFile);
                }
            }
        }
    }
    addProgramDirectories();
    return evidence;
}

bool hasMountInOptDirectory(const fs::path &directory) {
    std::ifstream mounts("/proc/self/mountinfo");
    for (std::string line; std::getline(mounts, line);) {
        const auto fields = split(line, ' ');
        if (fields.size() < 6) {
            return true;
        }
        std::string mount;
        const auto &encoded = fields[4];
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            if (encoded[i] == '\\' && i + 3 < encoded.size()) {
                mount += static_cast<char>((encoded[i + 1] - '0') * 64 +
                                           (encoded[i + 2] - '0') * 8 + encoded[i + 3] - '0');
                i += 3;
            } else {
                mount += encoded[i];
            }
        }
        if (lexicallyUnderOrEqual(mount, directory)) {
            return true;
        }
    }
    return !mounts.eof();
}

bool isUnownedOptTree(const std::vector<fs::path> &paths) {
    if (commandExists("pacman")) {
        // 批量查询，避免每个文件都重新打开 pacman 数据库。
        for (std::size_t begin = 0; begin < paths.size(); begin += 64) {
            std::vector<std::string> command = {"/usr/bin/env", "LC_ALL=C", "pacman", "-Qqo", "--"};
            std::set<std::string> expected;
            for (std::size_t i = begin; i < std::min(begin + 64, paths.size()); ++i) {
                command.push_back(paths[i].string());
                expected.insert("error: No package owns " + paths[i].string());
            }
            auto result = runCapture(command, 512 * 1024);
            for (const auto &line : split(result.output, '\n')) {
                if (expected.erase(line) == 0) {
                    return false;
                }
            }
            const auto failures = static_cast<int>(command.size() - 5);
            if ((result.exitCode != 1 && result.exitCode != failures) || !expected.empty()) {
                return false;
            }
        }
    }
    if (commandExists("dpkg-query") || commandExists("rpm") || commandExists("xbps-query") ||
        commandExists("apk") || commandExists("eopkg")) {
        for (const auto &path : paths) {
            if (nativeOwnerForPath(path, false)) {
                return false;
            }
        }
    }
    return true;
}

struct OptDirectoryCheck {
    std::optional<fs::path> program;
    bool safe = false;
    bool blockedByOwnership = false;
};

OptDirectoryCheck checkOptDirectory(const PlanContext &ctx, const OptEvidence &evidence, const fs::path &directory) {
    OptDirectoryCheck check;
    std::error_code ec;
    if (evidence.directories.size() != 1 || evidence.directories.count(directory) != 1 ||
        fs::canonical(directory, ec) != directory || !fs::is_directory(directory, ec) ||
        hasMountInOptDirectory(directory) ||
        std::any_of(evidence.programs.begin(), evidence.programs.end(), [&](const auto &program) {
            return !lexicallyInside(program, directory) || extensionEquals(program, ".appimage");
        })) {
        return check;
    }
    const auto id = optName(directory);
    const auto ids = optIdentities(ctx);
    if (id.empty() || (std::find(ids.begin(), ids.end(), id) == ids.end() &&
        std::none_of(evidence.programs.begin(), evidence.programs.end(), [&](const auto &program) {
            return optName(program) == id;
        }))) {
        return check;
    }

    const auto belongsToApp = [&](const fs::path &path) {
        return matchesOptProgram(path, id) || (evidence.programs.size() == 1 && evidence.programs.count(path));
    };
    std::vector<fs::path> paths = {directory};
    bool multipleApps = false;
    constexpr auto execBits = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
    for (fs::recursive_directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        const auto &path = it->path();
        const auto status = it->symlink_status(ec);
        if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status) && !fs::is_symlink(status))) {
            return OptDirectoryCheck{};
        }
        paths.push_back(path);
        if (fs::is_directory(status)) {
            continue;
        }
        const auto name = lowerAscii(path.filename().string());
        if (extensionEquals(path, ".desktop")) {
            auto desktop = canonicalFile(path);
            if (!desktop || !lexicallyInside(*desktop, directory)) {
                multipleApps = true;
                continue;
            }
            try {
                auto entry = readLines(*desktop);
                const auto launch = launchInfo(entry, &ctx.pathEnv);
                const auto file = launch ? applicationFile(*launch) : std::nullopt;
                std::set<fs::path> programs;
                std::set<fs::path> visiting;
                if (file) {
                    traceOptPrograms(*file, programs, visiting);
                }
                const auto command = launch && !launch->sharedProgram ? optName(launch->command.front()) : "";
                if (!programs.empty()) {
                    multipleApps |= std::any_of(programs.begin(), programs.end(), [&](const auto &program) {
                        return !lexicallyInside(program, directory) || !belongsToApp(program);
                    });
                } else {
                    multipleApps |= command != id || (file && canonicalFile(*file).has_value());
                }
            } catch (const std::exception &) {
                multipleApps = true;
            }
            continue;
        }
        if (extensionEquals(path, ".appimage")) {
            multipleApps = true;
            continue;
        }
        if (fs::is_symlink(status)) {
            const auto linkTarget = canonicalFile(path);
            if (linkTarget && ::access(linkTarget->c_str(), X_OK) == 0 &&
                (!lexicallyInside(*linkTarget, directory) || !matchesOptProgram(path, id))) {
                multipleApps = true;
            }
            continue;
        }
        if ((status.permissions() & execBits) == fs::perms::none && !evidence.programs.count(path)) {
            continue;
        }
        if (belongsToApp(path)) {
            if (!check.program || (optName(path) == id && optName(*check.program) != id)) {
                check.program = path;
            }
        } else if (!endsWith(name, ".so") && name.find(".so.") == std::string::npos &&
                   !endsWith(name, ".dll")) {
            multipleApps = true;
        }
    }
    if (ec) {
        return OptDirectoryCheck{};
    }
    check.blockedByOwnership = !isUnownedOptTree(paths);
    check.safe = check.program.has_value() && !multipleApps && !check.blockedByOwnership;
    return check;
}

void addDesktopTargets(std::vector<RemovalTarget> &targets, const PlanContext &ctx) {
    for (const auto &path : {ctx.desktopPath, ctx.sourcePath}) {
        if (fs::exists(path) && isSafeDesktopPath(path, ctx.home, ctx.dataHome, true)) {
            addRemovalTarget(targets, "desktop", path);
        }
    }
}

void addNamedIconTargets(std::vector<RemovalTarget> &targets,
                         const std::string &iconName,
                         const fs::path &ownerHome,
                         const fs::path &ownerDataHome,
                         const std::vector<std::string> &identities) {
    fs::path iconPath(iconName);
    if (iconName.empty() || iconPath.is_absolute() || iconName.find('/') != std::string::npos) {
        return;
    }
    if (!iconLooksAppSpecific(iconPath, identities)) {
        return;
    }

    // 只有 hicolor 和 pixmaps 存放各应用自带的图标。
    // 其他主题属于图标包，其中的文件只是与应用图标同名。
    std::vector<fs::path> roots = {
        ownerDataHome / "icons/hicolor",
        ownerDataHome / "pixmaps",
        ownerHome / ".local" / "share" / "icons/hicolor",
        ownerHome / ".local" / "share" / "pixmaps",
        "/usr/share/icons/hicolor",
        "/usr/share/pixmaps",
        "/usr/local/share/icons/hicolor",
        "/usr/local/share/pixmaps"};
    // 图标名称可以包含扩展名，例如 Icon=foo.png。
    std::string wanted = identityToken(hasIconExtension(iconPath) ? iconPath.stem().string() : iconName);

    std::vector<std::string> seenRoots;
    for (const auto &root : roots) {
        fs::path normalizedRoot = root.lexically_normal();
        std::string rootKey = normalizedRoot.string();
        std::error_code ec;
        if (std::find(seenRoots.begin(), seenRoots.end(), rootKey) != seenRoots.end() ||
            !fs::exists(normalizedRoot, ec)) {
            continue;
        }
        seenRoots.push_back(rootKey);

        for (fs::recursive_directory_iterator it(normalizedRoot,
                                                 fs::directory_options::skip_permission_denied,
                                                 ec),
             end;
             it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            const fs::path candidate = it->path();
            if (!hasIconExtension(candidate) || identityToken(candidate.stem().string()) != wanted ||
                !isSafeIconPath(candidate, ownerHome, ownerDataHome)) {
                continue;
            }
            addRemovalTarget(targets, "icon", candidate);
        }
    }
}

void addIconTargets(std::vector<RemovalTarget> &targets,
                    const PlanContext &ctx,
                    const std::vector<std::string> &identities) {
    auto icon = getKey(ctx.lines, "Desktop Entry", "Icon");
    if (!icon || trim(*icon).empty()) {
        return;
    }

    std::string value = trim(*icon);
    fs::path iconPath(value);
    if (!iconPath.is_absolute()) {
        addNamedIconTargets(targets, value, ctx.home, ctx.dataHome, identities);
        return;
    }

    iconPath = iconPath.lexically_normal();
    if (!fs::exists(iconPath) || !isSafeIconPath(iconPath, ctx.home, ctx.dataHome) ||
        !iconLooksAppSpecific(iconPath, identities)) {
        return;
    }

    addRemovalTarget(targets, "icon", iconPath);
}

bool targetNeedsRoot(const RemovalTarget &target, const fs::path &ownerHome, const fs::path &ownerDataHome) {
    fs::path path(target.path);
    for (const auto &root : {ownerHome, ownerDataHome, canonicalNormal(ownerHome), canonicalNormal(ownerDataHome)}) {
        if (lexicallyUnderOrEqual(path, root)) {
            return false;
        }
    }
    return true;
}

static std::vector<std::string> fileRemovalShell(const std::string &mode) {
    return {"/bin/bash", "-p", "-c", kRemoveFilesScript, "guarded-removal", mode};
}

static std::optional<std::vector<std::string>> removalSnapshot(const std::vector<RemovalTarget> &targets) {
    if (targets.empty()) {
        return std::nullopt;
    }
    auto command = fileRemovalShell("snapshot");
    for (const auto &target : targets) {
        command.push_back(target.kind);
        command.push_back(target.path);
    }
    const auto result = runCapture(command);
    if (result.exitCode != 0) {
        return std::nullopt;
    }
    auto digests = split(result.output, '\n');
    if (digests.size() != targets.size() ||
        std::any_of(digests.begin(), digests.end(), [](const auto &digest) {
            return digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos;
        })) {
        return std::nullopt;
    }
    return digests;
}

static std::optional<std::vector<std::string>> removalCommandForTargets(
    const PlanContext &ctx, const std::vector<RemovalTarget> &targets,
    const std::vector<std::string> *beforeCheck = nullptr) {
    const auto snapshot = removalSnapshot(targets);
    if (!snapshot || (beforeCheck && *snapshot != *beforeCheck)) {
        return std::nullopt;
    }
    auto command = fileRemovalShell("remove");
    bool needsRoot = false;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto &target = targets[i];
        needsRoot = needsRoot || targetNeedsRoot(target, ctx.home, ctx.dataHome);
        command.push_back(target.kind);
        command.push_back(target.path);
        command.push_back((*snapshot)[i]);
    }

    if (needsRoot) {
        command = withAdminPrivileges(command);
    }
    return command;
}

std::optional<RemovalPlan> fileRemovalPlan(const PlanContext &ctx,
                                           const std::string &manager,
                                           const std::optional<fs::path> &application,
                                           const std::string &kind,
                                           bool includeIcons,
                                           const std::string &note,
                                           const std::vector<std::string> &sharedIconNames = {}) {
    std::vector<RemovalTarget> targets;
    if (application) {
        addRemovalTarget(targets, kind, *application);
    } else {
        addDesktopTargets(targets, ctx);
    }
    if (includeIcons) {
        auto identities = appIdentities(ctx, application);
        addIconTargets(targets, ctx, identities);
        if (!sharedIconNames.empty()) {
            targets.erase(std::remove_if(targets.begin(), targets.end(), [&](const RemovalTarget &target) {
                if (target.kind != "icon") {
                    return false;
                }
                const fs::path path(target.path);
                const auto name = identityToken(path.stem().string());
                const auto resolvedName = identityToken(canonicalNormal(path).stem().string());
                return std::any_of(sharedIconNames.begin(), sharedIconNames.end(), [&](const std::string &shared) {
                    const auto sharedName = identityToken(shared);
                    const auto symbolicName = sharedName + "symbolic";
                    return name == sharedName || resolvedName == sharedName ||
                           name == symbolicName || resolvedName == symbolicName;
                });
            }), targets.end());
        }
    }

    auto command = removalCommandForTargets(ctx, targets);
    if (!command) {
        return std::nullopt;
    }
    std::string packageName = application ? application->string() : ctx.desktopPath.string();
    return RemovalPlan{ctx.displayName, manager, packageName, std::move(*command),
                       std::move(targets), note};
}

// ---------------------------------------------------------------------------
// 卸载方案
// ---------------------------------------------------------------------------

struct FlatpakTarget {
    std::string id;
    std::string arch;
    std::string branch;
    std::string scope;

    std::string ref() const {
        return "app/" + id + "/" + arch + "/" + branch;
    }
};

struct FlatpakRun {
    FlatpakTarget target;
    std::size_t refIndex;
};

bool validFlatpakPart(const std::string &value) {
    static const std::string allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    return !value.empty() && value != "." && value != ".." && value.find_first_not_of(allowed) == std::string::npos;
}

bool validFlatpakId(const std::string &id) {
    return validFlatpakPart(id) && std::count(id.begin(), id.end(), '.') >= 2 &&
           id.front() != '.' && id.front() != '-' && id.back() != '.' && id.find("..") == std::string::npos;
}

bool mergeFlatpakField(std::string &field, const std::string &value) {
    if (value.empty()) {
        return true;
    }
    if (!field.empty()) {
        return field == value;
    }
    field = value;
    return true;
}

bool parseFlatpakRef(FlatpakTarget &target, const std::string &ref) {
    auto parts = split(startsWith(ref, "app/") ? ref.substr(4) : ref, '/');
    if (parts.empty() || parts.size() > 3 || !validFlatpakId(parts[0])) {
        return false;
    }
    parts.resize(3);
    return (parts[1].empty() || validFlatpakPart(parts[1])) &&
           (parts[2].empty() || validFlatpakPart(parts[2])) &&
           mergeFlatpakField(target.id, parts[0]) && mergeFlatpakField(target.arch, parts[1]) &&
           mergeFlatpakField(target.branch, parts[2]);
}

std::string flatpakSystemScope(const std::string &installation) {
    return installation == "default" ? "--system" : "--installation=" + installation;
}

std::optional<FlatpakRun> parseFlatpakRun(const std::vector<std::string> &command) {
    static const std::set<std::string> flagOptions = {
        "-v", "--verbose", "--ostree-verbose", "--file-forwarding", "-d", "--devel", "--sandbox", "-p",
        "--die-with-parent", "--no-a11y-bus", "--no-session-bus", "--no-documents-portal"};
    static const std::set<std::string> valueOptions = {
        "--installation", "--arch", "--branch", "--command", "--cwd", "--runtime", "--runtime-version",
        "--env", "--unset-env", "--share", "--unshare", "--socket", "--nosocket", "--device", "--nodevice",
        "--allow", "--disallow", "--filesystem", "--nofilesystem", "--persist", "--talk-name", "--own-name",
        "--system-talk-name", "--system-own-name"};
    FlatpakTarget target;
    bool run = false;
    bool endOfOptions = false;
    for (std::size_t i = 1; i < command.size(); ++i) {
        const auto &arg = command[i];
        if (!run && arg == "run") {
            run = true;
        } else if (run && (endOfOptions || !startsWith(arg, "-"))) {
            // 余下的词元是应用参数，其中可能包含文件转发标记。
            if (parseFlatpakRef(target, arg)) {
                return FlatpakRun{std::move(target), i};
            }
            return std::nullopt;
        } else if (run && arg == "--") {
            endOfOptions = true;
        } else if (arg == "--user" || arg == "-u" || arg == "--system") {
            if (!mergeFlatpakField(target.scope, arg == "--system" ? "--system" : "--user")) {
                return std::nullopt;
            }
        } else if (!flagOptions.count(arg)) {
            auto equal = arg.find('=');
            auto option = arg.substr(0, equal);
            if (!valueOptions.count(option) || (equal == std::string::npos && i + 1 == command.size())) {
                return std::nullopt;
            }
            const auto value = equal == std::string::npos ? command[++i] : arg.substr(equal + 1);
            if (option == "--installation" || option == "--arch" || option == "--branch") {
                if (!validFlatpakPart(value) || value.front() == '-') {
                    return std::nullopt;
                }
                bool consistent = option == "--installation" ?
                    mergeFlatpakField(target.scope, flatpakSystemScope(value)) :
                    mergeFlatpakField(option == "--arch" ? target.arch : target.branch, value);
                if (!consistent) {
                    return std::nullopt;
                }
            } else if (value.empty() || (equal == std::string::npos && startsWith(value, "-"))) {
                return std::nullopt;
            }
        }
    }
    return std::nullopt;
}

std::string steamGameIdFromUrl(const std::string &arg) {
    for (const std::string prefix : {"steam://rungameid/", "steam://run/", "steam://launch/"}) {
        if (startsWith(arg, prefix)) {
            const auto first = arg.begin() + static_cast<std::ptrdiff_t>(prefix.size());
            const auto end = std::find_if_not(first, arg.end(), [](unsigned char c) { return std::isdigit(c); });
            if (end == arg.end() || *end == '/' || *end == '?' || *end == '#') {
                return std::string(first, end);
            }
            break;
        }
    }
    return {};
}

RemovalPlan steamHandoffPlan(const PlanContext &ctx, const std::string &id, std::vector<std::string> command) {
    command.push_back("steam://uninstall/" + id);
    return RemovalPlan{ctx.displayName, "steam", id, std::move(command), {},
                       "请在 Steam 客户端中确认卸载。"};
}

std::optional<RemovalPlan> planForFlatpakSteamShortcut(const PlanContext &ctx, std::size_t refIndex) {
    const auto &launch = *ctx.launch;
    std::string gameId;
    for (std::size_t i = refIndex + 1; i < launch.command.size(); ++i) {
        const auto &arg = launch.command[i];
        std::string id;
        if (arg == "-applaunch" && i + 1 < launch.command.size()) {
            id = launch.command[++i];
        } else if (startsWith(arg, "steam://")) {
            id = steamGameIdFromUrl(arg);
        } else if (arg != "-applaunch") {
            continue;
        }
        if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos ||
            (!gameId.empty() && gameId != id)) {
            return RemovalPlan{ctx.displayName, "steam", {}, {}, {},
                               "无法从 Steam 快捷方式确认唯一的游戏 ID。"};
        }
        gameId = std::move(id);
    }
    if (gameId.empty()) {
        return std::nullopt;
    }

    std::vector<std::string> command;
    if (!launch.env.empty()) {
        command.emplace_back("env");
        for (const auto &[key, value] : launch.env) {
            if (!value) {
                command.insert(command.end(), {"-u", key});
            }
        }
        for (const auto &[key, value] : launch.env) {
            if (value) {
                command.push_back(key + "=" + *value);
            }
        }
    }
    // 保留 Flatpak 命令中截至应用引用的部分，替换原有的游戏参数。
    command.insert(command.end(), launch.command.begin(),
                   launch.command.begin() + static_cast<std::ptrdiff_t>(refIndex + 1));
    return steamHandoffPlan(ctx, gameId, std::move(command));
}

std::optional<RemovalPlan> planForFlatpakWebApp(const PlanContext &ctx, const FlatpakRun &run) {
    static const std::map<std::string, std::vector<std::string>> browserIcons = {
        {"org.chromium.Chromium", {"chromium", "chromium-browser"}},
        {"io.github.ungoogled_software.ungoogled_chromium", {"chromium", "chromium-browser", "ungoogled-chromium"}},
        {"com.google.Chrome", {"chrome", "google-chrome", "google-chrome-stable"}},
        {"com.brave.Browser", {"brave", "brave-browser"}},
        {"com.microsoft.Edge", {"edge", "microsoft-edge", "microsoft-edge-stable"}},
        {"com.opera.Opera", {"opera"}},
        {"com.vivaldi.Vivaldi", {"vivaldi", "vivaldi-stable"}}};
    const auto &command = ctx.launch->command;
    const auto first = command.begin() + static_cast<std::ptrdiff_t>(run.refIndex + 1);
    const auto last = std::find(first, command.end(), "--");
    auto browser = browserIcons.find(run.target.id);
    if (browser == browserIcons.end()) {
        for (auto arg = first; arg != last; ++arg) {
            if (*arg == "--app-id" || startsWith(*arg, "--app-id=") ||
                startsWith(*arg, "--app=http://") || startsWith(*arg, "--app=https://") ||
                (*arg == "--app" && arg + 1 != last &&
                 (startsWith(*(arg + 1), "http://") || startsWith(*(arg + 1), "https://")))) {
                return RemovalPlan{ctx.displayName, "flatpak", run.target.id, {}, {},
                                   "启动器可能指向网页应用，无法确认可卸载的目标。"};
            }
        }
        return std::nullopt;
    }
    if (std::none_of(first, last, [](const std::string &arg) {
            return arg == "--app-id" || arg == "--app" || startsWith(arg, "--app-id=") || startsWith(arg, "--app=");
        })) {
        return std::nullopt;
    }

    auto sharedIcons = browser->second;
    sharedIcons.push_back(browser->first);
    if (auto plan = fileRemovalPlan(ctx, "网页应用", std::nullopt, "", true,
                                    "只清理网页应用的启动器和图标。", sharedIcons)) {
        return plan;
    }
    return RemovalPlan{ctx.displayName, "网页应用", {}, {}, {},
                       "找不到可安全清理的网页应用启动器或图标。"};
}

std::string flatpakScopeFromList(const std::string &installation) {
    if (installation == "user") {
        return "--user";
    }
    if (installation == "system") {
        return "--system";
    }
    if (startsWith(installation, "system (") && endsWith(installation, ")")) {
        auto name = installation.substr(8, installation.size() - 9);
        if (validFlatpakPart(name) && name.front() != '-') {
            return flatpakSystemScope(name);
        }
    }
    return {};
}

bool isFlatpakExport(const fs::path &path, const std::string &directory) {
    const auto share = path.parent_path().parent_path();
    return extensionEquals(path, ".desktop") && path.parent_path().filename() == "applications" &&
           share.filename() == "share" && share.parent_path().filename() == directory;
}

std::optional<FlatpakTarget> flatpakDeploymentTarget(const fs::path &path) {
    if (!isFlatpakExport(path, "export")) {
        return std::nullopt;
    }
    const auto branch = path.parent_path().parent_path().parent_path().parent_path().parent_path();
    const auto arch = branch.parent_path();
    const auto app = arch.parent_path();
    FlatpakTarget target{app.filename().string(), arch.filename().string(), branch.filename().string(), {}};
    if (app.parent_path().filename() == "app" && validFlatpakId(target.id) &&
        validFlatpakPart(target.arch) && validFlatpakPart(target.branch)) {
        return target;
    }
    return std::nullopt;
}

bool matchesFlatpakExport(const std::string &binary, const FlatpakTarget &target, const fs::path &desktop) {
    auto result = runCapture({binary, "info", "--show-location", target.scope, target.ref()}, 65536, false);
    auto location = trim(result.output);
    const fs::path deployment(location);
    if (result.exitCode != 0 || location.find('\n') != std::string::npos || !deployment.is_absolute()) {
        return false;
    }
    std::error_code ec;
    auto candidate = fs::canonical(deployment / "export/share/applications" / desktop.filename(), ec);
    return !ec && candidate == desktop;
}

std::optional<RemovalPlan> planForFlatpak(const PlanContext &ctx) {
    auto metadata = getKey(ctx.lines, "Desktop Entry", "X-Flatpak");
    const bool flatpakRun = ctx.launch && (basenameOf(ctx.launch->command.front()) == "flatpak" ||
        (ctx.launch->program && canonicalNormal(*ctx.launch->program).filename() == "flatpak"));
    const auto source = canonicalNormal(ctx.sourcePath);
    const auto deployment = flatpakDeploymentTarget(source);
    const bool exported = isFlatpakExport(ctx.sourcePath, "exports") || deployment.has_value();
    if (!metadata && !flatpakRun && !exported) {
        return std::nullopt;
    }

    FlatpakTarget request;
    auto blocked = [&](const std::string &reason) {
        return RemovalPlan{ctx.displayName, "flatpak", request.id, {}, {}, reason};
    };
    std::optional<FlatpakRun> run;
    if (flatpakRun) {
        run = parseFlatpakRun(ctx.launch->command);
        if (!run) {
            return blocked("无法确认 Flatpak 启动器指定的引用或安装位置。");
        }
        request = run->target;
        for (const auto &entry : ctx.launch->env) {
            const auto &key = entry.first;
            if (key == "HOME" || key == "XDG_DATA_HOME" || key == "XDG_CONFIG_HOME" || key == "PATH" ||
                startsWith(key, "FLATPAK_")) {
                return blocked("Flatpak 启动器使用了自定义环境，无法确认安装位置。");
            }
        }
    } else if (getKey(ctx.lines, "Desktop Entry", "Exec")) {
        return blocked("无法解析 Flatpak 启动器的运行命令。");
    }
    if (metadata) {
        auto id = trim(*metadata);
        if (!validFlatpakId(id) || !mergeFlatpakField(request.id, id)) {
            return blocked("Flatpak 启动器的应用 ID 无效或与运行命令冲突。");
        }
    }
    if (deployment && (!mergeFlatpakField(request.id, deployment->id) ||
                       !mergeFlatpakField(request.arch, deployment->arch) ||
                       !mergeFlatpakField(request.branch, deployment->branch))) {
        return blocked("Flatpak 启动器与其导出文件的引用冲突。");
    }
    if (request.id.empty()) {
        return blocked("无法确认 Flatpak 启动器的应用 ID。");
    }
    if (run) {
        if (run->target.id == "com.valvesoftware.Steam") {
            if (auto plan = planForFlatpakSteamShortcut(ctx, run->refIndex)) {
                return plan;
            }
        }
        if (auto plan = planForFlatpakWebApp(ctx, *run)) {
            return plan;
        }
    }

    auto binary = findExecutable("flatpak");
    if (!binary) {
        return blocked("找不到 Flatpak 命令，无法核对安装记录。");
    }
    // 捕获标准输出时，Flatpak 输出以制表符分隔的完整列值。
    constexpr std::size_t maxListSize = 1024 * 1024;
    auto result = runCapture({*binary, "list", "--app", "--columns=application,arch,branch,installation"},
                             maxListSize);
    if (result.exitCode != 0 || result.output.size() >= maxListSize) {
        return blocked("无法读取完整的 Flatpak 安装记录。");
    }
    std::optional<FlatpakTarget> match;
    for (const auto &line : split(result.output, '\n')) {
        if (trim(line).empty()) {
            continue;
        }
        auto fields = split(line, '\t');
        if (fields.size() != 4) {
            return blocked("无法解析 Flatpak 安装记录。");
        }
        if (fields[0] != request.id) {
            continue;
        }
        FlatpakTarget candidate{fields[0], fields[1], fields[2], flatpakScopeFromList(fields[3])};
        if (!validFlatpakPart(candidate.arch) || !validFlatpakPart(candidate.branch) || candidate.scope.empty()) {
            return blocked("无法确认 Flatpak 安装记录中的架构、分支或安装位置。");
        }
        if ((!request.arch.empty() && request.arch != candidate.arch) ||
            (!request.branch.empty() && request.branch != candidate.branch) ||
            (!request.scope.empty() && request.scope != candidate.scope) ||
            (exported && !matchesFlatpakExport(*binary, candidate, source))) {
            continue;
        }
        if (match) {
            return blocked("找到多个匹配的 Flatpak 安装。请使用指定安装位置、架构和分支的启动器。");
        }
        match = std::move(candidate);
    }
    if (!match) {
        return blocked("没有找到与启动器匹配的 Flatpak 安装。");
    }
    std::vector<std::string> command = {*binary, "uninstall", "--noninteractive", match->scope, match->ref()};
    return RemovalPlan{ctx.displayName, "flatpak", match->ref(), command, {},
                       "应用数据按 ID 共用，将保留应用数据。"};
}

std::optional<RemovalPlan> snapPlan(const PlanContext &ctx, std::string snapName) {
    auto dot = snapName.find('.');
    if (dot != std::string::npos) {
        snapName.resize(dot);
    }
    if (snapName.empty() || snapName.front() == '-' ||
        snapName.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos) {
        return std::nullopt;
    }
    auto command = withAdminPrivileges({"snap", "remove", snapName});
    auto snapshot = withAdminPrivileges({"snap", "save", snapName});
    return RemovalPlan{ctx.displayName, "snap", snapName, std::move(command), {},
                       "Snap 配置保存在手动快照中，重新安装后可用 snap restore 恢复。", std::move(snapshot)};
}

std::optional<RemovalPlan> planForSnap(const PlanContext &ctx) {
    if (auto snap = getKey(ctx.lines, "Desktop Entry", "X-SnapInstanceName"); snap && !trim(*snap).empty()) {
        if (auto plan = snapPlan(ctx, trim(*snap))) {
            return plan;
        }
    }
    if (ctx.sourcePath.string().find("/snapd/desktop/applications/") != std::string::npos && commandExists("snap")) {
        std::string file = ctx.sourcePath.stem().string();
        auto underscore = file.find('_');
        if (auto plan = snapPlan(ctx, underscore == std::string::npos ? file : file.substr(0, underscore))) {
            return plan;
        }
    }
    if (ctx.launch) {
        const auto &command = ctx.launch->command;
        if (startsWith(command.front(), "/snap/bin/")) {
            return snapPlan(ctx, fs::path(command.front()).filename().string());
        }
        if (basenameOf(command.front()) == "snap" && command.size() >= 3 && command[1] == "run") {
            for (std::size_t i = 2; i < command.size(); ++i) {
                if (!command[i].empty() && command[i][0] != '-') {
                    return snapPlan(ctx, command[i]);
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<RemovalPlan> planForSteam(const PlanContext &ctx) {
    auto exec = getKey(ctx.lines, "Desktop Entry", "Exec");
    if (!exec) {
        return std::nullopt;
    }
    auto tokens = parseDesktopExec(*exec);
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        auto id = steamGameIdFromUrl(tokens[k]);
        if (id.empty()) {
            continue;
        }
        std::vector<std::string> command;
        for (std::size_t i = 0; i < k; ++i) {
            if (!tokens[i].empty() && tokens[i][0] != '%') {
                command.push_back(tokens[i]);
            }
        }
        if (command.empty()) {
            command.push_back("xdg-open");
        } else if (looksLikeEnvAssignment(command.front())) {
            command.insert(command.begin(), "env");
        }
        return steamHandoffPlan(ctx, id, std::move(command));
    }
    return std::nullopt;
}

bool launcherMatchesFile(const fs::path &desktop, const fs::path &file) {
    std::error_code ec;
    if (desktop.extension() != ".desktop" || !fs::is_regular_file(desktop, ec)) {
        return false;
    }
    try {
        auto other = applicationFileForDesktop(readLines(desktop));
        return other && canonicalNormal(*other) == canonicalNormal(file);
    } catch (const std::exception &) {
        return false;
    }
}

std::optional<RemovalPlan> nativePackagePlan(const PlanContext &ctx,
                                             const std::pair<std::string, std::string> &owner) {
    std::vector<std::string> removeCommand;
    std::string manager = owner.first;
    const auto &package = owner.second;

    if (manager == "pacman") {
        removeCommand = withAdminPrivileges({"pacman", "-R", package});
    } else if (manager == "apt") {
        removeCommand = withAdminPrivileges({"apt-get", "remove", "--no-purge", "--no-auto-remove", package});
    } else if (manager == "rpm") {
        if (commandExists("dnf")) {
            manager = "dnf";
            removeCommand = withAdminPrivileges({"dnf", "remove", "--noautoremove", package});
        } else if (commandExists("zypper")) {
            manager = "zypper";
            removeCommand = withAdminPrivileges({"zypper", "remove", package});
        } else {
            removeCommand = withAdminPrivileges({"rpm", "-e", package});
        }
    } else if (manager == "xbps") {
        removeCommand = withAdminPrivileges({"xbps-remove", package});
    } else if (manager == "apk") {
        removeCommand = withAdminPrivileges({"apk", "del", package});
    } else if (manager == "eopkg") {
        removeCommand = withAdminPrivileges({"eopkg", "remove", package});
    }

    if (removeCommand.empty()) {
        return std::nullopt;
    }
    return RemovalPlan{ctx.displayName, manager, package, std::move(removeCommand), {}, {}};
}

std::optional<RemovalPlan> planForNativePackage(const PlanContext &ctx, const OptEvidence &opt) {
    std::vector<fs::path> candidates = {ctx.desktopPath, canonicalNormal(ctx.desktopPath), ctx.sourcePath};
    if (opt.programs.size() == 1 && opt.directories.size() <= 1) {
        candidates.push_back(*opt.programs.begin());
    }

    std::error_code ec;
    if (auto file = ctx.launch ? applicationFile(*ctx.launch) : std::nullopt;
        file && fs::is_regular_file(*file, ec)) {
        const auto canonical = canonicalNormal(*file);
        if (!opt.fromExec || opt.programs.count(canonical)) {
            candidates.push_back(*file);
            candidates.push_back(canonical);
        }
        if (isUnderPath(ctx.desktopPath, localApplicationsDir())) {
            for (const auto &root : applicationRoots()) {
                auto desktop = root / ctx.desktopPath.filename();
                if (desktop != ctx.desktopPath && launcherMatchesFile(desktop, *file)) {
                    candidates.push_back(desktop);
                }
            }
        }
    }

    std::vector<fs::path> checked;
    for (const auto &candidate : candidates) {
        if (std::find(checked.begin(), checked.end(), candidate) != checked.end()) {
            continue;
        }
        checked.push_back(candidate);
        if (auto owner = nativeOwnerForPath(candidate)) {
            return nativePackagePlan(ctx, *owner);
        }
    }
    return std::nullopt;
}

std::optional<RemovalPlan> planForWine(const PlanContext &ctx) {
    if (!ctx.launch || ctx.launch->payload || !isWineName(basenameOf(ctx.launch->command.front()))) {
        return std::nullopt;
    }
    std::vector<std::string> command = {"env"};
    std::string prefix = "~/.wine";
    if (auto it = ctx.launch->env.find("WINEPREFIX"); it != ctx.launch->env.end() && it->second) {
        prefix = *it->second;
        command.push_back("WINEPREFIX=" + prefix);
    }
    command.push_back(ctx.launch->command.front());
    command.emplace_back("uninstaller");
    return RemovalPlan{ctx.displayName, "wine", prefix, command, {},
                       "请在 Wine 卸载程序中选择应用并确认卸载。"};
}

std::optional<RemovalPlan> planForPipx(const PlanContext &ctx, const fs::path &file) {
    const auto canonical = canonicalNormal(file);
    std::vector<fs::path> venvRoots = {ctx.dataHome / "pipx/venvs", ctx.home / ".local/share/pipx/venvs",
                                       ctx.home / ".local/pipx/venvs"};
    if (const char *pipxHome = std::getenv("PIPX_HOME"); pipxHome && *pipxHome) {
        venvRoots.push_back(fs::path(pipxHome) / "venvs");
    }
    for (const auto &root : canonicalAll(venvRoots)) {
        if (lexicallyInside(canonical, root) && commandExists("pipx")) {
            std::string name = canonical.lexically_relative(root).begin()->string();
            return RemovalPlan{ctx.displayName, "pipx", name, {"pipx", "uninstall", name},
                               {}, {}};
        }
    }
    return std::nullopt;
}

std::optional<RemovalPlan> planForAppFile(const PlanContext &ctx, const fs::path &file) {
    const auto canonical = canonicalNormal(file);

    if (isSafeAppImagePath(canonical, ctx.home, ctx.dataHome)) {
        return fileRemovalPlan(ctx, "AppImage", canonical, "appimage", false, {});
    }

    if (isSafeLooseFile(canonical, ctx.home, ctx.dataHome, !(ctx.launch && ctx.launch->payload))) {
        return fileRemovalPlan(ctx, "未知来源", canonical, "file", false, {});
    }
    return std::nullopt;
}

PlanContext desktopContext(const fs::path &desktopPath, const fs::path &home, const fs::path &data,
                           const std::string *pathEnv = nullptr) {
    PlanContext ctx;
    ctx.lines = readLines(desktopPath);
    ctx.desktopPath = desktopPath;
    ctx.displayName = localizedName(ctx.lines);
    ctx.home = home;
    ctx.dataHome = data;
    const char *environmentPath = std::getenv("PATH");
    ctx.pathEnv = pathEnv ? *pathEnv : environmentPath && *environmentPath ? environmentPath :
        "/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin";
    ctx.sourcePath = desktopPath;
    ctx.launch = launchInfo(ctx.lines, pathEnv);
    if (auto source = getKey(ctx.lines, "Desktop Entry", kSourceKey);
        source && desktopBool(ctx.lines, kGeneratedKey)) {
        fs::path path = trim(*source);
        std::error_code ec;
        if (path.is_absolute() && extensionEquals(path, ".desktop") && fs::is_regular_file(path, ec)) {
            try {
                if (unpatchDesktopFile(ctx.lines) == unpatchDesktopFile(readLines(path))) {
                    ctx.sourcePath = path;
                }
            } catch (const std::exception &) {
                // 旧版来源文件即使已经失效，也不能阻止删除这个启动器。
            }
        }
    }
    return ctx;
}

std::optional<RemovalPlan> removalPlanForDesktop(const fs::path &desktopPath) {
    auto ctx = desktopContext(desktopPath, homeDir(), dataHome());
    auto file = ctx.launch ? applicationFile(*ctx.launch) : std::nullopt;
    if (auto plan = planForFlatpak(ctx)) {
        return plan;
    }
    if (auto plan = planForSnap(ctx)) {
        return plan;
    }
    if (auto plan = planForSteam(ctx)) {
        return plan;
    }
    const auto opt = optEvidence(ctx, file);
    if (auto plan = planForNativePackage(ctx, opt)) {
        return plan;
    }
    if (ctx.launch && ctx.launch->webApp) {
        return fileRemovalPlan(ctx, "网页应用", std::nullopt, "", true,
                               "只清理网页应用的启动器和图标。");
    }
    if (auto plan = planForWine(ctx)) {
        return plan;
    }
    if (opt.directories.size() == 1) {
        const auto &directory = *opt.directories.begin();
        std::vector<RemovalTarget> targets = {{"app-dir", directory.string()}};
        const auto beforeCheck = removalSnapshot(targets);
        const auto check = checkOptDirectory(ctx, opt, directory);
        if (check.program && !opt.programs.count(*check.program)) {
            if (auto owner = nativeOwnerForPath(*check.program)) {
                return nativePackagePlan(ctx, *owner);
            }
        }
        if (check.safe && beforeCheck) {
            if (auto command = removalCommandForTargets(ctx, targets, &*beforeCheck)) {
                return RemovalPlan{ctx.displayName, "未知来源", directory.string(), std::move(*command),
                                   std::move(targets), "删除 /opt 下的独立应用安装目录。"};
            }
        }
        if (check.blockedByOwnership) {
            return fileRemovalPlan(ctx, "仅清理启动器", std::nullopt, "", false,
                                   "无法确认整个安装目录未被系统包占用，只清理启动器。");
        }
    }
    if (opt.fromExec && opt.programs.size() == 1 && opt.directories.size() <= 1) {
        file = *opt.programs.begin();
    } else if (!opt.programs.empty() || !opt.directories.empty()) {
        file.reset();
    }
    if (file) {
        if (auto plan = planForPipx(ctx, *file)) {
            return plan;
        }
        if (auto plan = planForAppFile(ctx, *file)) {
            return plan;
        }
    }

    std::error_code ec;
    if (file && !fs::exists(*file, ec) && !ec) {
        return fileRemovalPlan(ctx, "启动器残留", std::nullopt, "", false,
                               "启动器指向的程序已不存在，只清理启动器。");
    }
    return fileRemovalPlan(ctx, "仅清理启动器", std::nullopt, "", false,
                           "无法确认可安全删除的程序文件，只清理启动器。");
}

// ---------------------------------------------------------------------------
// 以提升后的权限执行删除
// ---------------------------------------------------------------------------

bool isSafeRemovalTarget(const std::string &kind,
                         const fs::path &path,
                         const fs::path &ownerHome,
                         const fs::path &ownerDataHome,
                         std::string &error) {
    bool safe = false;
    if (kind == "appimage") {
        safe = isSafeAppImagePath(path, ownerHome, ownerDataHome);
    } else if (kind == "desktop") {
        safe = isSafeDesktopPath(path, ownerHome, ownerDataHome, true);
    } else if (kind == "icon") {
        safe = isSafeIconPath(path, ownerHome, ownerDataHome);
    } else if (kind == "file") {
        safe = isSafeLooseFile(path, ownerHome, ownerDataHome, false);
    } else if (kind == "command-link") {
        safe = isSafeCommandLink(path, ownerHome, ownerDataHome);
    } else {
        error = "unknown target kind: " + kind;
        return false;
    }
    if (!safe) {
        error = "refusing unsafe " + kind + " path: " + path.string();
    }
    return safe;
}

int removeOptDirectory(const fs::path &directory, const fs::path &desktop, const std::string &pathEnv,
                       const fs::path &ownerHome, const fs::path &ownerDataHome) {
    const auto refuse = [&] {
        std::cerr << "refusing unsafe app-dir path: " << directory.string() << '\n';
        return 65;
    };
    struct stat before {};
    if (optDirectoryFor(directory, true) != directory || !desktop.is_absolute() ||
        !extensionEquals(desktop, ".desktop") || !canonicalFile(desktop) ||
        ::lstat(directory.c_str(), &before) != 0 || !S_ISDIR(before.st_mode)) {
        return refuse();
    }

    const auto ctx = desktopContext(desktop, ownerHome, ownerDataHome, &pathEnv);
    const auto file = ctx.launch ? applicationFile(*ctx.launch) : std::nullopt;
    if ((ctx.launch && ctx.launch->webApp) || !checkOptDirectory(ctx, optEvidence(ctx, file), directory).safe) {
        return refuse();
    }

    // 固定父目录，防止厂商目录在校验后被替换成指向其他位置的链接。
    const int flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const int opt = ::open("/opt", flags);
    if (opt < 0) {
        return refuse();
    }
    const auto parent = directory.parent_path();
    const int parentFd = parent == "/opt" ? opt : ::openat(opt, parent.filename().c_str(), flags);
    if (parentFd < 0) {
        ::close(opt);
        return refuse();
    }
    const auto pinnedParent = fs::path("/proc/self/fd") / std::to_string(parentFd);
    const auto name = directory.filename();
    struct stat after {};
    std::error_code ec;
    const bool sameDirectory = fs::read_symlink(pinnedParent, ec) == parent &&
        ::fstatat(parentFd, name.c_str(), &after, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(after.st_mode) && after.st_dev == before.st_dev && after.st_ino == before.st_ino;
    if (sameDirectory) {
        fs::remove_all(pinnedParent / name, ec);
    }
    if (parentFd != opt) {
        ::close(parentFd);
    }
    ::close(opt);
    if (!sameDirectory) {
        return refuse();
    }
    if (ec) {
        std::cerr << "cannot remove " << directory.string() << ": " << ec.message() << '\n';
        return 1;
    }
    return 0;
}

int removePlannedPaths(int argc, char **argv) {
    if (argc < 6) {
        std::cerr << "invalid --remove-paths arguments\n";
        return 64;
    }

    fs::path ownerHome = fs::path(argv[2]).lexically_normal();
    fs::path ownerDataHome = fs::path(argv[3]).lexically_normal();
    if (!ownerHome.is_absolute() || !ownerDataHome.is_absolute()) {
        std::cerr << "owner paths must be absolute\n";
        return 64;
    }
    if (std::string(argv[4]) == "--opt-desktop" && argc == 9 && std::string(argv[7]) == "app-dir") {
        return removeOptDirectory(fs::path(argv[8]).lexically_normal(), argv[5], argv[6], ownerHome, ownerDataHome);
    }
    if (((argc - 4) % 2) != 0) {
        std::cerr << "invalid --remove-paths arguments\n";
        return 64;
    }

    struct Target {
        std::string kind;
        fs::path path;
    };

    std::vector<Target> targets;
    for (int i = 4; i < argc; i += 2) {
        Target target{argv[i], fs::path(argv[i + 1]).lexically_normal()};
        if (!target.path.is_absolute()) {
            std::cerr << "target path must be absolute: " << target.path.string() << '\n';
            return 64;
        }

        std::string error;
        if (!isSafeRemovalTarget(target.kind, target.path, ownerHome, ownerDataHome, error)) {
            std::cerr << error << '\n';
            return 65;
        }
        targets.push_back(std::move(target));
    }

    // 趁所有目标仍然存在时逐一验证链接。删除一个链接可能使同一链条中的另一个链接失效。
    for (const auto &target : targets) {
        if (target.kind != "command-link") {
            continue;
        }
        bool associated = std::any_of(targets.begin(), targets.end(), [&target](const Target &application) {
            return isApplicationKind(application.kind) &&
                   pointsToApplication(target.path, application.path);
        });
        if (!associated) {
            std::cerr << "refusing unrelated command link: " << target.path.string() << '\n';
            return 65;
        }
    }

    for (const auto &target : targets) {
        std::error_code ec;
        auto status = fs::symlink_status(target.path, ec);
        if (ec || !fs::exists(status)) {
            continue;
        }

        if (fs::is_directory(status)) {
            std::cerr << "refusing directory file target: " << target.path.string() << '\n';
            return 65;
        }
        fs::remove(target.path, ec);

        if (ec) {
            std::cerr << "cannot remove " << target.path.string() << ": " << ec.message() << '\n';
            return 1;
        }
    }

    return 0;
}

} // kde_uninstall 命名空间结束
