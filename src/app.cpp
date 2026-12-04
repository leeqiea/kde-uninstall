#include "kde_uninstall/app.h"

#include "kde_uninstall/integration.h"
#include "kde_uninstall/package_manager.h"
#include "kde_uninstall/constants.h"
#include "kde_uninstall/ui.h"

#include <exception>
#include <iostream>
#include <string>

namespace kde_uninstall {
namespace {

void printStats(const PatchStats &stats, const std::string &mode) {
    std::cout << mode << " complete\n";
    std::cout << "patched: " << stats.patched << '\n';
    std::cout << "created: " << stats.created << '\n';
    std::cout << "skipped: " << stats.skipped << '\n';
    std::cout << "removed stale: " << stats.removedStale << '\n';
    if (!stats.errors.empty()) {
        std::cout << "errors:\n";
        for (const auto &error : stats.errors) {
            std::cout << "  " << error << '\n';
        }
    }
}

void printHelp() {
    std::cout << "KDE Plasma and GNOME application launcher uninstall action\n\n"
              << "Usage:\n"
              << "  kde-uninstall                 Install or refresh launcher uninstall action\n"
              << "  kde-uninstall --install       Install or refresh launcher uninstall action\n"
              << "  kde-uninstall --install-gnome Install or refresh the GNOME Shell extension\n"
              << "  kde-uninstall --restore       Remove launcher action added by this tool\n"
              << "  kde-uninstall --uninstall-desktop <file.desktop>\n"
              << "                                Confirm and uninstall an application from its launcher\n"
              << "  kde-uninstall --print-uninstall-command <file.desktop>\n"
              << "                                Print the uninstall command to stdout\n"
              << "  kde-uninstall --remove-paths <home> <data-home> <kind> <path>...\n"
              << "                                Internal guarded removal entry\n\n"
              << "The installer uses ~/.local/bin and the user XDG data directory.\n";
}

} // namespace

int runApp(int argc, char **argv) {
    const bool shellDialog = argc == 3 && std::string(argv[1]) == "--uninstall-shell";
    const bool terminalOutput = argc == 3 && std::string(argv[1]) == "--print-uninstall-command";
    try {
        if (shellDialog) {
            return showDesktopUninstallCommand(argv[2], CommandOutput::GnomeShell);
        }
        if (terminalOutput) {
            return showDesktopUninstallCommand(argv[2], CommandOutput::Terminal);
        }
        if (argc == 1 || (argc == 2 && std::string(argv[1]) == "--install") ||
            (argc == 2 && std::string(argv[1]) == "--refresh")) {
            const bool gnomeOnly = std::filesystem::path(argv[0]).filename() == kGnomeProgramName;
            printStats(installIntegration(gnomeOnly), gnomeOnly ? "install GNOME" : "install");
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--install-gnome") {
            printStats(installIntegration(true), "install GNOME");
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--restore") {
            printStats(restoreIntegration(), "restore");
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "--uninstall-desktop") {
            return showDesktopUninstallCommand(argv[2], CommandOutput::Desktop);
        }
        if (argc >= 6 && std::string(argv[1]) == "--remove-paths") {
            return removePlannedPaths(argc, argv);
        }
        if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
            printHelp();
            return 0;
        }
        printHelp();
        return 64;
    } catch (const std::exception &error) {
        if (terminalOutput) {
            std::cerr << error.what() << '\n';
        } else {
            (shellDialog ? showShellError : showError)(error.what());
        }
        return 1;
    }
}

} // namespace kde_uninstall
