#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import json
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPT = Path(__file__).with_name("sdk_provenance.py")
spec = importlib.util.spec_from_file_location("sdk_provenance", SCRIPT)
assert spec and spec.loader
provenance = importlib.util.module_from_spec(spec)
sys.modules["sdk_provenance"] = provenance
spec.loader.exec_module(provenance)

VERSION = "9.8.7"


class SdkProvenanceTests(unittest.TestCase):
    def test_sha_lengths_reject_short_sha256_prefixes(self):
        self.assertTrue(provenance.SHA_RE.fullmatch("a" * 40))
        self.assertTrue(provenance.SHA_RE.fullmatch("a" * 64))
        for length in range(41, 64):
            with self.subTest(length=length):
                self.assertIsNone(provenance.SHA_RE.fullmatch("a" * length))

    def test_build_info_rejects_a_40_char_prefix_of_a_sha256_source(self):
        source_sha = self.sha256_source_sha
        self.write_build_info(git_sha=source_sha[:40])
        with self.assertRaisesRegex(provenance.ProvenanceError, "source SHA"):
            provenance.verify_build_info_text(
                (self.prefix / provenance.BUILD_INFO_PATH).read_text(encoding="utf-8"),
                expected_version=VERSION,
                expected_source_sha=source_sha,
            )

    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.prefix = self.root / "prefix"
        self.build = self.root / "build"
        self.source = self.root / "source"
        self.prefix.mkdir()
        self.build.mkdir()
        self.source.mkdir()
        (self.prefix / "version.txt").write_text(f"{VERSION}\n", encoding="utf-8")
        (self.prefix / "sdk_build_type.txt").write_text("Release\n", encoding="utf-8")
        (self.build / "CMakeCache.txt").write_text(
            "PULP_TRACING:BOOL=OFF\n"
            "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
            "PULP_ENABLE_INSPECTOR:BOOL=ON\n"
            "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
            "PULP_PROFILE:STRING=release\n"
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE\n"
            "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE:INTERNAL=FALSE\n",
            encoding="utf-8",
        )
        subprocess.run(["git", "init", "-q", self.source], check=True)
        subprocess.run(
            ["git", "-C", self.source, "-c", "user.name=Test", "-c", "user.email=test@example.com",
             "commit", "--allow-empty", "-qm", "fixture"],
            check=True,
        )
        self.sha = subprocess.check_output(
            ["git", "-C", self.source, "rev-parse", "HEAD"], text=True, encoding="utf-8"
        ).strip()
        self.sha256_source_sha = self.sha + "b" * 24
        self.write_build_info()
        (self.prefix / "include/pulp/view").mkdir(parents=True)
        (self.prefix / "include/pulp/view/widget_bridge.hpp").write_bytes(
            b"widget bridge fixture\n"
        )
        (self.prefix / "lib").mkdir()
        (self.prefix / "lib/libpulp-view-script.a").write_bytes(
            b"view script fixture\n"
        )
        subprocess.run(
            ["git", "-C", self.source, "-c", "tag.gpgSign=false", "tag", f"v{VERSION}"],
            check=True,
        )

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def marker(self, **overrides: object) -> dict[str, object]:
        arguments = {
            "prefix": self.prefix,
            "build_dir": self.build,
            "source_dir": self.source,
            "release_tag": f"v{VERSION}",
            "source_sha": self.sha,
            "platform": "darwin-arm64",
        }
        arguments.update(overrides)
        return provenance.build_release_marker(**arguments)

    def write_build_info(
        self,
        *,
        build_type: str = "Release",
        dirty: bool = False,
        version: str = VERSION,
        source_sha: str | None = None,
        git_sha: str | None = None,
    ) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            "#pragma once\n\n"
            "#include <string_view>\n\n"
            "namespace pulp::runtime {\n"
            f'inline constexpr std::string_view kBuildType = "{build_type}";\n'
            'inline constexpr std::string_view kBuildIso8601 = "2026-08-10T00:00:00Z";\n'
            f'inline constexpr std::string_view kGitSha = "{git_sha or (source_sha or self.sha)[:7]}";\n'
            f"inline constexpr bool kGitDirty = {'true' if dirty else 'false'};\n"
            f'inline constexpr std::string_view kSdkVersion = "{version}";\n'
            f'inline constexpr std::string_view kStampLabel = "{version} fixture";\n'
            "}\n",
            encoding="utf-8",
        )

    def test_stamp_and_verify_positive_release_marker(self) -> None:
        marker = self.marker()
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            ),
            marker,
        )
        self.assertEqual(
            marker["features"],
            {"audio_probes": False, "bridge_exec": False, "inspector": True, "tracing": False},
        )
        self.assertEqual(marker["integrity"]["schema"], provenance.INTEGRITY_SCHEMA)
        self.assertEqual(
            stat.S_IMODE((self.prefix / "sdk-provenance.json").stat().st_mode),
            0o644,
        )

    def test_windows_arm64ec_marker_round_trip(self):
        (self.prefix / "lib/pulp-view-script.lib").write_bytes(b"EC archive fixture")
        marker = self.marker(platform="windows-arm64ec")
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(provenance.verify_release_marker(
            self.prefix, expected_platform="windows-arm64ec", expected_source_sha=self.sha), marker)
        for other in ("windows-arm64", "windows-x64"):
            with self.subTest(consumer=other):
                with self.assertRaises(provenance.ProvenanceError):
                    provenance.verify_release_marker(
                        self.prefix, expected_platform=other, expected_source_sha=self.sha)

    def test_stamp_rejects_unknown_platform_before_creating_marker(self):
        for platform in ("darwin-arm64ec", "linux-arm64ec", "windows-arm64x",
                         "windows-arm64ec-extra", "windows-arm64ec\n"):
            with self.subTest(platform=platform):
                with self.assertRaisesRegex(provenance.ProvenanceError, "unsupported SDK platform"):
                    self.marker(platform=platform)

    def install_gpu_audio_capabilities(self, *, shared=True, exact=True, convolver=True):
        facts = {"shared_provider": shared, "shared_convolver": convolver,
                 "exact_provider_proof": exact}
        cache = self.build / "CMakeCache.txt"
        with cache.open("a", encoding="utf-8") as stream:
            stream.write("PULP_GPU_AUDIO_CAPABILITY_SCHEMA:INTERNAL=1\n")
            for key, (name, _) in provenance.GPU_AUDIO_CAPABILITIES.items():
                stream.write(f"{name}:BOOL={'ON' if facts[key] else 'OFF'}\n")
        config = self.prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        config.parent.mkdir(parents=True)
        config.write_text('set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA "1")\n' + "\n".join(
            f'set({exported} "{"ON" if facts[key] else "OFF"}")'
            for key, (_, exported) in provenance.GPU_AUDIO_CAPABILITIES.items()
        ), encoding="utf-8")
        (self.prefix / "lib/libpulp-gpu-audio.a").write_bytes(b"gpu audio fixture")
        return facts

    def test_gpu_audio_capabilities_bind_installed_config_and_archive(self):
        facts = self.install_gpu_audio_capabilities()
        marker = self.marker()
        self.assertEqual(marker["gpu_audio"]["capabilities"], facts)
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(provenance.verify_release_marker(
            self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha), marker)
        for path in marker["gpu_audio"]["files"]:
            with self.subTest(path=path):
                member = self.prefix / path
                original = member.read_bytes()
                member.write_bytes(original + b"\nchanged")
                with self.assertRaisesRegex(provenance.ProvenanceError, "capability integrity"):
                    provenance.verify_release_marker(
                        self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha)
                member.write_bytes(original)

    def test_modern_gpu_audio_disabled_sdk_remains_eligible(self):
        facts = self.install_gpu_audio_capabilities(shared=False, exact=False, convolver=False)
        for platform in ("darwin-arm64", "linux-x64", "windows-x64"):
            with self.subTest(platform=platform):
                if platform.startswith("windows"):
                    for member in ("pulp-view-script", "pulp-gpu-audio"):
                        (self.prefix / f"lib/{member}.lib").write_bytes(b"Windows fixture")
                marker = self.marker(platform=platform)
                self.assertEqual(marker["gpu_audio"]["capabilities"], facts)
                provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
                self.assertTrue(provenance.verify_release_marker(
                    self.prefix, expected_platform=platform, expected_source_sha=self.sha)["distribution_eligible"])

    def test_intel_shared_provider_without_arm_authentication_is_valid(self):
        facts = self.install_gpu_audio_capabilities(exact=False, convolver=False)
        marker = self.marker(platform="darwin-x64")
        self.assertEqual(marker["gpu_audio"]["capabilities"], facts)
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(provenance.verify_release_marker(
            self.prefix, expected_platform="darwin-x64", expected_source_sha=self.sha), marker)

    def test_gpu_audio_modern_receipt_cannot_be_deleted(self):
        self.install_gpu_audio_capabilities()
        marker = self.marker()
        del marker["gpu_audio"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "missing GPU-audio capability receipt"):
            provenance.verify_release_marker(
                self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha)

    def test_gpu_audio_boolean_strings_and_partial_tuple_are_rejected(self):
        self.install_gpu_audio_capabilities()
        for value in ("false", 1, None):
            marker = self.marker()
            marker["gpu_audio"]["capabilities"]["shared_provider"] = value
            provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
            with self.subTest(value=value), self.assertRaisesRegex(provenance.ProvenanceError, "capability facts"):
                provenance.verify_release_marker(
                    self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha)
        marker = self.marker()
        del marker["gpu_audio"]["capabilities"]["shared_provider"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "capability facts"):
            provenance.verify_release_marker(
                self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha)

    def test_gpu_audio_unsupported_or_partial_installed_schema_rejected(self):
        self.install_gpu_audio_capabilities()
        config = self.prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        original = config.read_text(encoding="utf-8")
        for replacement in ('set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA "2")',
                            'set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA)'):
            with self.subTest(replacement=replacement):
                config.write_text(original.replace('set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA "1")', replacement), encoding="utf-8")
                with self.assertRaisesRegex(provenance.ProvenanceError, "unsupported installed"):
                    self.marker()
        config.write_text(original, encoding="utf-8")

    def test_installed_template_exports_producer_facts_over_consumer_cache(self):
        template = (SCRIPT.parents[1] / "cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        section = template.split('set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO', 1)[1].split(
            '\n# pulp_make_bundle_relocatable()', 1)[0]
        section = 'set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO' + section
        for key, (producer, _) in provenance.GPU_AUDIO_CAPABILITIES.items():
            section = section.replace('@' + producer + '@', 'ON')
        section = section.replace('@PULP_GPU_AUDIO_CAPABILITY_SCHEMA@', '1')
        script = self.root / 'exports.cmake'
        exports = [value[1] for value in provenance.GPU_AUDIO_CAPABILITIES.values()]
        script.write_text('\n'.join(f'set({name} OFF CACHE BOOL "consumer spoof")' for name in exports)
                          + '\n' + section + '\n'
                          + '\n'.join(f'if(NOT {name})\nmessage(FATAL_ERROR "wrong producer fact")\nendif()' for name in exports), encoding="utf-8")
        result = subprocess.run(['cmake', '-P', str(script)], text=True, capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_gpu_audio_missing_modern_cache_schema_rejected(self):
        self.install_gpu_audio_capabilities()
        cache = self.build / "CMakeCache.txt"
        cache.write_text(cache.read_text(encoding="utf-8").replace("PULP_GPU_AUDIO_CAPABILITY_SCHEMA:INTERNAL=1\n", ""), encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "missing GPU-audio producer"):
            self.marker()

    def test_gpu_audio_rejects_unauthenticated_convolver(self):
        self.install_gpu_audio_capabilities(exact=False)
        with self.assertRaisesRegex(provenance.ProvenanceError, "authenticated shared provider"):
            self.marker()

    def test_gpu_audio_rejects_exact_proof_on_intel(self):
        self.install_gpu_audio_capabilities()
        with self.assertRaisesRegex(provenance.ProvenanceError, "darwin-arm64"):
            self.marker(platform="darwin-x64")

    def test_gpu_audio_rejects_installed_config_disagreement(self):
        self.install_gpu_audio_capabilities()
        path = self.prefix / "lib/cmake/Pulp/PulpConfig.cmake"
        path.write_text(path.read_text(encoding="utf-8").replace('ENABLED "ON"', 'ENABLED "OFF"'), encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "capability mismatch"):
            self.marker()

    def test_gpu_audio_missing_modern_fact_is_not_false(self):
        self.install_gpu_audio_capabilities()
        path = self.build / "CMakeCache.txt"
        path.write_text(path.read_text(encoding="utf-8").replace("PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=ON\n", ""), encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "missing"):
            self.marker()

    def test_old_gpu_audio_flags_without_schema_remain_unknown(self):
        with (self.build / "CMakeCache.txt").open("a", encoding="utf-8") as stream:
            stream.write("PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF:BOOL=OFF\n")
        self.assertNotIn("gpu_audio", self.marker())

    def test_traced_build_cannot_mint_release_provenance(self) -> None:
        # Control: the fixture mints a marker cleanly with tracing off, so the
        # rejection below is caused by the flag and not by a broken fixture.
        self.assertEqual(self.marker()["features"]["tracing"], False)

        (self.build / "CMakeCache.txt").write_text(
            "PULP_TRACING:BOOL=ON\n"
            "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
            "PULP_ENABLE_INSPECTOR:BOOL=ON\n",
            encoding="utf-8",
        )
        with self.assertRaises(provenance.ProvenanceError) as caught:
            self.marker()
        self.assertIn("tracing=OFF", str(caught.exception))

    def test_build_with_shell_exec_bridge_cannot_mint_release_provenance(self) -> None:
        # Control: the fixture cache says OFF and mints cleanly.
        self.assertEqual(self.marker()["features"]["bridge_exec"], False)

        path = self.build / "CMakeCache.txt"
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n", "PULP_DEV_BRIDGE_EXEC:BOOL=ON\n"
            ),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "bridge_exec=OFF"):
            self.marker()

        # A source tree that predates the option compiled the bridge in
        # unconditionally; a missing key must not read as "absent".
        path.write_text(
            path.read_text(encoding="utf-8").replace("PULP_DEV_BRIDGE_EXEC:BOOL=ON\n", ""),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "PULP_DEV_BRIDGE_EXEC is missing"):
            self.marker()

    def test_verify_rejects_a_marker_claiming_the_shell_exec_bridge(self) -> None:
        marker = self.marker()
        marker["features"]["bridge_exec"] = True
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "feature contract is unsafe"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )

    def test_build_without_the_release_profile_cannot_mint_release_provenance(self) -> None:
        # Control: the fixture cache says release and mints cleanly, recording it.
        self.assertEqual(self.marker()["build_profile"], "release")

        path = self.build / "CMakeCache.txt"
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "PULP_PROFILE:STRING=release\n", "PULP_PROFILE:STRING=dev\n"
            ),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "PULP_PROFILE=release"):
            self.marker()

        # A cache from the command line before set(CACHE) typed it still reads.
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "PULP_PROFILE:STRING=dev\n", "PULP_PROFILE:UNINITIALIZED=release\n"
            ),
            encoding="utf-8",
        )
        self.assertEqual(self.marker()["build_profile"], "release")

        # A source tree that predates the profile never had its option set
        # enforced; a missing key must not read as release.
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "PULP_PROFILE:UNINITIALIZED=release\n", ""
            ),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "PULP_PROFILE is missing"):
            self.marker()

    def test_overridden_release_profile_cannot_mint_release_provenance(self) -> None:
        path = self.build / "CMakeCache.txt"
        # Control: an explicit OFF behaves like the absent key and mints.
        path.write_text(
            path.read_text(encoding="utf-8") + "PULP_PROFILE_OVERRIDDEN:INTERNAL=OFF\n",
            encoding="utf-8",
        )
        self.assertEqual(self.marker()["build_profile"], "release")

        # PULP_PROFILE still says release, but an enforced option was overridden.
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "PULP_PROFILE_OVERRIDDEN:INTERNAL=OFF\n", "PULP_PROFILE_OVERRIDDEN:INTERNAL=ON\n"
            ),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "PULP_PROFILE_ALLOW_OVERRIDE"):
            self.marker()

    def test_verify_rejects_a_marker_claiming_a_development_profile(self) -> None:
        marker = self.marker()
        marker["build_profile"] = "dev"
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "build_profile is 'dev'"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )

    def test_verify_accepts_a_marker_minted_before_the_build_profile_key_existed(self) -> None:
        marker = self.marker()
        del marker["build_profile"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            ),
            marker,
        )

    def test_verify_accepts_a_marker_minted_before_the_bridge_exec_key_existed(self) -> None:
        marker = self.marker()
        del marker["features"]["bridge_exec"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            ),
            marker,
        )

    def test_development_vellum_d15_cannot_mint_release_provenance(self) -> None:
        # Control: a build without D15 mints the production marker.
        self.assertTrue(self.marker()["distribution_eligible"])

        cache = (self.build / "CMakeCache.txt").read_text(encoding="utf-8")
        cache = cache.replace(
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE",
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=TRUE",
        )
        (self.build / "CMakeCache.txt").write_text(cache, encoding="utf-8")
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "Vellum D15.*development-only"
        ):
            self.marker()

    def test_release_eligible_flag_alone_cannot_mint_d15_provenance(self) -> None:
        cache = (self.build / "CMakeCache.txt").read_text(encoding="utf-8")
        cache = cache.replace(
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE",
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=TRUE",
        ).replace(
            "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE:INTERNAL=FALSE",
            "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE:INTERNAL=TRUE",
        )
        (self.build / "CMakeCache.txt").write_text(cache, encoding="utf-8")
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "not yet supported by the production archive"
        ):
            self.marker()

    def test_verify_rejects_a_marker_claiming_a_traced_release(self) -> None:
        marker = self.marker()
        marker["features"]["tracing"] = True
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaises(provenance.ProvenanceError):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )

    def test_verify_accepts_a_marker_minted_before_the_tracing_key_existed(self) -> None:
        marker = self.marker()
        del marker["features"]["tracing"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            ),
            marker,
        )

    def test_stamp_command_emits_capability_handoff(self) -> None:
        shared = self.prefix / "share/pulp"
        binary = self.prefix / "bin"
        shared.mkdir(parents=True)
        binary.mkdir()
        (binary / "pulp-import-design").write_bytes(b"importer fixture")
        for value in provenance._importer_runtime_paths(
            self.prefix, "linux-x64"
        ):
            path = Path(value)
            (self.prefix / path).parent.mkdir(parents=True, exist_ok=True)
            (self.prefix / path).write_bytes(f"fixture {path.name}".encode())
        capabilities = {"schema": "fixture.capabilities.v1"}
        (shared / "agent-capabilities.json").write_text(
            json.dumps(capabilities) + "\n", encoding="utf-8"
        )
        (shared / "agent-capabilities.schema.json").write_text(
            json.dumps(
                {
                    "type": "object",
                    "additionalProperties": False,
                    "required": ["schema"],
                    "properties": {
                        "schema": {"const": "fixture.capabilities.v1"}
                    },
                }
            ),
            encoding="utf-8",
        )
        handoff_schema = (
            SCRIPT.parents[2]
            / "docs/status/agent-capability-handoff.schema.json"
        )
        (shared / handoff_schema.name).write_bytes(handoff_schema.read_bytes())
        self.assertEqual(
            provenance.main(
                [
                    "stamp",
                    "--prefix",
                    str(self.prefix),
                    "--build-dir",
                    str(self.build),
                    "--source-dir",
                    str(self.source),
                    "--release-tag",
                    f"v{VERSION}",
                    "--source-sha",
                    self.sha,
                    "--platform",
                    "linux-x64",
                ]
            ),
            0,
        )
        emitted = json.loads(
            (shared / "agent-capability-handoff.json").read_text(encoding="utf-8")
        )
        self.assertEqual(emitted["sdk_source_sha"], self.sha)
        self.assertEqual(emitted["agent_capabilities"]["content"], capabilities)

    def test_importer_runtime_paths_include_private_node_at_floor(self) -> None:
        (self.prefix / "version.txt").write_text("0.813.0\n", encoding="utf-8")
        before = provenance._importer_runtime_paths(self.prefix, "darwin-arm64")
        self.assertNotIn("bin/browser_capture-v1/node", before)
        (self.prefix / "version.txt").write_text("0.813.1\n", encoding="utf-8")
        at_floor = provenance._importer_runtime_paths(self.prefix, "darwin-arm64")
        self.assertIn("bin/browser_capture-v1/node", at_floor)
        self.assertIn("bin/browser_capture-v1/node.LICENSE", at_floor)
        windows = provenance._importer_runtime_paths(self.prefix, "windows-x64")
        self.assertIn("bin/browser_capture-v1/node.exe", windows)
        self.assertNotIn("bin/browser_capture-v1/node", windows)

    def test_importer_runtime_paths_include_materialized_sibling_at_floor(self) -> None:
        sibling = "bin/jsx-runtime/materialized_binding_contract.mjs"
        (self.prefix / "version.txt").write_text("0.917.0\n", encoding="utf-8")
        before = provenance._importer_runtime_paths(self.prefix, "linux-x64")
        self.assertNotIn(sibling, before)
        (self.prefix / "version.txt").write_text("0.918.0\n", encoding="utf-8")
        at_floor = provenance._importer_runtime_paths(self.prefix, "linux-x64")
        self.assertIn(sibling, at_floor)
        self.assertIn("bin/jsx-runtime/materialized_source_emitter.mjs", at_floor)
        self.assertIn("bin/jsx-runtime/materialized_ids_map.mjs", at_floor)

    def test_historical_matrix_without_node_floor_remains_supported(self) -> None:
        matrix = self.root / "historical-release-product-matrix.json"
        matrix.write_text(
            json.dumps({"common_cli_members": ["browser_capture/capture.mjs"]}),
            encoding="utf-8",
        )
        with mock.patch.object(provenance, "PRODUCT_MATRIX", matrix):
            paths = provenance._importer_runtime_paths(self.prefix, "darwin-arm64")
        self.assertEqual(paths, {"bin/browser_capture-v1/capture.mjs"})

    def test_product_matrix_readers_reject_repeated_keys(self) -> None:
        for text in (
            '{"capability_handoff_floor": "1.0.0", "capability_handoff_floor": "999.0.0",'
            ' "common_cli_members": []}',
            '{"common_cli_members": ["browser_capture/a.mjs"], "common_cli_members": []}',
        ):
            matrix = self.root / "ambiguous-release-product-matrix.json"
            matrix.write_text(text, encoding="utf-8")
            with mock.patch.object(provenance, "PRODUCT_MATRIX", matrix):
                with self.assertRaises(provenance.ProvenanceError):
                    provenance._capability_handoff_required(self.prefix)
                with self.assertRaises(provenance.ProvenanceError):
                    provenance._importer_runtime_paths(self.prefix, "darwin-arm64")

    def test_stamp_succeeds_without_posix_fchmod(self) -> None:
        marker = self.marker()
        with mock.patch.object(provenance.os, "fchmod", None, create=True):
            provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            json.loads(
                (self.prefix / "sdk-provenance.json").read_text(encoding="utf-8")
            ),
            marker,
        )

    def test_windows_release_binds_the_windows_view_script_archive(self) -> None:
        archive = self.prefix / "lib/pulp-view-script.lib"
        archive.write_bytes(b"windows view script fixture\n")
        marker = self.marker(platform="windows-x64")
        self.assertIn("lib/pulp-view-script.lib", marker["integrity"]["files"])
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="windows-x64",
                expected_source_sha=self.sha,
            ),
            marker,
        )

    def test_rejects_tag_version_mismatch(self) -> None:
        with self.assertRaisesRegex(provenance.ProvenanceError, "does not match"):
            self.marker(release_tag="v1.2.3")

    def test_rejects_oversized_installed_build_info(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.write_bytes(b" " * (provenance.BUILD_INFO_MAX_BYTES + 1))
        with self.assertRaisesRegex(provenance.ProvenanceError, "byte limit"):
            self.marker()

    def test_rejects_tag_source_mismatch(self) -> None:
        subprocess.run(
            ["git", "-C", self.source, "-c", "user.name=Test", "-c", "user.email=test@example.com",
             "commit", "--allow-empty", "-qm", "later"],
            check=True,
        )
        later = subprocess.check_output(
            ["git", "-C", self.source, "rev-parse", "HEAD"], text=True, encoding="utf-8"
        ).strip()
        with self.assertRaisesRegex(provenance.ProvenanceError, "identify one commit"):
            self.marker(source_sha=later)

    def test_rejects_missing_release_inspector_component(self) -> None:
        (self.build / "CMakeCache.txt").write_text(
            "PULP_TRACING:BOOL=OFF\n"
            "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
            "PULP_ENABLE_INSPECTOR:BOOL=OFF\n"
            "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE\n"
            "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE:INTERNAL=FALSE\n",
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "inspector=ON"):
            self.marker()

    def test_historical_release_before_inspector_floor_requires_component_off(self) -> None:
        version = "0.771.0"
        (self.prefix / "version.txt").write_text(f"{version}\n", encoding="utf-8")
        self.write_build_info(version=version)
        (self.build / "CMakeCache.txt").write_text(
            "PULP_TRACING:BOOL=OFF\n"
            "PULP_ENABLE_AUDIO_PROBES:BOOL=OFF\n"
            "PULP_ENABLE_INSPECTOR:BOOL=OFF\n"
            "PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n"
            "PULP_PROFILE:STRING=release\n"
            "PULP_GPU_AUDIO_HAS_VELLUM_D15:INTERNAL=FALSE\n"
            "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE:INTERNAL=FALSE\n",
            encoding="utf-8",
        )
        subprocess.run(
            ["git", "-C", self.source, "-c", "tag.gpgSign=false", "tag", f"v{version}"],
            check=True,
        )
        marker = self.marker(release_tag=f"v{version}")
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        self.assertEqual(
            marker["features"],
            {"audio_probes": False, "bridge_exec": False, "inspector": False, "tracing": False},
        )
        self.assertNotIn("integrity", marker)
        self.assertEqual(
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            ),
            marker,
        )

    def test_rejects_release_audio_probes(self) -> None:
        (self.build / "CMakeCache.txt").write_text(
            "PULP_ENABLE_AUDIO_PROBES:BOOL=ON\n"
            "PULP_ENABLE_INSPECTOR:BOOL=ON\n",
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "audio_probes=OFF"):
            self.marker()

    def test_rejects_dirty_tracked_source(self) -> None:
        tracked = self.source / "tracked.txt"
        tracked.write_text("clean\n", encoding="utf-8")
        subprocess.run(["git", "-C", self.source, "add", tracked.name], check=True)
        subprocess.run(
            [
                "git",
                "-C",
                self.source,
                "-c",
                "user.name=Test",
                "-c",
                "user.email=test@example.com",
                "commit",
                "-qm",
                "tracked fixture",
            ],
            check=True,
        )
        later = subprocess.check_output(
            ["git", "-C", self.source, "rev-parse", "HEAD"], text=True, encoding="utf-8"
        ).strip()
        subprocess.run(
            [
                "git",
                "-C",
                self.source,
                "-c",
                "tag.gpgSign=false",
                "tag",
                "-f",
                f"v{VERSION}",
                later,
            ],
            check=True,
        )
        tracked.write_text("dirty\n", encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "clean tracked source"):
            self.marker(source_sha=later)

    def test_untracked_source_input_does_not_block_official_marker(self) -> None:
        (self.source / "configure-input.txt").write_text(
            "untracked\n", encoding="utf-8"
        )
        self.assertEqual(self.marker()["source_git_dirty"], False)

    def test_rejects_unsafe_installed_build_info(self) -> None:
        cases = (
            ({"dirty": True}, "tracked source changes"),
            ({"build_type": "Debug"}, "not a Release build"),
            ({"version": "1.2.3"}, "SDK version does not match"),
            ({"source_sha": "b" * 40}, "source SHA does not match"),
        )
        for values, message in cases:
            with self.subTest(values=values):
                self.write_build_info(**values)
                with self.assertRaisesRegex(provenance.ProvenanceError, message):
                    self.marker()
        self.write_build_info()

    def test_rejects_duplicate_installed_build_info_constant(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        with path.open("a", encoding="utf-8") as handle:
            handle.write(
                'inline constexpr std::string_view kSdkVersion = "9.8.7";\n'
            )
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "canonical generated structure"
        ):
            self.marker()

    def test_rejects_commented_safe_values_with_alternate_active_declaration(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.write_text(
            "/*\n"
            'inline constexpr std::string_view kBuildType = "Release";\n'
            f'inline constexpr std::string_view kGitSha = "{self.sha[:7]}";\n'
            "inline constexpr bool kGitDirty = false;\n"
            f'inline constexpr std::string_view kSdkVersion = "{VERSION}";\n'
            "*/\n"
            'constexpr inline std::string_view kBuildType = "Debug";\n'
            f'constexpr inline std::string_view kGitSha = "{self.sha[:7]}";\n'
            "constexpr inline bool kGitDirty = true;\n"
            f'constexpr inline std::string_view kSdkVersion = "{VERSION}";\n',
            encoding="utf-8",
        )
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "canonical generated structure"
        ):
            self.marker()

    def test_rejects_preprocessor_disabled_safe_declarations(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.write_text("#if 0\n" + path.read_text(encoding="utf-8") + "#endif\n", encoding="utf-8")
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "canonical generated structure"
        ):
            self.marker()

    def test_rejects_preprocessor_directives_joined_on_one_line(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "#pragma once\n\n#include <string_view>\n\n",
                "#pragma once #include <string_view>\n",
            ),
            encoding="utf-8",
        )
        with self.assertRaisesRegex(
            provenance.ProvenanceError, "canonical generated structure"
        ):
            self.marker()

    def test_rejects_preprocessor_directives_split_across_lines(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        original = path.read_text(encoding="utf-8")
        for old, new in (
            ("#pragma once", "#pragma\nonce"),
            ("#include <string_view>", "#include\n<string_view>"),
        ):
            with self.subTest(directive=old):
                path.write_text(original.replace(old, new), encoding="utf-8")
                with self.assertRaisesRegex(
                    provenance.ProvenanceError, "canonical generated structure"
                ):
                    self.marker()
        path.write_text(original, encoding="utf-8")

    def test_rejects_declarations_hidden_by_continued_line_comments(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        hidden = "".join(
            f"// \\\n{line}\n"
            for line in path.read_text(encoding="utf-8").splitlines()
            if "inline constexpr" in line
        )
        path.write_text(hidden, encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "line splicing"):
            self.marker()

    def test_rejects_preprocessing_digraphs(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        path.write_text(
            "%:if 0\n" + path.read_text(encoding="utf-8") + "%:endif\n",
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "digraphs"):
            self.marker()

    def test_rejects_declarations_embedded_in_raw_string(self) -> None:
        path = self.prefix / provenance.BUILD_INFO_PATH
        declarations = "\n".join(
            line
            for line in path.read_text(encoding="utf-8").splitlines()
            if "inline constexpr" in line
        )
        path.write_text(
            f'constexpr auto payload = R"fixture(\n{declarations}\n)fixture";\n',
            encoding="utf-8",
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "raw strings"):
            self.marker()

    def test_verify_rejects_marker_for_different_prefix_version(self) -> None:
        marker = self.marker()
        marker["sdk_version"] = "1.2.3"
        marker["source_git_ref"] = "v1.2.3"
        (self.prefix / "sdk-provenance.json").write_text(
            json.dumps(marker), encoding="utf-8"
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "selected SDK prefix"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )

    def test_verify_rejects_wrong_expected_commit(self) -> None:
        marker = self.marker()
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "source_git_sha"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha="b" * 40,
            )

    def test_verify_rejects_wrong_expected_platform(self) -> None:
        marker = self.marker()
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "platform"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="linux-x64",
                expected_source_sha=self.sha,
            )

    def test_verify_rejects_mixed_widget_bridge_header_and_archive(self) -> None:
        marker = self.marker()
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        (self.prefix / "include/pulp/view/widget_bridge.hpp").write_bytes(
            b"stale widget bridge fixture\n"
        )
        with self.assertRaisesRegex(provenance.ProvenanceError, "coherence integrity"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )

    def test_verify_rejects_missing_marker(self) -> None:
        with self.assertRaisesRegex(provenance.ProvenanceError, "cannot read valid"):
            provenance.verify_release_marker(
                self.prefix,
                expected_platform="darwin-arm64",
                expected_source_sha=self.sha,
            )



VELLUM_TAG = "v4.5.6"
VELLUM_DIGEST = "1" * 64
VELLUM_MANIFEST = "2" * 64


class VellumModeProvenanceTests(unittest.TestCase):
    """An SDK whose UI comes from Vellum binds the bundled Vellum, not Pulp's view."""

    setUp_base = SdkProvenanceTests.setUp
    tearDown = SdkProvenanceTests.tearDown
    marker = SdkProvenanceTests.marker
    write_build_info = SdkProvenanceTests.write_build_info

    def setUp(self) -> None:
        self.setUp_base()
        (self.prefix / "include/pulp/view/widget_bridge.hpp").unlink()
        (self.prefix / "lib/libpulp-view-script.a").unlink()
        self.write_config("ON")
        self.record = {
            "schema": "pulp.vellum-sdk-provenance.v1",
            "source": "pinned-release",
            "verified": True,
            "tag": VELLUM_TAG,
            "version": VELLUM_TAG[1:],
            "archive_sha256": VELLUM_DIGEST,
            "manifest_sha256": VELLUM_MANIFEST,
        }
        self.write_record(self.record)
        with (self.build / "CMakeCache.txt").open("a", encoding="utf-8") as cache:
            cache.write("PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON\n")
        (self.source / "pulp.lock").write_text(
            json.dumps({"schema": "pulp.lock.v2", "vellum": {"tag": VELLUM_TAG,
            "sdk": {"darwin-arm64": {"digest": VELLUM_DIGEST,
                                   "manifest_digest": VELLUM_MANIFEST}}}}),
            encoding="utf-8",
        )

    def write_config(self, mode: str) -> None:
        config = self.prefix / provenance.PULP_CONFIG_PATH
        config.parent.mkdir(parents=True, exist_ok=True)
        config.write_text(f'set(PULP_SDK_UI_FROM_VELLUM "{mode}")\n', encoding="utf-8")

    def record_path(self) -> Path:
        return (self.prefix / provenance.VELLUM_BUNDLE_ROOT / VELLUM_TAG[1:]
                / provenance.VELLUM_RECORD_NAME)

    def write_record(self, record: dict[str, object]) -> None:
        self.record_path().parent.mkdir(parents=True, exist_ok=True)
        self.record_path().write_text(json.dumps(record), encoding="utf-8")

    def verify(self) -> dict[str, object]:
        return provenance.verify_release_marker(
            self.prefix, expected_platform="darwin-arm64", expected_source_sha=self.sha)

    def stamp(self) -> dict[str, object]:
        marker = self.marker()
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        return marker

    def test_backfill_provenance_accepts_the_historical_darwin_lock(self) -> None:
        (self.source / "pulp.lock").write_text(json.dumps({
            "schema": "pulp.lock.v1",
            "vellum": {"tag": VELLUM_TAG, "sdk_digest": VELLUM_DIGEST,
                       "sdk_manifest_digest": VELLUM_MANIFEST},
        }), encoding="utf-8")
        self.assertTrue(self.stamp()["ui_from_vellum"])

    def test_ambiguous_v2_lock_pin_cannot_be_stamped(self) -> None:
        lock = (self.source / "pulp.lock").read_text(encoding="utf-8")
        self.assertIn('"manifest_digest"', lock)
        repeated = lock.replace(
            '"manifest_digest"', '"manifest_digest": "' + "0" * 64 + '", "manifest_digest"'
        )
        self.assertNotEqual(repeated, lock)
        (self.source / "pulp.lock").write_text(repeated, encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "repeated JSON key"):
            self.marker()

    def test_vellum_provenance_requires_the_requested_platform(self) -> None:
        with self.assertRaisesRegex(provenance.ProvenanceError, "linux-x64"):
            provenance._verify_vellum_against_lock(self.prefix, self.source, "linux-x64")

    def test_mode_sdk_binds_the_verified_vellum_record_and_its_mode(self) -> None:
        marker = self.stamp()
        self.assertIs(marker["ui_from_vellum"], True)
        self.assertEqual(
            sorted(marker["integrity"]["files"]),
            [provenance.PULP_CONFIG_PATH.as_posix(),
             self.record_path().relative_to(self.prefix).as_posix()],
        )
        self.assertEqual(self.verify(), marker)

    def install_shared_convolver(self, *, shared: bool = True) -> dict[str, bool]:
        """The GPU-audio facts release-cli.yml builds for darwin-arm64."""
        facts = {"shared_provider": shared, "shared_convolver": True,
                 "exact_provider_proof": False}
        states = {key: "ON" if value else "OFF" for key, value in facts.items()}
        with (self.build / "CMakeCache.txt").open("a", encoding="utf-8") as cache:
            cache.write("PULP_GPU_AUDIO_CAPABILITY_SCHEMA:INTERNAL=1\n")
            for key, (name, _) in provenance.GPU_AUDIO_CAPABILITIES.items():
                cache.write(f"{name}:BOOL={states[key]}\n")
        with (self.prefix / provenance.PULP_CONFIG_PATH).open("a", encoding="utf-8") as config:
            config.write('set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA "1")\n')
            for key, (_, exported) in provenance.GPU_AUDIO_CAPABILITIES.items():
                config.write(f'set({exported} "{states[key]}")\n')
        (self.prefix / "lib/libpulp-gpu-audio.a").write_bytes(b"gpu audio fixture")
        return facts

    def test_bundled_vellum_authenticates_the_shared_convolver(self) -> None:
        facts = self.install_shared_convolver()
        marker = self.stamp()
        self.assertEqual(marker["gpu_audio"]["capabilities"], facts)
        self.assertEqual(self.verify(), marker)

    def test_vellum_mode_convolver_still_needs_a_shared_provider(self) -> None:
        self.install_shared_convolver(shared=False)
        with self.assertRaisesRegex(provenance.ProvenanceError, "authenticated shared provider"):
            self.marker()

    def test_vellum_mode_convolver_is_apple_silicon_only(self) -> None:
        facts = self.install_shared_convolver()
        with self.assertRaisesRegex(provenance.ProvenanceError, "authenticated shared provider"):
            provenance._gpu_audio_capability_receipt(self.prefix, "darwin-x64", facts)

    def test_convolver_needs_the_vellum_the_lock_pins(self) -> None:
        self.install_shared_convolver()
        self.write_record({**self.record, "archive_sha256": "3" * 64})
        with self.assertRaisesRegex(provenance.ProvenanceError, "pulp.lock"):
            self.marker()
        self.write_record({**self.record, "verified": False})
        with self.assertRaisesRegex(provenance.ProvenanceError, "verified pinned Vellum"):
            self.marker()

    def test_installed_mode_alone_does_not_authenticate_the_convolver(self) -> None:
        self.install_shared_convolver()
        cache = self.build / "CMakeCache.txt"
        cache.write_text(cache.read_text(encoding="utf-8").replace(
            "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON", "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF"),
            encoding="utf-8")
        with self.assertRaisesRegex(provenance.ProvenanceError, "PULP_UI_FROM_VELLUM_IN_TREE=OFF"):
            self.marker()

    def test_default_sdk_marker_records_pulps_own_ui(self) -> None:
        self.write_config("OFF")
        (self.build / "CMakeCache.txt").write_text(
            (self.build / "CMakeCache.txt").read_text(encoding="utf-8").replace(
                "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=ON", "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF"),
            encoding="utf-8",
        )
        (self.prefix / "include/pulp/view/widget_bridge.hpp").write_bytes(b"header\n")
        (self.prefix / "lib/libpulp-view-script.a").write_bytes(b"archive\n")
        marker = self.stamp()
        self.assertIs(marker["ui_from_vellum"], False)
        self.assertEqual(
            sorted(marker["integrity"]["files"]),
            ["include/pulp/view/widget_bridge.hpp", "lib/libpulp-view-script.a"],
        )
        self.assertEqual(self.verify(), marker)

    def test_mode_sdk_shipping_pulps_view_cannot_be_stamped(self) -> None:
        (self.prefix / "include/pulp/view/widget_bridge.hpp").write_bytes(b"header\n")
        with self.assertRaisesRegex(provenance.ProvenanceError, "must not ship Pulp's own view"):
            self.marker()

    def test_build_and_installed_mode_must_agree(self) -> None:
        self.write_config("OFF")
        with self.assertRaisesRegex(provenance.ProvenanceError, "records PULP_SDK_UI_FROM_VELLUM OFF"):
            self.marker()

    def test_unverified_bundled_vellum_cannot_be_stamped(self) -> None:
        self.write_record({**self.record, "source": "local", "verified": False,
                           "reason": "not staged by bundle_vellum_sdk.py"})
        with self.assertRaisesRegex(provenance.ProvenanceError, "not staged by bundle_vellum_sdk"):
            self.marker()

    def test_bundled_vellum_must_be_pulp_lock_pin(self) -> None:
        self.write_record({**self.record, "archive_sha256": "3" * 64})
        with self.assertRaisesRegex(provenance.ProvenanceError, "not pulp.lock's pinned"):
            self.marker()

    def test_marker_claiming_pulps_view_is_rejected_on_a_mode_sdk(self) -> None:
        marker = self.stamp()
        marker["ui_from_vellum"] = False
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "UI is Pulp's own, but"):
            self.verify()

    def test_marker_claiming_vellum_is_rejected_on_a_default_sdk(self) -> None:
        self.stamp()
        self.write_config("OFF")
        with self.assertRaisesRegex(provenance.ProvenanceError, "UI comes from Vellum, but"):
            self.verify()

    def test_marker_before_the_mode_key_reads_as_pulps_own_ui(self) -> None:
        marker = self.stamp()
        del marker["ui_from_vellum"]
        provenance.write_atomically(self.prefix / "sdk-provenance.json", marker)
        with self.assertRaisesRegex(provenance.ProvenanceError, "UI is Pulp's own, but"):
            self.verify()

    def test_swapped_vellum_record_breaks_coherence(self) -> None:
        self.stamp()
        self.write_record({**self.record, "manifest_sha256": "4" * 64})
        with self.assertRaisesRegex(provenance.ProvenanceError, "coherence integrity"):
            self.verify()

    def test_mode_stamp_emits_a_handoff_without_an_importer(self) -> None:
        shared = self.prefix / "share/pulp"
        (shared / "agent-capabilities.json").write_text(
            json.dumps({"schema": "fixture.capabilities.v1"}) + "\n", encoding="utf-8")
        (shared / "agent-capabilities.schema.json").write_text(
            json.dumps({"type": "object", "required": ["schema"],
                        "properties": {"schema": {"const": "fixture.capabilities.v1"}}}),
            encoding="utf-8")
        schema = SCRIPT.parents[2] / "docs/status/agent-capability-handoff.schema.json"
        (shared / schema.name).write_bytes(schema.read_bytes())
        self.assertIsNone(provenance.importer_runtime_contract(self.prefix, "darwin-arm64"))
        self.assertEqual(provenance.main([
            "stamp", "--prefix", str(self.prefix), "--build-dir", str(self.build),
            "--source-dir", str(self.source), "--release-tag", f"v{VERSION}",
            "--source-sha", self.sha, "--platform", "darwin-arm64"]), 0)
        emitted = json.loads((shared / "agent-capability-handoff.json").read_text(encoding="utf-8"))
        self.assertIsNone(emitted["importer"])
        self.assertIs(emitted["ui_from_vellum"], True)

if __name__ == "__main__":
    unittest.main()
