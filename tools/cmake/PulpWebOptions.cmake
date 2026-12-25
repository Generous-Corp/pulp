option(PULP_WEB_UI "Build the browser editor and web targets that use core/render (opt in)" OFF)
option(PULP_WEB_UI_FROM_VELLUM
    "Build browser editors on the web view package of a Vellum SDK (VellumWebView_ROOT) instead of Pulp's own" OFF)
if(PULP_WEB_UI_FROM_VELLUM AND NOT PULP_WEB_UI)
    message(FATAL_ERROR "PULP_WEB_UI_FROM_VELLUM builds nothing without PULP_WEB_UI. Turn PULP_WEB_UI on.")
endif()
