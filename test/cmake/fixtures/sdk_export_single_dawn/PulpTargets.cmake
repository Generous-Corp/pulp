# Control for check_sdk_export_single_dawn.cmake: a Vellum-UI export in which
# one target still links Pulp's static Skia. The check must refuse it.
add_library(Pulp::gpu-device STATIC IMPORTED)
set_target_properties(Pulp::gpu-device PROPERTIES
  INTERFACE_LINK_LIBRARIES "Pulp::gpu-device-api;Vellum::SkiaDawnProvider"
)
add_library(Pulp::gpu-compute INTERFACE IMPORTED)
set_target_properties(Pulp::gpu-compute PROPERTIES
  INTERFACE_LINK_LIBRARIES "Pulp::gpu-device;skia::skia"
)
