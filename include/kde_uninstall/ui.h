#pragma once

#include "kde_uninstall/types.h"

#include <string>

namespace kde_uninstall {

void showError(const std::string &message);
void showShellError(const std::string &message);
std::string formatRemovalCommand(const RemovalPlan &plan);
int confirmDesktopRemoval(RemovalPlan plan);
void showShellRemovalCommand(const std::string &command, const std::string &note);
void refreshKdeCache();

} // namespace kde_uninstall
