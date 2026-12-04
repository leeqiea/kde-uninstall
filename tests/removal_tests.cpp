#include "kde_uninstall/command.h"
#include "kde_uninstall/package_manager.h"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace ku = kde_uninstall;

namespace {

void require(bool condition, const std::string &message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void write(const fs::path &path, const std::string &content, bool executable = false) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path);
    output << content;
    output.close();
    require(bool(output), "cannot create fixture: " + path.string());
    if (executable) {
        fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
    }
}

struct Fixture {
    fs::path root;
    fs::path home;
    fs::path data;
    fs::path tools;
    std::vector<std::pair<std::string, std::string>> environment;
    std::vector<std::string> unset;

    Fixture() {
        char pattern[] = "/tmp/kde-uninstall-tests-XXXXXX";
        char *created = ::mkdtemp(pattern);
        require(created != nullptr, "mkdtemp failed");
        root = created;
        home = root / "home";
        data = home / ".local/share";
        tools = root / "tools";
        for (const auto &dir : {home / ".local/bin", home / "bin", data / "applications", tools}) {
            fs::create_directories(dir);
        }
        setEnvironment("HOME", home.string());
        setEnvironment("XDG_DATA_HOME", data.string());
        setEnvironment("PATH", tools.string() + ":" + (home / ".local/bin").string() + ":/usr/local/bin");
    }

    void setEnvironment(const std::string &name, const std::string &value) {
        if (const char *old = std::getenv(name.c_str())) {
            environment.emplace_back(name, old);
        } else {
            unset.push_back(name);
        }
        ::setenv(name.c_str(), value.c_str(), 1);
    }

