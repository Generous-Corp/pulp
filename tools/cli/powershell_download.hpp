#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::cli {

inline std::string base64_encode(std::string_view input) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve((input.size() + 2) / 3 * 4);
    for (size_t i = 0; i < input.size(); i += 3) {
        const auto a = static_cast<unsigned char>(input[i]);
        const auto b = i + 1 < input.size() ? static_cast<unsigned char>(input[i + 1]) : 0;
        const auto c = i + 2 < input.size() ? static_cast<unsigned char>(input[i + 2]) : 0;
        output += alphabet[a >> 2];
        output += alphabet[((a & 0x03) << 4) | (b >> 4)];
        output += i + 1 < input.size() ? alphabet[((b & 0x0f) << 2) | (c >> 6)] : '=';
        output += i + 2 < input.size() ? alphabet[c & 0x3f] : '=';
    }
    return output;
}

inline std::string base64_utf16le(std::string_view input) {
    std::string utf16le;
    utf16le.reserve(input.size() * 2);
    for (const unsigned char c : input) {
        utf16le.push_back(static_cast<char>(c));
        utf16le.push_back('\0');
    }
    return base64_encode(utf16le);
}

// Encode the inputs so PowerShell reads them as data. Convert the native
// destination to UTF-8 to match the script's decoder. Suppress the progress
// bar, which slows large downloads in Windows PowerShell 5.
inline std::string powershell_download(const std::string& url, const std::filesystem::path& dest) {
    const auto url_data = base64_encode(url);
    const auto dest_utf8 = dest.u8string();
    const auto dest_data =
        base64_encode({reinterpret_cast<const char*>(dest_utf8.data()), dest_utf8.size()});
    const std::string script =
        "$ProgressPreference='SilentlyContinue';"
        "$u=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('" +
        url_data + "'));" + "$d=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('" +
        dest_data + "'));" + "Invoke-WebRequest -UseBasicParsing -Uri $u -OutFile $d";
    return base64_utf16le(script);
}

inline std::vector<std::string> powershell_download_arguments(const std::string& url,
                                                              const std::filesystem::path& dest) {
    return {"-NoProfile", "-EncodedCommand", powershell_download(url, dest)};
}

inline std::string powershell_download_shell_command(const std::string& url,
                                                     const std::filesystem::path& dest) {
    const auto args = powershell_download_arguments(url, dest);
    return "powershell " + args[0] + " " + args[1] + " " + args[2];
}

} // namespace pulp::cli
