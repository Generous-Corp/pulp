// SPDX-License-Identifier: MIT
#include "claude_html_dependencies.hpp"

#include <regex>

namespace pulp::import_design {

std::vector<std::string> claude_html_dependency_roots(
    std::string_view content) {
    // Claude project exports can load a bound design system by constructing
    // URLs at runtime (`base + "/" + tokenPath`). Those files are not visible
    // to the ordinary src/href/import graph, but the base declaration is.
    static const std::regex kDesignSystemBase{
        R"((?:const|let|var)\s+\w*base\w*\s*=\s*["']([^"']*_ds/[^"']+)["'])",
        std::regex::icase};
    std::vector<std::string> result;
    const std::string text(content);
    for (std::sregex_iterator it(
             text.begin(), text.end(), kDesignSystemBase), end;
         it != end; ++it) {
        result.push_back((*it)[1].str());
    }

    // Claude project exports can reference sibling components symbolically
    // through <dc-import name="...">. The browser runtime resolves those
    // names from the project bundle, so ordinary src/href scanning cannot see
    // the dependency. Stage the bounded project root when that contract is
    // present. The stager enforces containment and file/byte limits.
    static const std::regex kComponentImport{R"(<dc-import\b[^>]*\bname\s*=\s*["'][^"']+["'])",
                                             std::regex::icase};
    if (std::regex_search(text, kComponentImport))
        result.emplace_back("__pulp_claude_component_bundle__");
    return result;
}

}  // namespace pulp::import_design