    ~Fixture() {
        for (const auto &entry : environment) {
            ::setenv(entry.first.c_str(), entry.second.c_str(), 1);
        }
        for (const auto &name : unset) {
            ::unsetenv(name.c_str());
        }
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path desktop(const std::string &name, const std::string &exec, const std::string &extra = "") {
        fs::path path = data / "applications" / name;
        write(path, "[Desktop Entry]\nType=Application\nName=Test App\nExec=" + exec + "\n" + extra);
        return path;
    }
};

bool hasTarget(const ku::RemovalPlan &plan, const std::string &kind, const fs::path &path) {
    return std::any_of(plan.removalTargets.begin(), plan.removalTargets.end(), [&](const auto &target) {
        return target.kind == kind && fs::path(target.path) == path;
    });
}

int remove(const Fixture &fixture, const std::vector<std::pair<std::string, fs::path>> &targets) {
    std::vector<std::string> args = {"removal-tests", "--remove-paths", fixture.home.string(), fixture.data.string()};
    for (const auto &target : targets) {
        args.push_back(target.first);
        args.push_back(target.second.string());
    }
    std::vector<char *> argv;
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    return ku::removePlannedPaths(static_cast<int>(argv.size()), argv.data());
}

int removePlan(const Fixture &, const ku::RemovalPlan &plan) {
    const auto result = ku::runCapture(plan.command);
    if (result.exitCode != 0) {
        std::cerr << result.output;
    }
    return result.exitCode;
}

void appImageTests() {
    Fixture fixture;
    auto image = fixture.home / "Applications/Test.AppImage";
    write(image, "#!/bin/sh\nexit 0\n", true);
    auto link = fixture.home / ".local/bin/test-app";
    fs::create_symlink(image, link);
    auto desktop = fixture.desktop("test.desktop", "env DATA=/some/path test-app %U", "Icon=Test\n");
    auto icon = fixture.data / "icons/hicolor/64x64/apps/Test.png";
    write(icon, "icon");
    auto unrelated = fixture.desktop("other.desktop", "/unrelated/program");
    auto config = fixture.home / ".config/Test/settings";
    write(config, "matching user data");
    auto otherConfig = fixture.home / ".config/Other/settings";
    write(otherConfig, "keep unrelated user data");
    auto vendorConfig = fixture.home / ".config/JetBrains/Test2026.1/options";
    write(vendorConfig, "matching vendor product data");
    auto plan = ku::removalPlanForDesktop(desktop);
    require(plan && plan->manager == "AppImage", "AppImage through env and PATH link not recognized");
    require(plan->removalTargets.size() == 1 && hasTarget(*plan, "appimage", image),
            "AppImage plan selected files other than the application");
    require(removePlan(fixture, *plan) == 0, "AppImage removal failed");
    require(!fs::exists(image) && fs::is_symlink(link) && fs::exists(desktop) && fs::exists(icon),
            "AppImage removal affected launchers, links or icons");
    require(fs::exists(config) && fs::exists(vendorConfig) && fs::exists(otherConfig) && fs::exists(unrelated),
            "AppImage removal affected user settings or unrelated files");
    require(remove(fixture, {{"data-dir", config.parent_path()}}) != 0 && fs::exists(config),
            "old user data target accepted");

    auto valid = fixture.desktop("valid.desktop", "/unused");
    require(remove(fixture, {{"desktop", valid}, {"opt-dir", "/opt"}}) != 0,
            "unsafe /opt target accepted");
    require(fs::exists(valid), "validation failure caused partial deletion");

    auto outside = fixture.root / "outside/escape.desktop";
    write(outside, "keep");
    fs::create_directory_symlink(outside.parent_path(), fixture.data / "applications/escape");
    require(remove(fixture, {{"desktop", fixture.data / "applications/escape/escape.desktop"}}) != 0,
            "symlinked parent escaped application directory");
    require(fs::exists(outside), "outside launcher removed");
}

void optTests() {
    require(std::getenv("KDE_UNINSTALL_TEST_SANDBOX") && ::geteuid() == 0,
            "opt tests require the CTest bubblewrap sandbox");
    Fixture fixture;
    write("/usr/local/bin/pacman", "#!/bin/sh\n"
          "missing=0\nfor path do\ncase \"$path\" in\n-Qqo|--) continue;;\nesac\n"
          "echo \"error: No package owns $path\" >&2; missing=$((missing+1));\ndone\nexit \"$missing\"\n", true);
    const fs::path root = "/opt/2026 测试软件";
    const auto executable = root / "runtime/start";
    write(executable, "#!/bin/sh\nexit 0\n", true);
    write(root / "resources/data", "bundle data");
    write("/opt/other-app/keep", "keep sibling app");
    fs::create_symlink(executable, "/usr/local/bin/opt-test");
    auto link = fixture.home / ".local/bin/opt-test-alias";
    fs::create_symlink("/usr/local/bin/opt-test", link);
    auto desktop = fixture.desktop("manual.desktop", "opt-test-alias %U");
    auto related = fixture.desktop("manual-alt.desktop", "bash -c '\"/opt/2026 测试软件/runtime/start\" %U'");
    write(root / "app.desktop", "[Desktop Entry]\nType=Application\nName=Internal\nExec=opt-test-alias\n");
    fs::create_symlink(root / "app.desktop", "/usr/share/applications/manual-linked.desktop");
    auto unrelated = fixture.desktop("unrelated.desktop", "/opt/other-app/run");

    auto plan = ku::removalPlanForDesktop(desktop);
    require(plan && plan->manager == "未知来源" && plan->packageName == executable &&
                hasTarget(*plan, "file", executable) && !hasTarget(*plan, "app-dir", root),
            "/opt launcher did not select only its executable");
    require(plan->removalTargets.size() == 1, "/opt executable plan selected other files");

    // 遇到常见包装命令时，必须找出实际执行的程序，不能选中 shell 或 env 所属的软件包。
    for (const auto &exec : {"env -i -u OLD DATA=/tmp \"/opt/2026 测试软件/runtime/start\" %f",
                             "/bin/sh \"/opt/2026 测试软件/runtime/start\"",
                             "bash -lc 'exec \"/opt/2026 测试软件/runtime/start\" %U'"}) {
        auto wrapped = ku::removalPlanForDesktop(fixture.desktop("wrapped.desktop", exec));
        require(wrapped && wrapped->packageName == executable, "wrapper payload not recognized: " + std::string(exec));
    }
    auto relative = ku::removalPlanForDesktop(fixture.desktop("relative.desktop", "./runtime/start", "Path=" + root.string() + "\n"));
    require(relative && relative->packageName == executable, "Path-relative executable not recognized");
    for (const auto &exec : {"sh -c 'echo test; opt-test-alias'", "env -u", "bash -c", "\"unclosed"}) {
        auto invalid = ku::removalPlanForDesktop(fixture.desktop("invalid.desktop", exec));
        require(invalid && invalid->manager == "仅清理启动器" &&
                    hasTarget(*invalid, "desktop", fixture.data / "applications/invalid.desktop") &&
                    invalid->removalTargets.size() == 1,
                "ambiguous wrapper must fall back to launcher-only removal: " + std::string(exec));
    }

    auto vendor = fs::path("/opt/jetbrains/IDE 2026");
    write(vendor / "bin/run", "#!/bin/sh\n", true);
    auto vendorPlan = ku::removalPlanForDesktop(fixture.desktop("vendor.desktop", "\"" + (vendor / "bin/run").string() + "\""));
    require(vendorPlan && vendorPlan->packageName == vendor / "bin/run", "vendor executable not selected");
    write("/opt/google/chrome/chrome", "#!/bin/sh\n", true);
    auto chrome = ku::removalPlanForDesktop(fixture.desktop("chrome.desktop", "/opt/google/chrome/chrome"));
    require(chrome && hasTarget(*chrome, "app-dir", "/opt/google/chrome"),
            "vendor app directory not selected");

    write("/opt/bin/shared-app", "#!/bin/sh\n", true);
    auto shared = ku::removalPlanForDesktop(fixture.desktop("shared.desktop", "/opt/bin/shared-app"));
    require(shared && hasTarget(*shared, "file", "/opt/bin/shared-app") &&
                !hasTarget(*shared, "app-dir", "/opt/bin"),
            "shared /opt/bin must remove only the program file");
    write("/opt/standalone", "#!/bin/sh\n", true);
    auto standalone = ku::removalPlanForDesktop(fixture.desktop("standalone.desktop", "/opt/standalone"));
    require(standalone && hasTarget(*standalone, "file", "/opt/standalone") &&
                !hasTarget(*standalone, "app-dir", "/opt"),
            "loose /opt executable must remove only the file");
    require(remove(fixture, {{"opt-dir", "/opt/jetbrains"}}) != 0, "vendor container removal accepted");
    require(remove(fixture, {{"app-dir", root}}) != 0 && fs::exists(executable),
            "recursive application directory removal accepted");
    require(remove(fixture, {{"command-link", link}}) != 0, "unassociated command link removal accepted");

    // 模拟可执行文件属于某个软件包，而其所在目录不属于任何软件包的情况。
    write(fixture.tools / "rpm", "#!/bin/sh\ncase \"$*\" in\n*runtime/start*) echo fixture-package; exit 0;;\nesac\nexit 1\n", true);
    auto native = ku::removalPlanForDesktop(desktop);
    require(native && native->manager == "rpm" && native->removalTargets.empty(),
            "package-owned executable fell through to file removal");
    fs::remove(fixture.tools / "rpm");

    require(removePlan(fixture, *plan) == 0, "conservative /opt removal failed");
    require(!fs::exists(executable) && fs::exists(related) && fs::is_symlink(link) &&
                fs::is_symlink("/usr/local/bin/opt-test") &&
                fs::is_symlink("/usr/share/applications/manual-linked.desktop"),
            "/opt executable deletion affected launchers or links");
    require(fs::exists(root / "resources/data") && fs::exists(root / "app.desktop") &&
                fs::exists(unrelated) && fs::exists("/opt/other-app/keep") && fs::exists(vendor),
            "files outside the removal plan were removed");
}

void optBundleTests() {
    Fixture fixture;
    const fs::path bundle = "/opt/zed.app-linux-x64-1.2.3";
    const auto program = bundle / "bin/zed";
    const auto icon = bundle / "share/icons/zed.png";
    write(program, "#!/bin/sh\nexit 0\n", true);
    write(bundle / "libexec/zed-editor", "#!/bin/sh\nexit 0\n", true);
    write(icon, "icon");
    write(bundle / "share/applications/org.example.Zed.desktop",
          "[Desktop Entry]\nType=Application\nName=Zed\nExec=zed\n");
    write("/usr/local/bin/zed", "#!/bin/sh\n# /opt/other-app/bin/other\nexec " + program.string() + " \"$@\"\n", true);
    const auto link = fixture.home / ".local/bin/zed";
    fs::create_symlink("/usr/local/bin/zed", link);
    const auto external = fixture.root / "external";
    write(external / "keep", "keep");
    fs::create_directory_symlink(external, bundle / "shared-link");

    const auto desktop = fixture.desktop("zed.desktop", "zed %U");
    const auto plan = ku::removalPlanForDesktop(desktop);
    require(plan && plan->removalTargets.size() == 1 && hasTarget(*plan, "app-dir", bundle),
            "PATH link and shell wrapper did not resolve to the application directory");
    for (const auto &fallback : {"Icon=" + icon.string(), "TryExec=" + program.string(), "Path=" + bundle.string()}) {
        auto recovered = ku::removalPlanForDesktop(fixture.desktop("fallback.desktop", "missing-command",
                                                                  "StartupWMClass=Zed\n" + fallback + "\n"));
        require(recovered && hasTarget(*recovered, "app-dir", bundle), "could not recover from " + fallback);
    }
    const fs::path secondBundle = "/opt/zed.app-2.0";
    write(secondBundle / "bin/zed", "#!/bin/sh\nexit 0\n", true);
    const auto conflicting = fixture.desktop("conflicting.desktop", "missing-command",
        "StartupWMClass=Zed\nTryExec=" + program.string() + "\nPath=" + secondBundle.string() + "\n");
    const auto conflictingPlan = ku::removalPlanForDesktop(conflicting);
    require(conflictingPlan && conflictingPlan->removalTargets.size() == 1 &&
            hasTarget(*conflictingPlan, "desktop", conflicting), "conflicting fallback paths selected an install");

    const auto inlineCommand = fixture.desktop("inline.desktop",
        "bash -lc 'exec " + program.string() + " \"$@\"' bash %U");
    const auto inlinePlan = ku::removalPlanForDesktop(inlineCommand);
    require(inlinePlan && hasTarget(*inlinePlan, "app-dir", bundle), "inline forwarding command not recognized");

    const auto other = bundle / "bin/other-app";
    write(other, "#!/bin/sh\nexit 0\n", true);
    auto mixed = ku::removalPlanForDesktop(desktop);
    require(mixed && hasTarget(*mixed, "file", program) && !hasTarget(*mixed, "app-dir", bundle),
            "unrelated executable did not block recursive removal");
    require(removePlan(fixture, *plan) != 0 && fs::exists(other),
            "guard accepted an application added after planning");
    fs::remove(other);
    const auto refreshedPlan = ku::removalPlanForDesktop(desktop);
    require(refreshedPlan && refreshedPlan->command.front() == "/bin/bash" &&
            hasTarget(*refreshedPlan, "app-dir", bundle), "standalone Bash bundle command not generated");

    const auto pacman = fixture.tools / "pacman";
    write(pacman, "#!/bin/sh\n"
          "missing=0\nfor path do\ncase \"$path\" in\n-Qqo|--) continue;;\n"
          "*/share/icons/zed.png) echo fixture-package;;\n"
          "*) echo \"error: No package owns $path\" >&2; missing=$((missing+1));;\n"
          "esac\ndone\nexit \"$missing\"\n", true);
    mixed = ku::removalPlanForDesktop(desktop);
    require(mixed && hasTarget(*mixed, "desktop", desktop) && !hasTarget(*mixed, "app-dir", bundle),
            "package-owned descendant did not block direct removal");
    const auto systemPacman = fs::path("/usr/local/bin/pacman");
    fs::rename(systemPacman, systemPacman.parent_path() / "pacman-unowned");
    fs::copy_file(pacman, systemPacman);
    require(removePlan(fixture, *refreshedPlan) != 0 && fs::exists(icon),
            "guard accepted a package file added after planning");
    fs::rename(systemPacman.parent_path() / "pacman-unowned", systemPacman);
    write(pacman, "#!/bin/sh\nfor path do\ncase \"$path\" in\n*/bin/zed) echo fixture-package; exit 0;;\n"
          "esac\ndone\nexit 1\n", true);
    auto owned = ku::removalPlanForDesktop(desktop);
    require(owned && owned->manager == "pacman" && owned->packageName == "fixture-package",
            "package-owned wrapper target was not handed to pacman");
    fs::remove(pacman);

    require(removePlan(fixture, *refreshedPlan) == 0,
            "guarded bundle removal failed");
    require(!fs::exists(bundle) && fs::exists(secondBundle / "bin/zed") && fs::exists(external / "keep") &&
            fs::is_symlink(link) && fs::exists(desktop),
            "bundle removal did not stay within the application directory");

    const fs::path live = "/opt/live-app/bin/live-app";
    fs::create_directories(live.parent_path());
    fs::copy_file("/bin/sleep", live);
    int ready[2];
    require(::pipe2(ready, O_CLOEXEC) == 0, "could not create exec notification pipe");
    const pid_t child = ::fork();
    require(child >= 0, "could not launch process fixture");
    if (child == 0) {
        ::close(ready[0]);
        ::execl(live.c_str(), live.c_str(), "30", static_cast<char *>(nullptr));
        _exit(127);
    }
    ::close(ready[1]);
    char unused;
    const auto notified = ::read(ready[0], &unused, 1);
    ::close(ready[0]);
    auto livePlan = ku::removalPlanForDesktop(fixture.desktop("live-app.desktop", "missing-launcher"));
    ::kill(child, SIGTERM);
    ::waitpid(child, nullptr, 0);
    require(notified == 0 && livePlan && hasTarget(*livePlan, "app-dir", "/opt/live-app"),
            "running executable did not recover a broken launcher");
}


void homeInstallTests() {
    Fixture fixture;

    // 共享目录包含 bin/ 子目录，仍不足以证明该共享目录属于此应用。
    auto bundle = fixture.home / "Projects/Fooapp-1.2.3";
    auto executable = bundle / "bin/fooapp";
    write(executable, "#!/bin/sh\n", true);
    write(bundle / "lib/libfooapp.so", "lib");
    write(fixture.home / "Projects/other/keep.txt", "keep");
    auto config = fixture.home / ".config/fooapp/fooapp.conf";
    write(config, "cfg");
    auto icon = fixture.data / "icons/hicolor/64x64/apps/fooapp.png";
    write(icon, "icon");
    auto launchedLink = bundle / "fooapp-link";
    fs::create_symlink(executable, launchedLink);
    auto link = fixture.home / ".local/bin/fooapp";
    fs::create_symlink(launchedLink, link);
    auto desktop = fixture.desktop("foo.desktop", launchedLink.string(), "Icon=fooapp\n");
    auto related = fixture.desktop("foo-alt.desktop", "fooapp %F");
    auto unrelated = fixture.desktop("unrelated.desktop", "/nonexistent/other");
    auto plan = ku::removalPlanForDesktop(desktop);
    require(plan && plan->manager == "未知来源" && plan->packageName == executable &&
                plan->removalTargets.size() == 1 && hasTarget(*plan, "file", executable),
            "unknown source did not select exactly the program file");
    require(removePlan(fixture, *plan) == 0, "unknown source removal failed");
    require(!fs::exists(executable) && fs::is_symlink(launchedLink) && fs::is_symlink(link) &&
                fs::exists(desktop) && fs::exists(related), "program removal affected launchers or links");
    require(fs::exists(bundle / "lib/libfooapp.so") && fs::exists(fixture.home / "Projects/other/keep.txt") &&
                fs::exists(config) && fs::exists(icon) && fs::exists(unrelated),
            "unknown source removal deleted unrelated files");

    // 位于 ~/Applications 之外的 AppImage。
    auto image = fixture.home / "Downloads/Bar-2.0-x86_64.AppImage";
    write(image, "elf", true);
    auto barPlan = ku::removalPlanForDesktop(fixture.desktop("bar.desktop", image.string()));
    require(barPlan && barPlan->manager == "AppImage" && hasTarget(*barPlan, "appimage", image),
            "AppImage in Downloads not recognized");

    // 卸载 ~/.local/bin 中的独立脚本时，只删除该脚本文件。
    auto script = fixture.home / ".local/bin/baz-tool";
    write(script, "#!/bin/sh\n", true);
    auto bazPlan = ku::removalPlanForDesktop(fixture.desktop("baz.desktop", "baz-tool"));
    require(bazPlan && hasTarget(*bazPlan, "file", script), "loose script not selected");
    require(std::none_of(bazPlan->removalTargets.begin(), bazPlan->removalTargets.end(),
                         [](const auto &t) { return t.kind == "app-dir"; }),
            "~/.local/bin treated as app directory");

    // 通过解释器启动时，选中 JAR 文件并保留运行时。
    auto jarApp = fixture.home / "apps/Qux";
    write(jarApp / "qux.jar", "jar");
    write(fixture.tools / "java", "#!/bin/sh\n", true);
    write(fixture.tools / "rpm", "#!/bin/sh\ncase \"$*\" in\n*tools/java*) echo java-runtime; exit 0;;\nesac\nexit 1\n", true);
    auto quxPlan = ku::removalPlanForDesktop(fixture.desktop("qux.desktop", "java -jar " + (jarApp / "qux.jar").string()));
    require(quxPlan && quxPlan->manager == "未知来源" && hasTarget(*quxPlan, "file", jarApp / "qux.jar"),
            "java payload not recognized or runtime package selected");
    fs::remove(fixture.tools / "rpm");

    // 程序已被移除时，残留的启动器仍可删除。
    auto orphan = fixture.desktop("fooapp.desktop", "/nonexistent/fooapp", "Icon=fooapp\n");
    auto orphanPlan = ku::removalPlanForDesktop(orphan);
    require(orphanPlan && orphanPlan->manager == "启动器残留" && hasTarget(*orphanPlan, "desktop", orphan) &&
                orphanPlan->removalTargets.size() == 1,
            "orphan launcher not removable");
    require(removePlan(fixture, *orphanPlan) == 0 && !fs::exists(orphan), "orphan launcher removal failed");

    // 卸载浏览器网页应用时，只删除启动器和图标。
    write(fixture.tools / "chromium", "#!/bin/sh\n", true);
    auto web = fixture.desktop("fooapp.desktop", "chromium --profile-directory=Default --app-id=abc",
                               "Icon=fooapp\n");
    auto webPlan = ku::removalPlanForDesktop(web);
    require(webPlan && webPlan->manager == "网页应用" && hasTarget(*webPlan, "desktop", web) &&
                hasTarget(*webPlan, "icon", icon) && webPlan->removalTargets.size() == 2,
            "web app not handled");

    // Steam 和 Wine 启动器分别交由各自的卸载工具处理。
    auto steam = ku::removalPlanForDesktop(fixture.desktop("game.desktop", "steam steam://rungameid/42"));
    require(steam && steam->manager == "steam" && steam->command.back() == "steam://uninstall/42" &&
                !steam->note.empty(),
            "steam game not handled");
    auto wine = ku::removalPlanForDesktop(fixture.desktop(
        "winapp.desktop", "env WINEPREFIX=\"/home/u/.wine\" wine C:\\\\\\\\x.lnk"));
    require(wine && wine->manager == "wine" && wine->command.back() == "uninstaller" &&
                wine->command[1] == "WINEPREFIX=/home/u/.wine" && !wine->note.empty(),
            "wine launcher not handled");
    // 带安全检查的删除程序会拒绝危险目标。
    require(remove(fixture, {{"app-dir", fixture.home}}) != 0, "home accepted as app dir");
    require(remove(fixture, {{"app-dir", fixture.home / "Downloads"}}) != 0, "Downloads accepted as app dir");
    fs::create_directories(fixture.home / ".ssh");
    require(remove(fixture, {{"data-dir", fixture.home / ".ssh"}}) != 0, "~/.ssh accepted as data");
    require(remove(fixture, {{"data-dir", fixture.data / "applications"}}) != 0, "applications accepted as data");
    write(fixture.home / ".bashrc", "keep");
    require(remove(fixture, {{"file", fixture.home / ".bashrc"}}) != 0 && fs::exists(fixture.home / ".bashrc"),
            "shell configuration accepted as program file");
    auto configLauncher = fixture.desktop("script.desktop", "python3 " + config.string());
    auto configPlan = ku::removalPlanForDesktop(configLauncher);
    require(configPlan && configPlan->removalTargets.size() == 1 &&
                hasTarget(*configPlan, "desktop", configLauncher),
            "configuration selected as interpreter payload");
    fixture.setEnvironment("XDG_CONFIG_HOME", (fixture.home / "settings").string());
    auto customConfig = fixture.home / "settings/custom/app.py";
    write(customConfig, "keep");
    configLauncher = fixture.desktop("script.desktop", "python3 " + customConfig.string());
    configPlan = ku::removalPlanForDesktop(configLauncher);
    require(configPlan && configPlan->removalTargets.size() == 1 &&
                hasTarget(*configPlan, "desktop", configLauncher),
            "custom XDG configuration selected as interpreter payload");
}

void flatpakTests() {
    Fixture fixture;
    const auto binary = fixture.tools / "flatpak";
    const auto listing = fixture.root / "flatpak-list";
    const auto installation = fixture.root / "extra-flatpaks";
    const auto deployment = installation / "app/org.example.App/x86_64/beta/commit";
    fixture.setEnvironment("TEST_FLATPAK_LIST", listing.string());
    fixture.setEnvironment("TEST_FLATPAK_DEPLOYMENT", deployment.string());
    write(binary,
          "#!/bin/sh\n"
          "case \"$*\" in\n"
          "'list --app --columns=application,arch,branch,installation') exec /bin/cat \"$TEST_FLATPAK_LIST\";;\n"
          "'info --show-location --installation=extra app/org.example.App/x86_64/beta') "
          "printf '%s\\n' \"$TEST_FLATPAK_DEPLOYMENT\";;\n"
          "*) exit 1;;\n"
          "esac\n", true);
    write(listing,
          "org.example.App\tx86_64\tstable\tuser\n"
          "org.example.App\tx86_64\tbeta\tsystem\n"
          "org.example.App\taarch64\tbeta\tsystem\n"
          "org.example.App\tx86_64\tstable\tsystem\n"
          "org.example.App\tx86_64\tbeta\tsystem (extra)\n"
          "org.example.Unique\tx86_64\tstable\tuser\n"
          "com.valvesoftware.Steam\tx86_64\tstable\tuser\n"
          "org.chromium.Chromium\tx86_64\tstable\tuser\n");

    auto expectPlan = [&](const fs::path &desktop, const std::string &scope, const std::string &ref) {
        auto plan = ku::removalPlanForDesktop(desktop);
        require(plan && plan->manager == "flatpak" && plan->packageName == ref &&
                    plan->command == std::vector<std::string>{binary.string(), "uninstall", "--noninteractive",
                                                              scope, ref},
                "incorrect Flatpak command for " + desktop.string());
    };
    auto expectBlocked = [&](const fs::path &desktop) {
        auto plan = ku::removalPlanForDesktop(desktop);
        require(plan && plan->manager == "flatpak" && plan->command.empty() &&
                    plan->removalTargets.empty() && !plan->note.empty(),
                "unverified Flatpak launcher produced a removal command: " + desktop.string());
    };

    expectPlan(fixture.desktop("system.desktop",
                               "/usr/bin/flatpak --system run --branch beta --arch=x86_64 "
                               "--command org.example.Decoy --file-forwarding org.example.App @@u %U @@ "
                               "--user --branch=stable",
                               "X-Flatpak=org.example.App\n"),
               "--system", "app/org.example.App/x86_64/beta");
    expectPlan(fixture.desktop("named.desktop", "flatpak run --installation extra app/org.example.App/x86_64/beta"),
               "--installation=extra", "app/org.example.App/x86_64/beta");
    expectPlan(fixture.desktop("default.desktop",
                               "flatpak run --installation=default --system --arch=aarch64 org.example.App//beta"),
               "--system", "app/org.example.App/aarch64/beta");
    expectPlan(fixture.desktop("unique.desktop", "flatpak run org.example.Unique"),
               "--user", "app/org.example.Unique/x86_64/stable");
    auto metadataOnly = fixture.data / "applications/metadata.desktop";
    write(metadataOnly, "[Desktop Entry]\nType=Application\nName=Flatpak Test\nX-Flatpak=org.example.Unique\n");
    expectPlan(metadataOnly, "--user", "app/org.example.Unique/x86_64/stable");

    for (const auto &exec : {
             "flatpak run org.example.App",
             "flatpak run --system --branch=beta org.example.App",
             "flatpak run --user --branch=beta --arch=x86_64 org.example.App",
             "flatpak run --installation=missing app/org.example.App/x86_64/beta",
             "flatpak run --user --system org.example.App",
             "flatpak run --branch=beta org.example.App/x86_64/stable",
             "flatpak run --unsupported-option org.example.Unique",
             "flatpak run runtime/org.example.Unique/x86_64/stable",
             "env -u FLATPAK_USER_DIR flatpak run org.example.Unique"}) {
        expectBlocked(fixture.desktop("blocked.desktop", exec));
    }
    expectBlocked(fixture.desktop("mismatch.desktop", "flatpak run org.example.Unique", "X-Flatpak=org.example.App\n"));
    auto local = fixture.home / "app";
    write(local, "#!/bin/sh\n", true);
    expectBlocked(fixture.desktop("stale.desktop", local.string(), "X-Flatpak=org.example.App\n"));

    auto exportPath = installation / "exports/share/applications/org.example.App.Helper.desktop";
    auto deployedDesktop = deployment / "export/share/applications" / exportPath.filename();
    write(deployedDesktop, "[Desktop Entry]\nName=Flatpak Test\nExec=/usr/bin/flatpak run org.example.App\n");
    fs::create_directories(exportPath.parent_path());
    fs::create_symlink(deployedDesktop, exportPath);
    expectPlan(exportPath, "--installation=extra", "app/org.example.App/x86_64/beta");
    expectPlan(deployedDesktop, "--installation=extra", "app/org.example.App/x86_64/beta");
    write(deployedDesktop, "[Desktop Entry]\nName=Flatpak Test\nDBusActivatable=true\n");
    expectPlan(exportPath, "--installation=extra", "app/org.example.App/x86_64/beta");
    write(deployedDesktop, "[Desktop Entry]\nName=Flatpak Test\nExec=/usr/bin/flatpak --system run org.example.App\n");
    expectBlocked(exportPath);

    auto steam = ku::removalPlanForDesktop(fixture.desktop(
        "steam-game.desktop",
        "env STEAM_RUNTIME=1 flatpak run --installation=extra --branch=beta --file-forwarding "
        "app/com.valvesoftware.Steam/x86_64/beta @@u steam://rungameid/42 @@",
        "X-Flatpak=com.valvesoftware.Steam\n"));
    const std::vector<std::string> steamCommand = {
        "env", "STEAM_RUNTIME=1", "flatpak", "run", "--installation=extra", "--branch=beta", "--file-forwarding",
        "app/com.valvesoftware.Steam/x86_64/beta", "steam://uninstall/42"};
    require(steam && steam->manager == "steam" && steam->packageName == "42" && steam->command == steamCommand &&
                steam->removalTargets.empty() && !steam->note.empty(),
            "Flatpak Steam game was not forwarded to the selected client");
    auto appLaunch = ku::removalPlanForDesktop(fixture.desktop(
        "steam-app-launch.desktop", "flatpak run com.valvesoftware.Steam -applaunch 43"));
    require(appLaunch && appLaunch->manager == "steam" && !appLaunch->command.empty() &&
                appLaunch->command.back() == "steam://uninstall/43", "Steam -applaunch was not forwarded");
    auto ambiguousGame = ku::removalPlanForDesktop(fixture.desktop(
        "steam-ambiguous.desktop", "flatpak run com.valvesoftware.Steam steam://rungameid/42 steam://run/43"));
    require(ambiguousGame && ambiguousGame->command.empty(), "ambiguous Steam game targeted the client");

    auto icons = fixture.data / "icons/hicolor/64x64/apps";
    auto webIcon = icons / "web-fixture.png";
    auto browserIcon = icons / "org.chromium.Chromium.png";
    auto browserIconAlias = icons / "web-shared.png";
    auto browserData = fixture.home / ".var/app/org.chromium.Chromium/config/preferences";
    auto webData = fixture.home / ".config/web-fixture/preferences";
    write(webIcon, "web icon");
    write(browserIcon, "shared browser icon");
    fs::create_symlink(browserIcon, browserIconAlias);
    write(browserData, "browser data");
    write(webData, "web data");
    auto webDesktop = fixture.desktop(
        "web-fixture.desktop",
        "flatpak run --arch=x86_64 --command=chromium --file-forwarding org.chromium.Chromium "
        "--profile-directory=Default --app-id=fixture @@u %U @@",
        "X-Flatpak=org.chromium.Chromium\nIcon=web-fixture\n");
    auto web = ku::removalPlanForDesktop(webDesktop);
    require(web && web->manager == "网页应用" && web->removalTargets.size() == 2 &&
                hasTarget(*web, "desktop", webDesktop) && hasTarget(*web, "icon", webIcon),
            "Flatpak web app did not select only its launcher and icon");
    require(removePlan(fixture, *web) == 0 && !fs::exists(webDesktop) && !fs::exists(webIcon) &&
                fs::exists(browserIcon) && fs::exists(browserData) && fs::exists(webData),
            "Flatpak web app cleanup removed browser files or user data");
    auto sharedDesktop = fixture.desktop("web-shared.desktop", "flatpak run org.chromium.Chromium --app=https://example.org",
                                         "Icon=web-shared\n");
    auto shared = ku::removalPlanForDesktop(sharedDesktop);
    require(shared && shared->manager == "网页应用" && shared->removalTargets.size() == 1 &&
                hasTarget(*shared, "desktop", sharedDesktop) && fs::is_symlink(browserIconAlias),
            "Flatpak web app selected a shared browser icon");

    expectPlan(fixture.desktop("steam-client.desktop", "flatpak run com.valvesoftware.Steam @@u %U @@"),
               "--user", "app/com.valvesoftware.Steam/x86_64/stable");
    expectPlan(fixture.desktop("browser.desktop", "flatpak run org.chromium.Chromium"),
               "--user", "app/org.chromium.Chromium/x86_64/stable");
    expectPlan(fixture.desktop("unrelated-app.desktop",
                               "flatpak run --command=steam://rungameid/42 org.example.Unique --app=reader"),
               "--user", "app/org.example.Unique/x86_64/stable");
    expectBlocked(fixture.desktop("unknown-browser.desktop",
                                  "flatpak run org.example.Unique --app https://example.org"));

    write(listing, "org.example.Unique\tx86_64\tstable\tuser\nwarning: incomplete listing\n");
    expectBlocked(fixture.desktop("unverifiable.desktop", "flatpak run org.example.Unique"));
    fs::remove(binary);
    expectBlocked(fixture.desktop("missing.desktop", "flatpak run org.example.Unique"));
}

void launcherAttributionTests() {
    Fixture fixture;
    auto program = fixture.home / ".local/bin/sample";
    auto otherProgram = fixture.home / "other/sample";
    write(program, "#!/bin/sh\n", true);
    write(otherProgram, "#!/bin/sh\n", true);

    auto override = fixture.desktop("override.desktop", "env PATH=" + otherProgram.parent_path().string() + " sample");
    auto plan = ku::removalPlanForDesktop(override);
    require(plan && hasTarget(*plan, "file", otherProgram) && !hasTarget(*plan, "file", program),
            "launcher PATH was ignored");
    auto wrapper = fixture.desktop("wrapper.desktop", "firejail --profile sample " + otherProgram.string());
    plan = ku::removalPlanForDesktop(wrapper);
    require(plan && plan->removalTargets.size() == 1 && hasTarget(*plan, "desktop", wrapper),
            "ambiguous wrapper option was treated as a program");

    fs::create_directories(otherProgram.parent_path() / "nested");
    auto directoryLink = fixture.home / ".local/bin/linked-dir";
    fs::create_directory_symlink(otherProgram.parent_path() / "nested", directoryLink);
    auto relative = fixture.desktop("symlink-relative.desktop", (directoryLink / "../sample").string());
    plan = ku::removalPlanForDesktop(relative);
    require(plan && hasTarget(*plan, "file", otherProgram) && !hasTarget(*plan, "file", program),
            "parent component was resolved before following the directory link");

    auto script = fixture.home / "other/sample.py";
    write(script, "pass");
    auto python = fixture.desktop("python.desktop", "python3 -W ignore ./sample.py",
                                  "Path=" + script.parent_path().string() + "\n");
    plan = ku::removalPlanForDesktop(python);
    require(plan && hasTarget(*plan, "file", script), "interpreter option value was treated as the payload");

    auto system = fixture.root / "system";
    fixture.setEnvironment("XDG_DATA_DIRS", system.string());
    auto sameName = system / "applications/override.desktop";
    auto packaged = fixture.root / "system-bin/packaged";
    write(packaged, "#!/bin/sh\n", true);
    write(sameName, "[Desktop Entry]\nType=Application\nExec=" + packaged.string() + "\n");
    write(fixture.tools / "pkexec", "#!/bin/sh\nexit 1\n", true);
    write(fixture.tools / "rpm",
          "#!/bin/sh\ncase \"$4\" in\n*/system/applications/override.desktop|*/system-bin/packaged) "
          "echo unrelated-package; exit 0;;\nesac\nexit 1\n", true);
    override = fixture.desktop("override.desktop", "sample",
                               "TryExec=" + packaged.string() + "\nX-KDE-Uninstall-Generated=true\n"
                               "X-KDE-Uninstall-Source=" + sameName.string() + "\n");
    plan = ku::removalPlanForDesktop(override);
    require(plan && plan->manager == "未知来源" && hasTarget(*plan, "file", program) &&
                !hasTarget(*plan, "desktop", sameName), "an unrelated native package was selected");

    write(sameName, "[Desktop Entry]\nType=Application\nExec=" + program.string() + "\n");
    plan = ku::removalPlanForDesktop(override);
    require(plan && plan->manager == "rpm" && plan->packageName == "unrelated-package",
            "matching packaged launcher was not recognized");
}

} // 匿名命名空间结束

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--opt-sandbox") {
            optTests();
            optBundleTests();
        } else {
            appImageTests();
            homeInstallTests();
            launcherAttributionTests();
            flatpakTests();
        }
        std::cout << "removal tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
