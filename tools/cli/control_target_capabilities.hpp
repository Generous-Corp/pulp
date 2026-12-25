#pragma once

#include <choc/containers/choc_Value.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace pulp::cli::control {

/// Whether a record of the broker's `instances` reply lists `capability` (its
/// contract id). A record without the list answers true: nothing is known, and
/// the broker decides.
///
/// Checked before a grant is requested. Otherwise the broker grants the part of
/// a profile the target has, and then refuses the operation as a permission
/// failure, which hides that the target cannot do it at all.
inline bool target_declares(const choc::value::ValueView& instance, std::string_view capability) {
    if (!instance.isObject() || !instance.hasObjectMember("capabilities") ||
        !instance["capabilities"].isArray())
        return true;
    const auto declared = instance["capabilities"];
    for (std::uint32_t index = 0; index < declared.size(); ++index)
        if (declared[index].isString() && declared[index].getString() == capability)
            return true;
    return false;
}

inline std::string undeclared_explanation(std::string_view operation) {
    return "the selected instance does not declare " + std::string(operation);
}

} // namespace pulp::cli::control
