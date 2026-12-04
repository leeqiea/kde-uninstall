#include "kde_uninstall/integration.h"

#include "kde_uninstall/command.h"
#include "kde_uninstall/constants.h"
#include "kde_uninstall/desktop_file.h"
#include "kde_uninstall/package_manager.h"
#include "kde_uninstall/paths.h"
#include "kde_uninstall/string_utils.h"
#include "kde_uninstall/ui.h"

#include "gnome_extension_assets.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>

namespace fs = std::filesystem;

namespace kde_uninstall {

namespace {

constexpr const char *kGnomeExtensionUuid = "kde-uninstall@local";

fs::path gnomeExtensionDir() {
    return dataHome() / "gnome-shell" / "extensions" / kGnomeExtensionUuid;
}

bool gnomeSession() {
    const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (!desktop) {
        return false;
    }
    auto desktops = split(desktop, ':');
    return std::find(desktops.begin(), desktops.end(), "GNOME") != desktops.end();
}

void installGnomeExtension(PatchStats &stats) {
    const auto dir = gnomeExtensionDir();
    for (const auto &[name, contents] : {std::pair{"extension.js", kGnomeExtensionJs},
                                         std::pair{"metadata.json", kGnomeMetadata}}) {
        const auto target = dir / name;
        const auto lines = split(contents, '\n');
        const bool existed = fs::exists(target);
        if (!existed || !sameLines(readLines(target), lines)) {
            writeLinesAtomic(target, lines);
            ++stats.patched;
            if (!existed) {
                ++stats.created;
            }
        }
    }
    if (commandExists("gnome-extensions")) {
        runNoCapture({"gnome-extensions", "enable", kGnomeExtensionUuid});
    }
    std::cout << "GNOME Shell 51: log out and back in to load the extension. If needed, run\n"
              << "  gnome-extensions enable " << kGnomeExtensionUuid << '\n';
}

void removeGnomeExtension(PatchStats &stats) {
    const auto dir = gnomeExtensionDir();
    if (!fs::exists(dir)) {
        return;
    }
    if (commandExists("gnome-extensions") &&
        runNoCapture({"gnome-extensions", "disable", kGnomeExtensionUuid}) != 0) {
        std::cout << "Log out and back in to unload the GNOME extension.\n";
    }
    for (const auto *name : {"metadata.json", "extension.js"}) {
        std::error_code error;
        const auto path = dir / name;
        if (fs::remove(path, error)) {
            ++stats.removedStale;
        } else if (error) {
            stats.errors.push_back("cannot remove " + path.string() + ": " + error.message());
        }
    }
    std::error_code error;
    fs::remove(dir, error);
}

} // namespace

fs::path kickerActionProviderPath() {
    return kickerActionsDir() / kKickerActionProviderFile;
}

void cleanupLegacyDesktopActions(PatchStats &stats) {
    fs::path localApps = localApplicationsDir();
    if (!fs::exists(localApps)) {
        return;
    }

    std::error_code ec;
    for (fs::recursive_directory_iterator it(localApps, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (!it->is_regular_file(ec) || it->path().extension() != ".desktop") {
            continue;
        }
        try {
            auto lines = readLines(it->path());
            if (!desktopBool(lines, kManagedKey)) {
                continue;
            }
            if (desktopBool(lines, kGeneratedKey)) {
                fs::remove(it->path());
                ++stats.removedStale;
                continue;
            }
            auto unpatched = unpatchDesktopFile(lines);
            if (!sameLines(lines, unpatched)) {
                writeLinesAtomic(it->path(), unpatched);
                ++stats.patched;
            }
        } catch (const std::exception &error) {
            stats.errors.push_back(error.what());
        }
    }
}

void installKickerActionProvider(const fs::path &binaryPath, PatchStats &stats) {
    fs::create_directories(kickerActionsDir());

    fs::path target = kickerActionProviderPath();
    auto provider = kickerActionProviderFile(binaryPath);
    bool existed = fs::exists(target);
    if (!existed || !sameLines(readLines(target), provider)) {
        writeLinesAtomic(target, provider);
        ++stats.patched;
        if (!existed) {
            ++stats.created;
        }
    }
}

void removeKickerActionProvider(PatchStats &stats) {
    fs::path target = kickerActionProviderPath();
    if (!fs::exists(target)) {
        return;
    }

    std::error_code ec;
    fs::remove(target, ec);
    if (ec) {
        stats.errors.push_back("cannot remove " + target.string() + ": " + ec.message());
    } else {
        ++stats.removedStale;
    }
}

int showDesktopUninstallCommand(const fs::path &desktopPath, CommandOutput output) {
    auto reportError = [output](const std::string &message) {
        switch (output) {
        case CommandOutput::Desktop:
            showError(message);
            break;
        case CommandOutput::GnomeShell:
            showShellError(message);
            break;
        case CommandOutput::Terminal:
            std::cerr << message << '\n';
            break;
        }
    };

    if (!fs::exists(desktopPath)) {
        reportError("找不到启动器文件：" + desktopPath.string());
        return 2;
    }

    auto plan = removalPlanForDesktop(fs::absolute(desktopPath));
    if (!plan || plan->command.empty()) {
        const auto reason = plan && !plan->note.empty() ? plan->note : "没有找到可用的卸载命令。";
        reportError(reason + "\n启动器：" + desktopPath.string());
        return 3;
    }

    switch (output) {
    case CommandOutput::Desktop:
        return confirmDesktopRemoval(std::move(*plan));
    case CommandOutput::GnomeShell:
        showShellRemovalCommand(formatRemovalCommand(*plan), plan->note);
        break;
    case CommandOutput::Terminal:
        std::cout << formatRemovalCommand(*plan) << '\n';
        if (!plan->note.empty()) {
            std::cerr << plan->note << '\n';
        }
        break;
    }
    return 0;
}

bool patchOneDesktop(const fs::path &root,
                     const fs::path &sourceDesktop,
                     const fs::path &binaryPath,
                     PatchStats &stats) {
    fs::path localApps = localApplicationsDir();
    std::string desktopId = desktopIdFor(root, sourceDesktop);
    fs::path targetDesktop = isUnderPath(sourceDesktop, localApps) ? sourceDesktop : localApps / desktopId;
    bool targetIsGenerated = !isUnderPath(sourceDesktop, localApps);

    std::vector<std::string> sourceLines;
    try {
        sourceLines = readLines(sourceDesktop);
    } catch (const std::exception &error) {
        stats.errors.push_back(error.what());
        return false;
    }

    if (generatedCopyPointsToMissingSource(sourceLines)) {
        std::error_code ec;
        fs::remove(sourceDesktop, ec);
        if (!ec) {
            ++stats.removedStale;
        }
        return false;
    }

    fs::path realSource = sourceDesktop;
    if (isUnderPath(sourceDesktop, localApps) && desktopBool(sourceLines, kGeneratedKey)) {
        if (auto source = getKey(sourceLines, "Desktop Entry", kSourceKey); source && fs::exists(trim(*source))) {
            realSource = trim(*source);
            targetIsGenerated = true;
            try {
                sourceLines = readLines(realSource);
            } catch (const std::exception &error) {
                stats.errors.push_back(error.what());
                return false;
            }
        }
    }

    if (!isDesktopApplication(sourceLines)) {
        ++stats.skipped;
        return false;
    }

    if (targetDesktop != sourceDesktop && fs::exists(targetDesktop)) {
        auto targetLines = readLines(targetDesktop);
        if (!desktopBool(targetLines, kGeneratedKey)) {
            ++stats.skipped;
            return false;
        }
    }

    auto patched = patchDesktopFile(sourceLines, targetDesktop, realSource, binaryPath, targetIsGenerated);
    bool existed = fs::exists(targetDesktop);
    if (!existed || !sameLines(readLines(targetDesktop), patched)) {
        if (existed && !desktopBool(readLines(targetDesktop), kGeneratedKey)) {
            fs::path backup = targetDesktop;
            backup += ".kde-uninstall.bak";
            if (!fs::exists(backup)) {
                std::error_code ec;
                fs::copy_file(targetDesktop, backup, fs::copy_options::none, ec);
            }
        }
        writeLinesAtomic(targetDesktop, patched);
        ++stats.patched;
        if (!existed) {
            ++stats.created;
        }
    }
    return true;
}

PatchStats installIntegration(bool gnomeOnly) {
    PatchStats stats;
    if (!gnomeOnly) {
        const fs::path binaryPath = installSelf();
        cleanupLegacyDesktopActions(stats);
        installKickerActionProvider(binaryPath, stats);
        refreshKdeCache();
    }
    if (gnomeOnly || gnomeSession()) {
        installSelf(kGnomeProgramName);
        installGnomeExtension(stats);
    }
    return stats;
}

PatchStats restoreIntegration() {
    PatchStats stats;
    removeKickerActionProvider(stats);
    removeGnomeExtension(stats);
    cleanupLegacyDesktopActions(stats);
    refreshKdeCache();
    return stats;
}

} // namespace kde_uninstall
