# Windows and Linux CLAP editor probe

Use the same Pulp revision, release configuration and PulpGain CLAP product in two build
directories. Enable `PULP_BUILD_EXAMPLES` and `PULP_BUILD_EDITOR_AB_NONMAC`. Set
`PULP_UI_FROM_VELLUM_IN_TREE=OFF` for A and `ON` for B. B needs a Vellum SDK for
the exact platform and the Vellum audio and graph integration options. Use the
same native architecture and render configuration for both. Build `PulpGain_CLAP`
in each directory and `pulp-editor-ab-nonmac-probe` once. The probe links the
CLAP headers and OS APIs.

The driver that runs this probe is tools/editor-open/nonmac/editor_ab_nonmac.py (pulp#13520).
