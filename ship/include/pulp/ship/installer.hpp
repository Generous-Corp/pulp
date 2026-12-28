#pragma once

#include <string>
#include <vector>

namespace pulp::ship {

// Cross-platform installer creation
// macOS: uses pkgbuild/productbuild (see codesign.hpp create_pkg/create_combined_pkg)
// Windows: generates NSIS script and invokes makensis
// Linux: creates .deb or .tar.gz (see package_linux.cpp)

struct InstallerConfig {
    std::string product_name;        // e.g., "PulpGain"
    std::string publisher;           // e.g., "Generous Corp"
    std::string version;             // e.g., "1.0.0"
    std::string output_path;         // Path for the output installer file

    // Plugin bundles to install
    struct PluginBundle {
        std::string source_path;     // Path to the built plugin
        std::string install_dir;     // Target install directory
        std::string format;          // "vst3", "clap", "au", "standalone"
    };
    std::vector<PluginBundle> plugins;

    // Optional
    std::string icon_path;           // Path to .ico (Windows) or .icns (macOS)
    std::string license_path;        // Path to license text file
    std::string url;                 // Publisher URL
    bool per_user_install = false;   // Install to user directory (no admin required)
};

// Create a Windows NSIS installer (.exe)
// Requires NSIS (makensis) to be installed and on PATH
// Returns true on success
bool create_nsis_installer(const InstallerConfig& config);

// Generate the NSIS script content without invoking makensis
// Useful for inspection or manual builds
std::string generate_nsis_script(const InstallerConfig& config);

// Debian architecture string matching the architecture this code was
// compiled for. The plugins packaged on a native build share the ship
// library's target arch, so this is the correct `Architecture:` field for
// the generated `.deb`. Header-only so it is available (and testable) on
// every platform without depending on the Linux-only package TU.
inline std::string debian_architecture() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "amd64";
#elif defined(__arm__)
    return "armhf";
#elif defined(__i386__)
    return "i386";
#else
    return "amd64";  // best-effort default for unrecognised hosts
#endif
}

// The Debian package name for a product: lower case, with every run of
// characters Debian policy does not allow in a name turned into one '-', so
// "Space Echo (Mk II)" gives "space-echo-mk-ii". Empty when nothing usable is
// left: a name needs two characters and starts with a letter or a digit.
inline std::string debian_package_name(const std::string& product) {
    const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    std::string name;
    for (char c : product) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (alnum(c) || (!name.empty() && (c == '+' || c == '.')))
            name += c;
        else if (!name.empty() && name.back() != '-')
            name += '-';
    }
    while (!name.empty() && !alnum(name.back()) && name.back() != '+')
        name.pop_back();
    return name.size() < 2 ? std::string{} : name;
}

// Create Linux package artifacts from a build output directory.
// create_deb() requires dpkg-deb to be available on PATH. The package is named
// debian_package_name(plugin_name) and depends on the packages that own the
// libraries its binaries link, as dpkg-shlibdeps (package dpkg-dev) reports.
bool create_deb(const std::string& plugin_name,
                const std::string& version,
                const std::string& build_dir,
                const std::string& output_path,
                const std::string& manufacturer);

bool create_tar_gz(const std::string& plugin_name,
                   const std::string& build_dir,
                   const std::string& output_path);

// Explicit-bundle overloads: package exactly `bundles` and nothing else.
// Each entry is a plugin bundle path inside `build_dir` whose parent directory
// is VST3, CLAP or LV2. Callers that scan release bytes pass the same list to
// the scan and to these functions, so the scanned set cannot drift from the
// packaged set. An empty list, or an entry outside those directories, fails.
// `message` gets the reason for a failure or, for a package that was written,
// a warning about it (its dependencies could not be read). Empty otherwise.
bool create_deb(const std::string& plugin_name, const std::string& version,
                const std::string& build_dir, const std::string& output_path,
                const std::string& manufacturer, const std::vector<std::string>& bundles,
                std::string* message = nullptr);

bool create_tar_gz(const std::string& plugin_name, const std::string& build_dir,
                   const std::string& output_path, const std::vector<std::string>& bundles);

// Wrap a standalone executable into a single-file AppImage. `exe_path` is the
// built standalone binary; `icon_path` is an optional .png (a placeholder is
// used when empty). Requires `appimagetool` on PATH — returns false honestly
// when it (or the executable) is absent. Linux-only; defined in
// ship/platform/linux/package_linux.cpp.
bool create_appimage(const std::string& app_name,
                     const std::string& version,
                     const std::string& exe_path,
                     const std::string& output_path,
                     const std::string& icon_path = "");

} // namespace pulp::ship
