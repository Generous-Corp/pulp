# Offline command descriptions

These descriptions give an agent an intent, a CLI example, the corresponding
reference and help source, and the exact MCP and unified-control relationship.
An MCP file tool does not confer a live-instance grant. The coverage check in
`tools/scripts/check_cli_mcp_parity.py` verifies that each listed command has a
description, a reference example, CLI help, and the stated MCP listing.
The `controls-offline-reachability` test exercises MCP dispatch through `tools/call`.

| Intent | Description | Callable surface |
|---|---|---|
| Render a plug-in without an audio device | [Audio render](audio/render.yaml) | CLI and `pulp_audio_render` |
| Measure a captured WAV | [Audio loudness validation](audio/validate-loudness.yaml) | CLI and `pulp_audio_validate` with `operation=loudness` |
| Find graph nodes | [Graph catalog](graph/catalog.yaml) | CLI and `pulp_graph` with `operation=catalog` |
| Render a saved graph | [Graph render](graph/render.yaml) | CLI file output; `pulp_graph` returns a read-only result |
| Render one drum hit | [Drum hit](music/drum-hit.yaml) | CLI only |
| Check a music rule file | [Music rules check](music/rules-check.yaml) | CLI only |

The `control` field in each description records whether a grantable unified
control performs that same operation. A reason is required when it does not.

For audio checks, start with `pulp audio validate list --json` or MCP
`pulp_audio_validate` with only `{"operation":"list"}`. The listing is passive:
exit 0 can still report an unavailable engine, and `release_checked` remains
false until measurement. The [measurement guide](https://www.generouscorp.com/pulp/measurement-harnesses.html)
explains the check recipes.
