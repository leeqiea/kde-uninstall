#pragma once

#include "kde_uninstall/types.h"

#include <filesystem>

namespace kde_uninstall {

enum class CommandOutput { Desktop, GnomeShell, Terminal };

int showDesktopUninstallCommand(const std::filesystem::path &desktopPath, CommandOutput output);
PatchStats installIntegration(bool gnomeOnly = false);
PatchStats restoreIntegration();

} // namespace kde_uninstall
