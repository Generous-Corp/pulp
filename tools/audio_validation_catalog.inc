R"JSON({
  "operations": [
    {"id": "summarize", "mcp": "", "input": "one WAV", "arguments": "summarize FILE --json"},
    {"id": "gate", "mcp": "", "input": "one WAV", "arguments": "gate FILE --json"},
    {"id": "doctor.thd", "mcp": "", "input": "steady sine", "arguments": "doctor FILE --thd --fundamental HZ"},
    {"id": "doctor.response", "mcp": "", "input": "WAV and frequency checkpoints", "arguments": "doctor FILE --response HZ[,HZ...]"},
    {"id": "doctor.phase", "mcp": "phase", "input": "matched dry and wet WAVs", "arguments": "doctor WET --reference DRY --phase HZ[,HZ...] --json"},
    {"id": "doctor.latency", "mcp": "latency", "input": "matched broadband WAVs and reported delay", "arguments": "doctor WET --latency --reference DRY --reported-samples N --json"},
    {"id": "doctor.aliasing", "mcp": "aliasing", "input": "WAV and positive fundamental", "arguments": "doctor FILE --aliasing --fundamental HZ --json"},
    {"id": "doctor.sidebands", "mcp": "sidebands", "input": "WAV at 40 kHz or higher, carrier and modulation", "arguments": "doctor FILE --sidebands --carrier HZ --modulation HZ --json"},
    {"id": "doctor.loudness", "mcp": "loudness", "input": "WAV, at least 0.4 s for integrated LUFS and 3 s for LRA", "arguments": "doctor FILE --loudness --json"},
    {"id": "compare", "mcp": "compare", "input": "matched reference and candidate WAVs", "arguments": "compare REF CANDIDATE --json"},
    {"id": "assert", "mcp": "", "input": "assertions.json or its directory", "arguments": "assert PATH"}
  ],
  "missing": "pulp-cpp was not found or is not executable",
  "remedy": "Build pulp-cli in the checkout or install matching pulp-cpp beside pulp and pulp-mcp. If PULP_BUILD_DIR is set, check or rebuild the MCP build selected by PULP_BUILD_DIR.",
  "release_note": "The engine's release is checked when a measurement starts.",
  "delegate": {
    "id": "audio-quality-lab",
    "mcp_tool": "pulp_audio_compare",
    "requires_project_for_mcp": true,
    "installed": "pulp audio compare --help",
    "missing": "From a source checkout run pulp tool install audio-quality-lab",
    "reason": "Optional delegate not found"
  }
})JSON"
