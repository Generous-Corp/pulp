#include "sdk_distribution_guard.hpp"

#include "configure_defaults.hpp"
#include "ship_tracing_guard.hpp"

#include <pulp/runtime/xml.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <string_view>

namespace pulp::cli {

namespace {

std::uint32_t mach_word(std::string_view bytes, std::size_t offset, bool big_endian = false) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
        value = (value << 8) | static_cast<unsigned char>(bytes[offset + (big_endian ? i : 3 - i)]);
    return value;
}

bool read_at(std::ifstream& file, std::uint64_t offset, char* data, std::size_t size) {
    return static_cast<bool>(file.seekg(static_cast<std::streamoff>(offset))
                                 .read(data, static_cast<std::streamsize>(size)));
}

// Production Vellum forwards Dawn through a provider-specific re-export.
// The D15 runtime embeds Dawn. Load commands survive bundle relocation and signing.
bool has_provider_reexport(std::ifstream& file, std::uint64_t offset, std::uint64_t size) {
    constexpr std::uint32_t kMach64 = 0xfeedfacf;
    constexpr std::uint32_t kDylib = 6;
    constexpr std::uint32_t kReexportDylib = 0x8000001f;
    constexpr std::string_view prefix = "@rpath/libvellum-skia-dawn-provider-";
    constexpr std::string_view suffix = ".dylib";

    std::array<char, 32> header{};
    if (size < header.size() || !read_at(file, offset, header.data(), header.size()))
        return false;
    const std::string_view fields(header.data(), header.size());
    if (mach_word(fields, 0) != kMach64 || mach_word(fields, 12) != kDylib)
        return false;
    const auto command_count = mach_word(fields, 16);
    const auto command_bytes = mach_word(fields, 20);
    if (command_bytes > size - header.size() || command_bytes > 1024 * 1024)
        return false;

    std::string commands(command_bytes, '\0');
    if (!read_at(file, offset + header.size(), commands.data(), commands.size()))
        return false;
    std::string_view remaining(commands);
    bool has_reexport = false;
    for (std::uint32_t i = 0; i < command_count; ++i) {
        if (remaining.size() < 8)
            return false;
        const auto length = mach_word(remaining, 4);
        if (length < 8 || length > remaining.size() || length % 8 != 0)
            return false;
        if (mach_word(remaining, 0) == kReexportDylib) {
            if (length < 24)
                return false;
            const auto name_offset = mach_word(remaining, 8);
            if (name_offset < 24 || name_offset >= length)
                return false;
            auto name = remaining.substr(name_offset, length - name_offset);
            const auto end = name.find('\0');
            if (end == std::string_view::npos)
                return false;
            name = name.substr(0, end);
            if (name.starts_with(prefix) && name.ends_with(suffix) &&
                name.size() == prefix.size() + 12 + suffix.size() &&
                name.substr(prefix.size(), 12).find_first_not_of("0123456789abcdef") ==
                    std::string_view::npos)
                has_reexport = true;
        }
        remaining.remove_prefix(length);
    }
    return remaining.empty() && has_reexport;
}

bool is_vellum_bundle_provider(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto end = file.tellg();
    std::array<char, 8> header{};
    if (end < static_cast<std::streamoff>(header.size()) ||
        !read_at(file, 0, header.data(), header.size()))
        return false;
    const auto size = static_cast<std::uint64_t>(end);
    const std::string_view fields(header.data(), header.size());
    constexpr std::uint32_t kFat32 = 0xcafebabe;
    constexpr std::uint32_t kFat64 = 0xcafebabf;
    const auto magic = mach_word(fields, 0, true);
    if (magic != kFat32 && magic != kFat64)
        return has_provider_reexport(file, 0, size);

    const auto count = mach_word(fields, 4, true);
    const std::uint64_t stride = magic == kFat64 ? 32 : 20;
    if (count == 0 || count > 32 || header.size() + count * stride > size)
        return false;
    auto slice_field = [&](std::string_view entry, std::size_t pos) -> std::uint64_t {
        const auto word = mach_word(entry, pos, true);
        if (magic == kFat32)
            return word;
        return (static_cast<std::uint64_t>(word) << 32) | mach_word(entry, pos + 4, true);
    };
    for (std::uint32_t i = 0; i < count; ++i) {
        std::array<char, 32> entry{};
        if (!read_at(file, header.size() + i * stride, entry.data(), stride))
            return false;
        const std::string_view arch(entry.data(), stride);
        const auto offset = slice_field(arch, 8);
        const auto length = slice_field(arch, magic == kFat64 ? 16 : 12);
        if (offset < header.size() + count * stride || offset > size || length > size - offset ||
            !has_provider_reexport(file, offset, length))
            return false;
    }
    return true;
}

bool is_unverified_vellum_runtime(const std::filesystem::path& path,
                                  std::filesystem::file_status status) {
    auto name = path.filename().string();
    std::transform(name.begin(), name.end(), name.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    });
    if (name != "libvellum-gpu.dylib")
        return false;
    const auto parent = path.lexically_normal().parent_path();
    return !std::filesystem::is_regular_file(status) || parent.filename() != "Frameworks" ||
           parent.parent_path().filename() != "Contents" || !is_vellum_bundle_provider(path);
}

