#include "kde_uninstall/ui.h"

#include "kde_uninstall/command.h"
#include "kde_uninstall/paths.h"

#include <QFile>
#include <QProcess>

#include <iostream>
#include <string>

namespace kde_uninstall {
namespace {

constexpr const char *kErrorTitle = "卸载失败";

void notify(const std::string &title, const std::string &message) {
    if (commandExists("notify-send")) {
        runNoCapture({"notify-send", "--", title, message});
    }
}

std::string formatShellArguments(const std::vector<std::string> &args) {
    std::string command;
    for (const auto &arg : args) {
        if (!command.empty()) {
            command += ' ';
        }
        if (!arg.empty() && arg.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_@%+=:,./-") == std::string::npos) {
            command += arg;
            continue;
        }
        command += '\'';
        for (char c : arg) {
            if (c == '\'') {
                command += "'\\''";
            } else {
                command += c;
            }
        }
        command += '\'';
    }
    return command;
}

// 十六进制编码使含有换行符的路径和备注仍能保存在同一条协议记录中。
void writeShellField(const std::string &value) {
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char byte : value) {
        std::cout << hex[byte >> 4] << hex[byte & 15];
    }
}

std::string removalTargetPreview(const RemovalPlan &plan) {
    std::string preview;
    for (const auto &target : plan.removalTargets) {
        if (!preview.empty()) {
            preview += '\n';
        }
        preview += target.path;
    }
    return preview;
}

QStringList processArguments(const std::vector<std::string> &command) {
    QStringList arguments;
    for (std::size_t index = 1; index < command.size(); ++index) {
        arguments.append(QFile::decodeName(command[index].c_str()));
    }
    return arguments;
}

int runRemovalStep(const std::vector<std::string> &command, QString &details) {
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(QFile::decodeName(command.front().c_str()), processArguments(command));
    if (!process.waitForStarted() || !process.waitForFinished(-1) ||
        process.exitStatus() != QProcess::NormalExit) {
        details = process.errorString();
        return 1;
    }
    if (process.exitCode() != 0) {
        details = QString::fromLocal8Bit(process.readAll().right(65536)).trimmed();
    }
    return process.exitCode();
}

} // 匿名命名空间结束

void showError(const std::string &message) {
    if (commandExists("kdialog")) {
        runNoCapture({"kdialog", "--title", kErrorTitle, "--error", message});
    } else if (commandExists("zenity")) {
        runNoCapture({"zenity", "--error", "--title=" + std::string(kErrorTitle),
                      "--no-markup", "--text=" + message});
    } else {
        notify(kErrorTitle, message);
    }
    std::cerr << message << '\n';
}

std::string formatRemovalCommand(const RemovalPlan &plan) {
    return formatShellArguments(plan.command);
}

int runDesktopRemoval(const RemovalPlan &plan) {
    const bool privileged = plan.command.front() == "pkexec";
    if (privileged && !commandExists("pkexec")) {
        showError("找不到 pkexec，无法请求管理员权限。请安装 Polkit 并启用桌面认证代理。");
        return 1;
    }

    QString details;
    const int status = runRemovalStep(plan.command, details);
    // Plasma 认证代理可能将关闭提示框报告为授权被拒绝。
    if (privileged && (status == 126 ||
        (status == 127 && details.startsWith(QStringLiteral("Error executing command as another user: Not authorized"))))) {
        return 0;
    }
    if (status != 0) {
        showError("未能卸载“" + plan.displayName + "”。\n" + details.toStdString());
    }
    return status;
}

void showShellError(const std::string &message) {
    std::cout << "error ";
    writeShellField(message);
    std::cout << std::endl;
}

void showShellRemovalCommand(const RemovalPlan &plan) {
    std::cout << "command ";
    writeShellField(formatRemovalCommand(plan));
    std::cout << ' ';
    writeShellField(plan.note);
    if (!plan.removalTargets.empty()) {
        std::cout << ' ';
        writeShellField(removalTargetPreview(plan));
    }
    std::cout << std::endl;
}

void refreshKdeCache() {
    if (commandExists("kbuildsycoca6")) {
        runCapture({"kbuildsycoca6", "--noincremental"});
    } else if (commandExists("kbuildsycoca5")) {
        runCapture({"kbuildsycoca5", "--noincremental"});
    }
    if (commandExists("update-desktop-database")) {
        runCapture({"update-desktop-database", localApplicationsDir().string()});
    }
}

} // kde_uninstall 命名空间结束
