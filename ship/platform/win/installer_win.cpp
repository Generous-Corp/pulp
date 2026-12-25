#include <pulp/ship/installer.hpp>
#include <pulp/platform/child_process.hpp>

#include <fstream>
#include <sstream>
#include <filesystem>
#include <utility>
#include <vector>

namespace pulp::ship {

namespace {

// The plug-ins with a trailing separator dropped from each path, and without
// any that has no file name. An empty name in a delete command would name the
// whole shared plug-in folder.
std::vector<InstallerConfig::PluginBundle> named_plugins(const InstallerConfig& config) {
    std::vector<InstallerConfig::PluginBundle> plugins;
    for (auto plugin : config.plugins) {
        const std::filesystem::path path(plugin.source_path);
        if (!path.has_filename())
            plugin.source_path = path.parent_path().string();
        const auto name = std::filesystem::path(plugin.source_path).filename();
        if (!name.empty() && name != "." && name != "..")
            plugins.push_back(std::move(plugin));
    }
    return plugins;
}

} // namespace

std::string generate_nsis_script(const InstallerConfig& config) {
    const auto plugins = named_plugins(config);
    std::ostringstream nsi;

    // Pulp builds 64-bit plug-ins only. NSIS makes 32-bit installers, in which
    // the plain $PROGRAMFILES and $COMMONFILES are the "Program Files (x86)"
    // folders, where 64-bit hosts do not look; the 64 variants are the native ones.
    std::string install_root = config.per_user_install ? "$LOCALAPPDATA" : "$PROGRAMFILES64";
    std::string vst3_dir =
        config.per_user_install ? "$LOCALAPPDATA\\Programs\\Common\\VST3" : "$COMMONFILES64\\VST3";
    std::string clap_dir =
        config.per_user_install ? "$LOCALAPPDATA\\Programs\\Common\\CLAP" : "$COMMONFILES64\\CLAP";

    const std::string uninstall_key =
        "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + config.product_name;

    nsi << "!include \"MUI2.nsh\"\n\n";

    // Metadata
    nsi << "Name \"" << config.product_name << "\"\n";
    nsi << "OutFile \"" << config.output_path << "\"\n";
    nsi << "InstallDir \"" << install_root << "\\" << config.publisher
        << "\\" << config.product_name << "\"\n";
    std::string reg_hive = config.per_user_install ? "HKCU" : "HKLM";
    nsi << "InstallDirRegKey " << reg_hive << " \"Software\\" << config.publisher
        << "\\" << config.product_name << "\" \"\"\n";

    if (config.per_user_install) {
        nsi << "RequestExecutionLevel user\n";
    } else {
        nsi << "RequestExecutionLevel admin\n";
    }

    nsi << "\n";

    // Version info
    nsi << "!define PRODUCT_NAME \"" << config.product_name << "\"\n";
    nsi << "!define PRODUCT_VERSION \"" << config.version << "\"\n";
    nsi << "!define PRODUCT_PUBLISHER \"" << config.publisher << "\"\n";
    if (!config.url.empty()) {
        nsi << "!define PRODUCT_WEB_SITE \"" << config.url << "\"\n";
    }
    nsi << "\n";

    // Icon
    if (!config.icon_path.empty()) {
        nsi << "!define MUI_ICON \"" << config.icon_path << "\"\n";
        nsi << "!define MUI_UNICON \"" << config.icon_path << "\"\n\n";
    }

    // Pages
    if (!config.license_path.empty()) {
        nsi << "!insertmacro MUI_PAGE_LICENSE \"" << config.license_path << "\"\n";
    }
    nsi << "!insertmacro MUI_PAGE_DIRECTORY\n";
    nsi << "!insertmacro MUI_PAGE_COMPONENTS\n";
    nsi << "!insertmacro MUI_PAGE_INSTFILES\n";
    nsi << "!insertmacro MUI_PAGE_FINISH\n\n";

    // Uninstaller pages
    nsi << "!insertmacro MUI_UNPAGE_CONFIRM\n";
    nsi << "!insertmacro MUI_UNPAGE_INSTFILES\n\n";

    // Language
    nsi << "!insertmacro MUI_LANGUAGE \"English\"\n\n";

    if (!config.per_user_install) {
        // HKLM\Software has a separate 32-bit view, which a 32-bit installer
        // gets by default.
        nsi << "Function .onInit\n  SetRegView 64\nFunctionEnd\n\n";
        nsi << "Function un.onInit\n  SetRegView 64\nFunctionEnd\n\n";

        // Earlier versions of this generator installed to the 32-bit folders and
        // registered in the 32-bit view, and wrote no uninstaller for a package
        // without a standalone app. Remove such an install first, or the old
        // copy and its Add/Remove Programs entry stay behind. Those
        // versions always registered <folder>\\uninstall.exe, so any other
        // command is another installer's and is left alone. The publisher check
        // is weaker: `pulp ship package` writes "Pulp" for every vendor.
        nsi << "Section \"-Remove32BitInstall\"\n"
            << "  SetRegView 32\n"
            << "  ReadRegStr $R0 HKLM \"" << uninstall_key << "\" \"UninstallString\"\n"
            << "  ReadRegStr $R1 HKLM \"" << uninstall_key << "\" \"Publisher\"\n"
            << "  StrCmp $R0 \"\" old_done\n"
            << "  StrCmp $R1 \"" << config.publisher << "\" old_remove\n"
            << "  StrCmp $R1 \"Pulp\" old_remove old_done\n"
            << "old_remove:\n"
            << "  StrCpy $R2 $R0 \"\" -14\n"
            << "  StrCmp $R2 \"\\uninstall.exe\" 0 old_done\n"
            << "  IfFileExists \"$R0\" 0 old_files\n"
            << "  StrCpy $R2 $R0 -14\n"
            // `_?=` runs the uninstaller in place, so ExecWait waits for it. It
            // cannot delete itself then.
            << "  ExecWait '\"$R0\" /S _?=$R2'\n"
            << "  Delete \"$R0\"\n"
            << "  RMDir \"$R2\"\n"
            << "old_files:\n";
        for (const auto& plugin : plugins) {
            if (plugin.format != "vst3" && plugin.format != "clap")
                continue;
            const auto old = std::string("$COMMONFILES32\\") +
                             (plugin.format == "vst3" ? "VST3" : "CLAP") + "\\" +
                             std::filesystem::path(plugin.source_path).filename().string();
            // A bundle is a directory and a plain plug-in a file; the other
            // command does nothing.
            nsi << "  RMDir /r \"" << old << "\"\n"
                << "  Delete \"" << old << "\"\n";
        }
        nsi << "  DeleteRegKey HKLM \"" << uninstall_key << "\"\n"
            << "old_done:\n"
            << "  SetRegView 64\n"
            << "SectionEnd\n\n";
    }

    // Start-menu shortcuts live under $SMPROGRAMS\<publisher>. Created for
    // standalone apps so users get a launchable entry; plugins (VST3/CLAP) are
    // loaded by a DAW and get none. Tracked so the uninstaller can remove the
    // folder when at least one standalone shortcut was written.
    const std::string smprograms_dir = "$SMPROGRAMS\\" + config.publisher;
    bool has_start_menu = false;

    // Sections for each plugin format
    for (const auto& plugin : plugins) {
        std::string section_name;
        std::string out_dir;
        const bool is_standalone = (plugin.format == "standalone");

        if (plugin.format == "vst3") {
            section_name = config.product_name + " (VST3)";
            out_dir = vst3_dir;
        } else if (plugin.format == "clap") {
            section_name = config.product_name + " (CLAP)";
            out_dir = clap_dir;
        } else if (is_standalone) {
            section_name = config.product_name + " (Standalone)";
            out_dir = "$INSTDIR";
        } else {
            section_name = config.product_name + " (" + plugin.format + ")";
            out_dir = "$INSTDIR";
        }

        nsi << "Section \"" << section_name << "\"\n";
        nsi << "  SetOutPath \"" << out_dir << "\"\n";

        // Check if source is a directory (bundle) or single file
        namespace fs = std::filesystem;
        if (fs::is_directory(plugin.source_path)) {
            nsi << "  File /r \"" << plugin.source_path << "\"\n";
        } else {
            nsi << "  File \"" << plugin.source_path << "\"\n";
        }

        // Standalone apps get a Start-menu shortcut to the installed executable.
        if (is_standalone) {
            auto exe = fs::path(plugin.source_path).filename().string();
            nsi << "  CreateDirectory \"" << smprograms_dir << "\"\n";
            nsi << "  CreateShortcut \"" << smprograms_dir << "\\" << config.product_name
                << ".lnk\" \"$INSTDIR\\" << exe << "\"\n";
            has_start_menu = true;
        }

        nsi << "SectionEnd\n\n";
    }

    // Uninstaller section
    nsi << "Section \"Uninstall\"\n";
    for (const auto& plugin : plugins) {
        std::string out_dir;
        if (plugin.format == "vst3") {
            out_dir = vst3_dir;
        } else if (plugin.format == "clap") {
            out_dir = clap_dir;
        } else {
            out_dir = "$INSTDIR";
        }

        namespace fs = std::filesystem;
        const auto filename = fs::path(plugin.source_path).filename().string();
        if (fs::is_directory(plugin.source_path)) {
            nsi << "  RMDir /r \"" << out_dir << "\\" << filename << "\"\n";
        } else {
            nsi << "  Delete \"" << out_dir << "\\" << filename << "\"\n";
        }
    }
    if (has_start_menu) {
        nsi << "  Delete \"" << smprograms_dir << "\\" << config.product_name << ".lnk\"\n";
        nsi << "  RMDir \"" << smprograms_dir << "\"\n";  // only removes if now empty
    }
    nsi << "  Delete \"$INSTDIR\\uninstall.exe\"\n";
    nsi << "  RMDir \"$INSTDIR\"\n";
    nsi << "  DeleteRegKey " << reg_hive << " \"Software\\" << config.publisher
        << "\\" << config.product_name << "\"\n";
    nsi << "  DeleteRegKey " << reg_hive << " \"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        << config.product_name << "\"\n";
    nsi << "SectionEnd\n\n";

    // Write uninstaller during install
    nsi << "Section \"-Post\"\n";
    // Creates $INSTDIR, which no section of a plug-in-only installer does.
    nsi << "  SetOutPath \"$INSTDIR\"\n";
    nsi << "  WriteUninstaller \"$INSTDIR\\uninstall.exe\"\n";
    nsi << "  WriteRegStr " << reg_hive << " \"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        << config.product_name << "\" \"DisplayName\" \"" << config.product_name << "\"\n";
    nsi << "  WriteRegStr " << reg_hive << " \"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        << config.product_name << "\" \"UninstallString\" \"$INSTDIR\\uninstall.exe\"\n";
    nsi << "  WriteRegStr " << reg_hive << " \"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        << config.product_name << "\" \"DisplayVersion\" \"" << config.version << "\"\n";
    nsi << "  WriteRegStr " << reg_hive << " \"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        << config.product_name << "\" \"Publisher\" \"" << config.publisher << "\"\n";
    nsi << "SectionEnd\n";

    return nsi.str();
}

bool create_nsis_installer(const InstallerConfig& config) {
    // Generate the NSIS script
    auto script = generate_nsis_script(config);

    // Write to a temporary .nsi file
    namespace fs = std::filesystem;
    auto nsi_path = fs::path(config.output_path).parent_path() / (config.product_name + ".nsi");
    {
        std::ofstream out(nsi_path);
        if (!out) return false;
        out << script;
    }

    // Invoke makensis
    auto proc_result = pulp::platform::exec("makensis", {"/V2", nsi_path.string()}, 120000);
    int result = proc_result.exit_code;

    // Clean up the .nsi file
    fs::remove(nsi_path);

    return result == 0;
}

} // namespace pulp::ship