bool read_distribution_cache(const std::filesystem::path& build_dir, std::string& text,
                             std::string& error) {
    namespace fs = std::filesystem;
    const auto path = build_dir / "CMakeCache.txt";
    std::error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
        return true;
    if (!ec && fs::is_symlink(status))
        status = fs::status(path, ec);
    if (!ec && fs::is_regular_file(status)) {
        std::ifstream cache(path);
        std::array<char, 4096> block{};
        while (cache.read(block.data(), block.size()) || cache.gcount() > 0)
            text.append(block.data(), static_cast<std::size_t>(cache.gcount()));
        if (cache.eof() && !cache.bad() && !text.empty())
            return true;
    }
    error = "cannot read build cache for distribution: " + path.string();
    return false;
}

std::optional<std::uintmax_t> unsigned_decimal(std::string_view digits) {
    if (digits.empty())
        return std::nullopt;
    std::uintmax_t value = 0;
    const auto end = digits.data() + digits.size();
    const auto [ptr, ec] = std::from_chars(digits.data(), end, value);
    if (ec != std::errc{} || ptr != end)
        return std::nullopt;
    return value;
}

} // namespace

std::filesystem::path vellum_d15_artifact_offender(const std::filesystem::path& artifact,
                                                   bool follow_directory_symlinks) {
    namespace fs = std::filesystem;
    if (artifact.empty())
        return {};
    std::error_code ec;
    const auto status = fs::symlink_status(artifact, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
        return {};
    if (ec)
        return artifact;
    const auto target = fs::is_symlink(status) ? fs::status(artifact, ec) : status;
    if (ec)
        return artifact;
    if (!fs::is_directory(target))
        return is_unverified_vellum_runtime(artifact, status) ? artifact : fs::path{};

    const auto options = follow_directory_symlinks ? fs::directory_options::follow_directory_symlink
                                                   : fs::directory_options::none;
    fs::recursive_directory_iterator it(artifact, options, ec), end;
    while (!ec && it != end) {
        if (it.depth() > 64)
            return artifact;
        const auto entry_status = it->symlink_status(ec);
        if (ec)
            return artifact;
        if (is_unverified_vellum_runtime(it->path(), entry_status))
            return it->path();
        it.increment(ec);
    }
    return ec ? artifact : fs::path{};
}

bool sdk_allows_distribution(const std::filesystem::path& build_dir, std::string& error) {
    std::string text;
    if (!read_distribution_cache(build_dir, text, error))
        return false;
    std::istringstream cache(text);

    bool development_sdk = false;
    bool has_vellum_d15 = false;
    std::string line;
    while (std::getline(cache, line)) {
        development_sdk = development_sdk ||
                          line == "PULP_SDK_DISTRIBUTION_ELIGIBLE:INTERNAL=FALSE" ||
                          line == "PULP_SDK_DISTRIBUTION_ELIGIBLE:BOOL=FALSE" ||
                          line == "PULP_SDK_DEVELOPMENT:INTERNAL=TRUE" ||
                          line == "PULP_SDK_DEVELOPMENT:BOOL=TRUE";
        has_vellum_d15 = has_vellum_d15 || line == "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=TRUE" ||
                         line == "PULP_GPU_AUDIO_HAS_VELLUM_D15:BOOL=TRUE";
    }
    if (has_vellum_d15) {
        error = "the configured build contains the development-only Vellum D15 GPU-audio "
                "provider. Packaging, notarizing, sharing, and releasing it are disabled "
                "until the production archive provenance contract is implemented";
        return false;
    }
    if (development_sdk) {
        error = "the configured Pulp SDK is development-only "
                "(distribution_eligible=false). Reconfigure against a released SDK before "
                "packaging, notarizing, sharing, or releasing artifacts";
        return false;
    }
    return true;
}

// The install name of the shared runtime is @rpath/libpulp-dev-shared-ui.<version>.dylib
// (tools/cmake/PulpDevSharedUi.cmake), so these bytes are in the runtime itself
// and in the load commands of every module linked against it.
static constexpr std::string_view kDevSharedRuntimePrefix = "libpulp-dev-shared-ui.";

static bool is_dev_shared_offender(const std::filesystem::path& file) {
    if (file.filename().string().rfind(kDevSharedRuntimePrefix, 0) == 0)
        return true;
    return file_contains_bytes(file, kDevSharedRuntimePrefix);
}

// The first regular file under `artifact` that `offends`, the artifact itself
// when it cannot be inspected, and an empty path when it is clean or absent.
template <class Offends>
static std::filesystem::path first_offending_file(const std::filesystem::path& artifact,
                                                  bool follow_directory_symlinks, Offends offends) {
    std::error_code ec;
    if (artifact.empty())
        return {};
    const bool artifact_exists = std::filesystem::exists(artifact, ec);
    if (ec)
        return artifact;
    if (!artifact_exists)
        return {};
    if (!std::filesystem::is_directory(artifact, ec)) {
        if (ec)
            return artifact;
        return offends(artifact) ? artifact : std::filesystem::path{};
    }

    const auto options = follow_directory_symlinks
                             ? std::filesystem::directory_options::follow_directory_symlink
                             : std::filesystem::directory_options::none;
    std::filesystem::recursive_directory_iterator it(artifact, options, ec), end;
    if (ec)
        return artifact;
    while (!ec && it != end) {
        if (it.depth() > 64)
            return artifact;
        if (it->is_regular_file(ec) && !ec && offends(it->path()))
            return it->path();
        if (ec)
            return artifact;
        it.increment(ec);
    }
    if (ec)
        return artifact;
    return {};
}

std::filesystem::path dev_shared_artifact_offender(const std::filesystem::path& artifact,
                                                   bool follow_directory_symlinks) {
    return first_offending_file(artifact, follow_directory_symlinks, is_dev_shared_offender);
}

std::filesystem::path editor_automation_artifact_offender(const std::filesystem::path& artifact,
                                                          bool follow_directory_symlinks) {
    return first_offending_file(artifact, follow_directory_symlinks,
                                [](const std::filesystem::path& file) {
                                    return file_contains_bytes(file, kEditorAutomationIdPrefix);
                                });
}

bool is_local_signing_identity(std::string_view identity) {
    // The certificate common names are "Apple Development: <name> (<team>)"
    // and "Mac Developer: ...". Matching through the colon keeps an identity
    // that merely starts with those words from counting as local.
    return identity == "-" || identity.rfind("Apple Development:", 0) == 0 ||
           identity.rfind("Mac Developer:", 0) == 0;
}

std::optional<std::uintmax_t> zipinfo_uncompressed_bytes(std::string_view zipinfo_totals) {
    const std::string_view marker = " bytes uncompressed";
    const auto at = zipinfo_totals.find(marker);
    if (at == std::string_view::npos)
        return std::nullopt;
    const auto comma = zipinfo_totals.find(", ");
    if (comma == std::string_view::npos || comma + 2 > at)
        return std::nullopt;
    const auto files = zipinfo_totals.substr(0, comma);
    const auto space = files.find(' ');
    if (space == std::string_view::npos || !unsigned_decimal(files.substr(0, space)) ||
        (files.substr(space) != " file" && files.substr(space) != " files"))
        return std::nullopt;
    const auto start = comma + 2;
    return unsigned_decimal(zipinfo_totals.substr(start, at - start));
}

std::optional<std::uintmax_t> pkg_payload_install_bytes(std::string_view package_info) {
    pulp::runtime::XmlDocument xml;
    if (!xml.parse(package_info) || xml.xpath_strings("/*").size() != 1)
        return std::nullopt;

    constexpr auto payloads = "/payload | /pkg-info/payload";
    const auto payload_count = xml.xpath_strings(payloads).size();
    if (payload_count == 0 && xml.root_name() == "pkg-info" &&
        xml.xpath_strings("//payload | //@installKBytes").empty())
        return 0;
    if (payload_count != 1 || xml.xpath_strings("//payload").size() != 1)
        return std::nullopt;
    const auto values =
        xml.xpath_strings("(/payload | /pkg-info/payload)/@*[name() = 'installKBytes']");
    if (values.size() != 1)
        return std::nullopt;
    const auto kbytes = unsigned_decimal(values.front());
    if (!kbytes || *kbytes > std::numeric_limits<std::uintmax_t>::max() / 1024)
        return std::nullopt;
    return *kbytes * 1024;
}

std::optional<std::uintmax_t> pkg_expanded_install_bytes(const std::filesystem::path& shallow,
                                                         std::uintmax_t archive_bytes) {
    namespace fs = std::filesystem;
    auto total = archive_bytes;
    bool found = false;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(shallow, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().filename() != "PackageInfo")
            continue;
        if (!fs::is_regular_file(it->symlink_status(ec)) || ec)
            return std::nullopt;
        std::ifstream in(it->path(), std::ios::binary | std::ios::ate);
        const auto length = in.tellg();
        if (length <= 0)
            return std::nullopt;
        std::string text(static_cast<std::size_t>(length), '\0');
        if (!in.seekg(0).read(text.data(), static_cast<std::streamsize>(text.size())))
            return std::nullopt;
        const auto bytes = pkg_payload_install_bytes(text);
        if (!bytes || *bytes > std::numeric_limits<std::uintmax_t>::max() - total)
            return std::nullopt;
        total += *bytes;
        found = true;
    }
    return !ec && found ? std::optional(total) : std::nullopt;
}

std::string container_space_refusal(std::uintmax_t needed, std::uintmax_t available) {
    // Room for the scan's own bookkeeping and for whatever else is writing
    // to the temp volume meanwhile.
    constexpr std::uintmax_t kMargin = 256ull * 1024 * 1024;
    if (needed <= available && available - needed >= kMargin)
        return {};
    return "it expands to " + std::to_string(needed) + " bytes and the temp volume has " +
           std::to_string(available) + " bytes free (256 MiB is kept in reserve)";
}

bool dev_shared_build_allows_distribution(const std::filesystem::path& build_dir,
                                          std::string& error) {
    std::string text;
    if (!read_distribution_cache(build_dir, text, error))
        return false;
    const auto value = cmake_cache_value(text, kDevSharedUiOption);
    if (!value || !cmake_value_on(*value))
        return true;
    error = "the configured build links plug-ins against the development-only shared Pulp "
            "runtime (PULP_DEV_SHARED_UI=ON), which loads only from this build tree. Only a "
            "static build can be signed for distribution, packaged, notarized, shared, or "
            "released";
    return false;
}

} // namespace pulp::cli
