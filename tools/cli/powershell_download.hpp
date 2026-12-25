#pragma once

#include <string>

namespace pulp::cli {

// The PowerShell command that downloads `url` to the file `dest`, for
// `powershell -Command`. The progress bar of Windows PowerShell 5 makes a large
// download many times slower: 88 seconds instead of 0.2 for the CLI archive.
inline std::string powershell_download(const std::string& url, const std::string& dest) {
    // A single-quoted PowerShell string takes everything literally but the quote.
    const auto literal = [](const std::string& text) {
        std::string out = "'";
        for (const char c : text)
            out += c == '\'' ? std::string("''") : std::string(1, c);
        return out + "'";
    };
    return "$ProgressPreference = 'SilentlyContinue'; Invoke-WebRequest -UseBasicParsing -Uri " +
           literal(url) + " -OutFile " + literal(dest);
}

} // namespace pulp::cli
