// audio_aliasing_artifacts.cpp: JSON evidence for alias and sideband Doctor runs.

#include <pulp/audio/analysis/audio_aliasing_artifacts.hpp>

#include <choc/text/choc_JSON.h>

#include <cstdint>

namespace pulp::test::audio {

namespace {

constexpr std::int64_t kSchemaVersion = 1;

void set_availability(choc::value::Value& map, std::string_view key,
                      bool available, std::string_view reason) {
    auto value = choc::value::createObject("Availability");
    value.setMember("available", available);
    value.setMember("reason", available ? std::string{} : std::string(reason));
    map.setMember(std::string(key), value);
}

void add_root(choc::value::Value& root, std::string_view analyzer,
              std::string_view scenario, int exit_code, bool available,
              std::string_view reason, choc::value::Value availability) {
    root.setMember("schema_version", kSchemaVersion);
    root.setMember("analyzer", std::string(analyzer));
    root.setMember("scenario", std::string(scenario));
    root.setMember("exit_code", static_cast<std::int64_t>(exit_code));
    root.setMember("available", available);
    root.setMember("reason", std::string(reason));
    root.setMember("availability", availability);
}

} // namespace

std::string alias_report_to_json(const AliasReport& report,
                                 std::string_view scenario, int exit_code,
                                 bool available, std::string_view reason) {
    auto root = choc::value::createObject("AudioDoctorAlias");
    auto availability = choc::value::createObject("AvailabilityMap");
    // An unresolved in-band collision is an inconclusive measurement. Keep
    // the calibration and component evidence below, but never let a caller's
    // default `exit_code = 0` turn that report into a clean pass.
    const bool unresolved = report.has_unresolved_in_band_alias;
    const int effective_exit_code = unresolved ? 2 : exit_code;
    const bool effective_available = unresolved ? false : available;
    const std::string effective_reason =
        unresolved && reason.empty()
            ? "an in-band alias landing was unresolved"
            : std::string(reason);
    // `available` describes the root verdict. A code-2 unresolved run still
    // carries trustworthy calibration and component evidence, so field
    // availability is derived from the report rather than from the root bit.
    const bool has_evidence = report.analysis_length > 0;
    // A projection below the residual itself is not a resolved measurement.
    // Keep `noise_db` and `detection_floor_db` as the bounds, while omitting
    // that numerical residue from the worst-peak scalars.
    const bool has_in_band_peak =
        has_evidence && report.worst_alias_index > 0 &&
        report.worst_alias_hz > 0.0 && report.worst_alias_db > report.noise_db;
    const bool has_full_band_peak =
        has_evidence && report.full_band_worst_alias_hz > 0.0 &&
        report.full_band_worst_alias_db > report.noise_db;
    const auto no_peak_reason = [](std::string_view band) {
        return std::string("no resolved ") + std::string(band) + " alias peak";
    };
    for (const auto* key : {"fundamental_hz", "sample_rate", "nyquist_hz",
                            "max_alias_frequency_hz", "analysis_offset",
                            "analysis_length", "bin_hz",
                            "fundamental_amplitude", "noise_db",
                            "detection_floor_db"})
        set_availability(availability, key, has_evidence,
                         has_evidence ? std::string_view{} : reason);
    set_availability(availability, "num_harmonics", has_evidence,
                     has_evidence ? std::string_view{} : reason);
    for (const auto* key : {"worst_alias_db", "worst_alias_hz", "worst_alias_index"})
        set_availability(availability, key, has_in_band_peak,
                         has_in_band_peak ? std::string_view{}
                                          : no_peak_reason("in-band"));
    for (const auto* key : {"full_band_worst_alias_db", "full_band_worst_alias_hz"})
        set_availability(availability, key, has_full_band_peak,
                         has_full_band_peak ? std::string_view{}
                                            : no_peak_reason("full-band"));
    add_root(root, report.analyzer, scenario, effective_exit_code,
             effective_available, effective_reason,
             availability);
    if (!has_evidence)
        return choc::json::toString(root, true);

    root.setMember("fundamental_hz", report.fundamental_hz);
    root.setMember("sample_rate", report.sample_rate);
    root.setMember("nyquist_hz", report.nyquist_hz);
    root.setMember("max_alias_frequency_hz", report.max_alias_frequency_hz);
    root.setMember("num_harmonics", static_cast<std::int64_t>(report.num_harmonics));
    root.setMember("analysis_offset", static_cast<std::int64_t>(report.analysis_offset));
    root.setMember("analysis_length", static_cast<std::int64_t>(report.analysis_length));
    root.setMember("bin_hz", report.bin_hz);
    root.setMember("fundamental_amplitude", report.fundamental_amplitude);
    root.setMember("noise_db", report.noise_db);
    root.setMember("detection_floor_db", report.detection_floor_db);
    if (has_in_band_peak) {
        root.setMember("worst_alias_db", report.worst_alias_db);
        root.setMember("worst_alias_hz", report.worst_alias_hz);
        root.setMember("worst_alias_index", static_cast<std::int64_t>(report.worst_alias_index));
    }
    if (has_full_band_peak) {
        root.setMember("full_band_worst_alias_db", report.full_band_worst_alias_db);
        root.setMember("full_band_worst_alias_hz", report.full_band_worst_alias_hz);
    }
    root.setMember("num_harmonics", static_cast<std::int64_t>(report.num_harmonics));
    root.setMember("has_unresolved_in_band_alias", report.has_unresolved_in_band_alias);

    auto components = choc::value::createEmptyArray();
    for (const auto& component : report.components) {
        auto item = choc::value::createObject("AliasComponent");
        auto child_availability = choc::value::createObject("AvailabilityMap");
        set_availability(child_availability, "index", true, {});
        set_availability(child_availability, "source_hz", true, {});
        set_availability(child_availability, "hz", true, {});
        set_availability(child_availability, "amplitude", component.resolved,
                         component.resolved ? std::string_view{} : "component landing unresolved");
        set_availability(child_availability, "db_below_fundamental", component.resolved,
                         component.resolved ? std::string_view{} : "component landing unresolved");
        item.setMember("availability", child_availability);
        item.setMember("index", static_cast<std::int64_t>(component.index));
        item.setMember("class", component.component_class == ComponentClass::alias
                                     ? "alias"
                                     : "harmonic");
        item.setMember("source_hz", component.source_hz);
        item.setMember("hz", component.hz);
        item.setMember("in_band", component.in_band);
        item.setMember("resolved", component.resolved);
        if (component.resolved) {
            item.setMember("amplitude", component.amplitude);
            item.setMember("db_below_fundamental", component.db_below_fundamental);
        }
        components.addArrayElement(item);
    }
    root.setMember("components", components);
    return choc::json::toString(root, true);
}

std::string sideband_report_to_json(const ModulationSidebandReport& report,
                                    std::string_view scenario, int exit_code,
                                    bool available, std::string_view reason) {
    auto root = choc::value::createObject("AudioDoctorSidebands");
    auto availability = choc::value::createObject("AvailabilityMap");
    for (const auto* key : {"carrier_hz", "modulation_hz", "carrier_power",
                            "sideband_db", "residual_db", "fft_length", "bin_hz"})
        set_availability(availability, key, available, reason);
    add_root(root, "modulation_sidebands", scenario, exit_code, available,
             reason, availability);
    if (available) {
        root.setMember("carrier_hz", report.carrier_hz);
        root.setMember("modulation_hz", report.modulation_hz);
        root.setMember("carrier_power", report.carrier_power);
        root.setMember("sideband_db", report.sideband_db);
        root.setMember("residual_db", report.residual_db);
        root.setMember("fft_length", static_cast<std::int64_t>(report.fft_length));
        root.setMember("bin_hz", report.bin_hz);
    }
    return choc::json::toString(root, true);
}

} // namespace pulp::test::audio
