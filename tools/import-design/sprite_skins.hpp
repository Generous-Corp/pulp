// Sprite / skin asset resolution for the import CLI.
//
// After a design is parsed to DesignIR and the JS codegen options are fixed,
// this pass resolves every node's `asset_ref` against the envelope's asset
// manifest and derives the data-driven skin attributes codegen consumes:
// sprite-knob body hoisting, true-PNG-dimension stamping, opaque-core
// recovery for bleed sprites, sampled fader/meter skins, asset-bleed
// detection, and bundled-font path resolution. Everything is derived from the
// exported pixels themselves — the pass hardcodes nothing.

#pragma once

#include <pulp/view/design_ir.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace pulp::import_design {

/// Resolve sprite/knob/fader/meter skins and asset paths in-place on `ir`.
///
/// `input_file` anchors relative `local_path` manifest entries (the envelope's
/// parent directory); empty input or an empty asset manifest reduces the pass
/// to the knob-hoist step alone. A manifest path is used only when it lies
/// inside one of `source_roots` once symlinks are resolved, and a relative one
/// must also stay inside the envelope's directory; any other path is left
/// unresolved with a warning. `use_silver_knobs` keeps the native vector
/// knob (the sprite hoist only runs when it is false); `skin_faders` /
/// `skin_meters` gate the PNG-sampled skin derivation per widget kind.
void resolve_sprite_skins(pulp::view::DesignIR& ir, const std::string& input_file,
                          const std::vector<std::filesystem::path>& source_roots,
                          bool use_silver_knobs, bool skin_faders, bool skin_meters);

/// Make the generated artifact self-contained: copy every filesystem asset
/// the IR references (manifest `local_path`, image/sprite `asset_path`, split
/// fader body/indicator paths, and bundled-font `resolved_path`) into
/// `<output dir>/assets/` and rewrite the references to output-relative
/// `assets/<file>` paths, in-place on `ir`.
///
/// The absolute paths stamped by resolve_sprite_skins point into the import's
/// decode scratch directory, which is deleted when the CLI exits — an export
/// that kept them would silently lose its images on any later render.
/// Renderers resolve the relative form against the script's own directory
/// (WidgetBridge::set_script_base_dir). Missing, colliding, or uncopyable
/// absolute assets fail localization so a validated export cannot retain an
/// ephemeral path.
///
/// A design names the files it wants copied, so a crafted one could name any
/// file on the host. An absolute source is copied only when, once symlinks
/// are resolved, it lies inside one of `source_roots` (the design's own
/// directory, the host's asset cache, a capture workspace). When the manifest
/// declares a SHA-256 (`<hex>` or `sha256:<hex>`), the source bytes must match
/// it. Anything else fails localization with an error naming the asset.
/// Where an export may copy asset bytes from: the design's own directory
/// (`options.base_directory`) and the host's asset cache, never a path the
/// design names elsewhere.
std::vector<std::filesystem::path>
import_asset_source_roots(const pulp::view::DesignIrAssetOptions& options);

bool localize_ir_assets(pulp::view::DesignIR& ir, const std::string& output_file,
                        const std::vector<std::filesystem::path>& source_roots,
                        std::string* error = nullptr);

/// The checks of `localize_ir_assets` (containment, missing/unreadable files,
/// declared hashes) with nothing copied and `ir` untouched, so `--dry-run`
/// vets an untrusted design exactly as the real run would.
bool verify_ir_asset_containment(const pulp::view::DesignIR& ir, const std::string& output_file,
                                 const std::vector<std::filesystem::path>& source_roots,
                                 std::string* error = nullptr);

}  // namespace pulp::import_design
