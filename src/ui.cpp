#include "kde_uninstall/ui.h"

#include "kde_uninstall/command.h"
#include "kde_uninstall/paths.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QDialog>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScreen>
#include <QStyle>
#include <QTextEdit>
#include <QTimer>
#include <QtMath>

#include <algorithm>
#include <cstdlib>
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

QString fromUtf8(const std::string &value) {
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

QLabel *wrappedLabel(const QString &text) {
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    return label;
}

QColor windowTextBlend(const QPalette &palette, qreal amount) {
    const auto background = palette.color(QPalette::Window);
    const auto foreground = palette.color(QPalette::WindowText);
    return QColor::fromRgbF(background.redF()   * (1 - amount) + foreground.redF()   * amount,
                            background.greenF() * (1 - amount) + foreground.greenF() * amount,
                            background.blueF()  * (1 - amount) + foreground.blueF()  * amount);
}

QTextEdit *removalPreview(const QString &text, const QString &label, const QPalette &palette) {
    auto *preview = new QTextEdit;
    preview->setReadOnly(true);
    preview->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    preview->setFocusPolicy(Qt::ClickFocus);
    preview->setAccessibleName(label);
    preview->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    preview->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    preview->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    preview->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    preview->setStyleSheet(QStringLiteral("QTextEdit { background-color: %1; border: none; border-radius: 6px; }")
                               .arg(windowTextBlend(palette, 0.07).name()));

    auto *document = preview->document();
    document->setDocumentMargin(8);
    QObject::connect(document->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged,
                     preview, [preview](const QSizeF &size) {
                         preview->setFixedHeight(std::clamp(qCeil(size.height()), 30, 152));
                     });
    preview->setPlainText(text);
    return preview;
}

bool needsTerminal(const RemovalPlan &plan) {
    // 这些包管理器可能要求用户确认额外变更，因此显示完整的事务。
    return plan.command.front() == "sudo" ||
           (!plan.preparationCommand.empty() && plan.preparationCommand.front() == "sudo") ||
           plan.manager == "apt" || plan.manager == "dnf" || plan.manager == "zypper" ||
           plan.manager == "xbps" || plan.manager == "eopkg";
}

QStringList processArguments(const std::vector<std::string> &command) {
    QStringList arguments;
    for (std::size_t index = 1; index < command.size(); ++index) {
        arguments.append(QFile::decodeName(command[index].c_str()));
    }
    return arguments;
}

bool launchInTerminal(const RemovalPlan &plan, const std::string &command) {
    QString program = QFile::decodeName(plan.command.front().c_str());
    QStringList arguments = processArguments(plan.command);
    if (!plan.preparationCommand.empty()) {
        program = QStringLiteral("sh");
        arguments = QStringList{QStringLiteral("-c"), QFile::decodeName(command.c_str())};
    }
    arguments.prepend(program);
    if (commandExists("konsole")) {
        return QProcess::startDetached(QStringLiteral("konsole"),
                                       QStringList{QStringLiteral("--separate"), QStringLiteral("--hold"),
                                                   QStringLiteral("-e")} + arguments);
    }
    if (commandExists("x-terminal-emulator")) {
        return QProcess::startDetached(QStringLiteral("x-terminal-emulator"),
                                       QStringList{QStringLiteral("-e")} + arguments);
    }
    return false;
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
    const auto removal = formatShellArguments(plan.command);
    if (plan.preparationCommand.empty()) {
        return removal;
    }
    return formatShellArguments(plan.preparationCommand) + " && " + removal;
}

int confirmDesktopRemoval(RemovalPlan plan) {
    if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY") && !std::getenv("QT_QPA_PLATFORM")) {
        std::cerr << "无法打开图形确认窗口。\n";
        std::cout << formatRemovalCommand(plan) << '\n';
        return 1;
    }

    const bool terminal = needsTerminal(plan);
    if (plan.manager == "pacman") {
        // pacman -R 以指定的包为卸载目标，并拒绝破坏依赖关系的操作。
        plan.command.insert(plan.command.end() - 1, "--noconfirm");
    }
    const auto command = formatRemovalCommand(plan);

    int argc = 1;
    char program[] = "kde-uninstall";
    char *argv[] = {program, nullptr};
    QApplication app(argc, argv);
    const auto name = fromUtf8(plan.displayName);
    const auto title = QStringLiteral("卸载 %1").arg(name);
    QApplication::setApplicationDisplayName(title);
    const auto deleteIcon = QIcon::fromTheme(QStringLiteral("edit-delete"),
                                             app.style()->standardIcon(QStyle::SP_TrashIcon));
    QApplication::setWindowIcon(deleteIcon);

    QDialog dialog(nullptr, Qt::Dialog | Qt::WindowTitleHint |
                                Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint | Qt::CustomizeWindowHint);
    dialog.setWindowTitle(title);
    dialog.setWindowIcon(deleteIcon);
    dialog.setFixedWidth(std::min(520, dialog.screen()->availableGeometry().width() - 24));

    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(20, 20, 20, 16);
    layout->setSpacing(18);

    auto *body = new QHBoxLayout;
    body->setSpacing(16);
    layout->addLayout(body);
    auto *warning = new QLabel;
    warning->setAccessibleName(QStringLiteral("警告"));
    const auto warningIcon = QIcon::fromTheme(QStringLiteral("dialog-warning"),
                                             dialog.style()->standardIcon(QStyle::SP_MessageBoxWarning));
    warning->setPixmap(warningIcon.pixmap(QSize(26, 26)));
    body->addWidget(warning, 0, Qt::AlignTop);

    auto *content = new QVBoxLayout;
    content->setSpacing(6);
    body->addLayout(content, 1);
    auto *question = wrappedLabel(QStringLiteral("确定卸载“%1”吗？").arg(name));
    auto headingFont = question->font();
    headingFont.setBold(true);
    headingFont.setPointSizeF(headingFont.pointSizeF() * 1.15);
    question->setFont(headingFont);
    content->addWidget(question);
    content->addSpacing(3);

    auto mutedPalette = dialog.palette();
    mutedPalette.setColor(QPalette::WindowText, windowTextBlend(mutedPalette, 0.72));
    const auto addDetail = [&](const QString &text) {
        auto *label = wrappedLabel(text);
        label->setPalette(mutedPalette);
        content->addWidget(label);
    };
    addDetail(QStringLiteral("来源：%1").arg(fromUtf8(plan.manager)));
    if (plan.removalTargets.empty() && !plan.packageName.empty()) {
        addDetail(QStringLiteral("软件包：%1").arg(fromUtf8(plan.packageName)));
    }
    content->addSpacing(8);
    const bool targetsOnly = !plan.removalTargets.empty();
    const auto previewLabel = targetsOnly ? QStringLiteral("将校验并删除") : QStringLiteral("将执行");
    addDetail(previewLabel);
    const auto previewText = targetsOnly ? removalTargetPreview(plan) : command;
    content->addWidget(removalPreview(fromUtf8(previewText), previewLabel, dialog.palette()));
    if (!plan.note.empty()) {
        addDetail(fromUtf8(plan.note));
    }
    if (terminal) {
        addDetail(QStringLiteral("将在终端中运行，可在终端中查看并确认卸载详情。"));
    }

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    buttons->addStretch();
    auto *remove = new QPushButton(deleteIcon, QStringLiteral("卸载"));
    const auto cancelIcon = QIcon::fromTheme(QStringLiteral("dialog-cancel"),
                                             dialog.style()->standardIcon(QStyle::SP_DialogCancelButton));
    auto *cancel = new QPushButton(cancelIcon, QStringLiteral("取消"));
    remove->setAutoDefault(false);
    cancel->setDefault(true);
    cancel->setFocus();
    buttons->addWidget(remove);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);
    QObject::connect(remove, &QPushButton::clicked, &dialog, &QDialog::accept);
    QObject::connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    // 显示对话框时，文档会按视口宽度自动换行。
    QTimer::singleShot(0, &dialog, [&dialog, layout] {
        layout->activate();
        dialog.resize(dialog.width(), layout->heightForWidth(dialog.width()));
    });

    if (dialog.exec() != QDialog::Accepted) {
        return 0;
    }

    QString details;
    int status = 0;
    if (terminal) {
        if (!launchInTerminal(plan, command)) {
            status = 1;
            details = QStringLiteral("无法打开终端。请安装 Konsole 或使用支持 x-terminal-emulator 的终端。");
        }
    } else {
        for (const auto *step : {&plan.preparationCommand, &plan.command}) {
            if (step->empty()) {
                continue;
            }
            status = runRemovalStep(*step, details);
            // Plasma 认证代理可能将关闭提示框报告为授权被拒绝。
            const bool authorizationEnded = status == 126 ||
                (status == 127 && details.section(QLatin1Char('\n'), 0, 0) ==
                    QStringLiteral("Error executing command as another user: Not authorized"));
            if (step->front() == "pkexec" && authorizationEnded) {
                return 0;
            }
            if (status != 0) {
                break;
            }
        }
    }
    if (status != 0) {
        QMessageBox error(QMessageBox::Critical, fromUtf8(kErrorTitle),
                          QStringLiteral("未能卸载“%1”。").arg(name), QMessageBox::Ok);
        error.setTextFormat(Qt::PlainText);
        error.setDetailedText(details);
        error.exec();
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
