import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import sdk_development_provenance as tool

SHA = 'a' * 40
HEADER = '''#pragma once
#include <string_view>
namespace pulp::runtime {
inline constexpr std::string_view kBuildType = "Release";
inline constexpr std::string_view kBuildIso8601 = "today";
inline constexpr std::string_view kGitSha = "aaaaaaaaaa";
inline constexpr bool kGitDirty = false;
inline constexpr std::string_view kSdkVersion = "0.876.1";
inline constexpr std::string_view kStampLabel = "test";
}
'''

def member(name, payload, timestamp='0'):
    return (name.ljust(16) + timestamp.ljust(12) + '0'.ljust(6) +
            '0'.ljust(6) + '100644'.ljust(8) + str(len(payload)).ljust(10) +
            '`\n').encode() + payload + (b'\n' if len(payload) % 2 else b'')


def archive(timestamp='0', payload=b'code'):
    return b'!<arch>\n' + member('__.SYMDEF', b'index', timestamp) + member('node.o/', payload)


def stamp_script(os_name, arch_list):
    # The two lines of the configured source-install stamp the tool reads.
    return (f'set(_bridge_exec "false")\nset(_os "{os_name}")\n'
            f'set(_arch_list "{arch_list}")\nset(_archs "")\n').encode()


class AdoptionTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.source, self.build, self.prefix = (self.root / p for p in ('source', 'build', 'prefix'))
        for p in (self.source, self.build, self.prefix):
            p.mkdir()
        self.cache = self.build / 'CMakeCache.txt'
        self.cache.write_text(f'CMAKE_HOME_DIRECTORY:INTERNAL={self.source}\n'
                              f'CMAKE_CACHEFILE_DIR:INTERNAL={self.build}\n'
                              'CMAKE_BUILD_TYPE:STRING=Release\nPULP_BUILD_WEBVIEW:BOOL=OFF\n', encoding="utf-8")
        self.built_header = self.build / 'core/runtime/generated/Release/pulp/runtime/build_info.hpp'
        self.header = self.prefix / 'include/pulp/runtime/build_info.hpp'
        self.installed_archive = self.prefix / 'lib/libpulp-gpu-audio.a'
        for p, data in ((self.built_header, HEADER.encode()), (self.header, HEADER.encode()),
                        (self.build / 'core/gpu_audio/libpulp-gpu-audio.a', archive()),
                        (self.installed_archive, archive('123')),
                        (self.prefix / 'lib/cmake/Pulp/PulpConfig.cmake', b'config'),
                        (self.prefix / 'lib/cmake/Pulp/PulpTargets.cmake', b'targets'),
                        (self.build / 'PulpConfig.cmake', b'config'),
                        (self.prefix / 'version.txt', b'0.876.1\n'),
                        (self.prefix / 'sdk_build_type.txt', b'Release\n'),
                        (self.build / 'PulpStampSourceInstall.cmake', stamp_script('darwin', 'arm64'))):
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        self.mock = patch.object(tool, 'git', side_effect=lambda source, *args: SHA if args[0] == 'rev-parse' else '')
        self.mock.start()
        self.addCleanup(self.mock.stop)

    def inspect(self, sha=SHA):
        return tool.inspect(self.source, self.build, self.prefix, sha)

    def write_stamp(self, os_name, arch_list):
        (self.build / 'PulpStampSourceInstall.cmake').write_bytes(stamp_script(os_name, arch_list))

    def test_inspect_validates_complete_source_sha_and_header_prefixes(self):
        for sha in ('a' * 40, 'a' * 64):
            with self.subTest(length=len(sha)):
                header = HEADER.replace('"aaaaaaaaaa"', f'"{sha[:7]}"')
                self.built_header.write_text(header, encoding="utf-8")
                self.header.write_text(header, encoding="utf-8")
                with patch.object(tool, 'git', side_effect=lambda source, *args: sha if args[0] == 'rev-parse' else ''):
                    self.assertEqual(self.inspect(sha)['source_git_sha'], sha)

        for length in range(41, 64):
            with self.subTest(length=length):
                sha = 'a' * length
                with patch.object(tool, 'git', side_effect=lambda source, *args: sha if args[0] == 'rev-parse' else ''):
                    with self.assertRaisesRegex(tool.ProvenanceError, 'expected exact source SHA'):
                        tool.inspect(self.source, self.build, self.prefix, sha)

        full_sha = 'a' * 64
        prefix_header = HEADER.replace('"aaaaaaaaaa"', f'"{full_sha[:40]}"')
        self.built_header.write_text(prefix_header, encoding="utf-8")
        self.header.write_text(prefix_header, encoding="utf-8")
        with patch.object(tool, 'git', side_effect=lambda source, *args: full_sha if args[0] == 'rev-parse' else ''):
            with self.assertRaisesRegex(tool.ProvenanceError, 'source SHA'):
                self.inspect(full_sha)

    def test_platform_is_the_source_install_stamps_platform(self):
        # Consumers compare it with their own platform, and Spectr selects its
        # editor by it, so a development marker without it reads as no platform.
        self.assertEqual(self.inspect()['platform'], 'darwin-arm64')

    def test_platform_normalizes_architecture_names_like_the_stamp(self):
        for os_name, arch_list, expected in (
                ('linux', 'x86_64', 'linux-x64'),
                ('linux', 'aarch64', 'linux-arm64'),
                ('darwin', 'arm64;x86_64', 'darwin-universal'),
                ('darwin', 'arm64;arm64', 'darwin-arm64'),
                ('windows', 'x86-win', 'windows-x86-win')):
            with self.subTest(arch_list=arch_list):
                self.write_stamp(os_name, arch_list)
                self.assertEqual(self.inspect()['platform'], expected)

    def test_build_without_the_configured_stamp_is_refused(self):
        (self.build / 'PulpStampSourceInstall.cmake').unlink()
        with self.assertRaisesRegex(tool.ProvenanceError, 'PulpStampSourceInstall'):
            self.inspect()

    def test_unrecognized_platform_is_refused(self):
        self.write_stamp('plan9', 'arm64')
        with self.assertRaisesRegex(tool.ProvenanceError, 'unrecognized SDK platform'):
            self.inspect()

    def test_truthful_development_accepts_only_index_timestamp_difference(self):
        doc = self.inspect()
        self.assertFalse(doc['distribution_eligible'])
        self.assertEqual(doc['cache_features']['PULP_BUILD_WEBVIEW'], 'OFF')
        self.assertEqual(doc['profile'], 'existing-build-experiment')
        tool.publish(self.prefix, doc)
        self.assertEqual((self.prefix / 'sdk-provenance.json').stat().st_mode & 0o777, 0o644)
        with self.assertRaises(FileExistsError):
            tool.publish(self.prefix, doc)

    def test_source_head_and_dirty_rejected(self):
        for output in ('b' * 40, ' M tracked'):
            with self.subTest(output=output), patch.object(tool, 'git', return_value=output):
                with self.assertRaises(tool.ProvenanceError):
                    self.inspect()

    def test_header_drift_rejected(self):
        self.header.write_text(HEADER.replace('aaaaaaaaaa', 'bbbbbbbbbb'), encoding="utf-8")
        with self.assertRaisesRegex(tool.ProvenanceError, 'header drift'):
            self.inspect()

    def test_matching_wrong_headers_rejected(self):
        for p in (self.header, self.built_header):
            p.write_text(HEADER.replace('aaaaaaaaaa', 'bbbbbbbbbb'), encoding="utf-8")
        with self.assertRaisesRegex(tool.ProvenanceError, 'source SHA'):
            self.inspect()

    def test_object_drift_rejected(self):
        self.installed_archive.write_bytes(archive('123', b'evil'))
        with self.assertRaisesRegex(tool.ProvenanceError, 'archive drift'):
            self.inspect()

    def test_non_index_timestamp_drift_rejected(self):
        self.installed_archive.write_bytes(b'!<arch>\n' + member('__.SYMDEF', b'index') + member('node.o/', b'code', '123'))
        with self.assertRaisesRegex(tool.ProvenanceError, 'archive drift'):
            self.inspect()

    def test_cache_source_drift_rejected(self):
        self.cache.write_text(self.cache.read_text(encoding='utf-8').replace(str(self.source), str(self.prefix)), encoding='utf-8')
        with self.assertRaisesRegex(tool.ProvenanceError, 'cache source'):
            self.inspect()

    def test_windows_crlf_cache_paths_are_normalized(self):
        self.cache.write_bytes(self.cache.read_bytes().replace(b'\n', b'\r\n'))
        self.assertEqual(self.inspect()['build_type'], 'Release')

    def test_msvc_gpu_archive_is_accepted(self):
        built = self.build / 'core/gpu_audio/libpulp-gpu-audio.a'
        installed = self.installed_archive
        built.rename(self.build / 'core/gpu_audio/libpulp-gpu-audio.lib')
        installed.rename(self.prefix / 'lib/libpulp-gpu-audio.lib')
        self.assertEqual(self.inspect()['build_type'], 'Release')

    def test_config_drift_rejected(self):
        (self.prefix / 'lib/cmake/Pulp/PulpConfig.cmake').write_text('wrong config', encoding="utf-8")
        with self.assertRaisesRegex(tool.ProvenanceError, 'package config drift'):
            self.inspect()

    def test_marker_drift_rejected(self):
        for name, original in [('version.txt', '0.876.1'), ('sdk_build_type.txt', 'Release')]:
            with self.subTest(name=name):
                path = self.prefix / name
                path.write_text('wrong', encoding="utf-8")
                with self.assertRaisesRegex(tool.ProvenanceError, 'marker drift'):
                    self.inspect()
                path.write_text(original, encoding="utf-8")

    def test_unrelated_cache_entries_not_disclosed(self):
        with self.cache.open('a', encoding='utf-8') as stream:
            stream.write('PULP_SECRET_TOKEN:STRING=never-publish-this\n')
        self.assertNotIn('never-publish-this', str(self.inspect()))

    def test_bridge_exec_reads_the_option_and_treats_absence_as_compiled_in(self):
        # The fixture cache predates the option: the bridge was compiled in
        # unconditionally, so the honest answer is True.
        doc = self.inspect()
        self.assertNotIn('PULP_DEV_BRIDGE_EXEC', doc['cache_features'])
        self.assertTrue(doc['bridge_exec'])

        with self.cache.open('a', encoding='utf-8') as stream:
            stream.write('PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n')
        doc = self.inspect()
        self.assertEqual(doc['cache_features']['PULP_DEV_BRIDGE_EXEC'], 'OFF')
        self.assertFalse(doc['bridge_exec'])

        # Control: ON is reported as present, so False above is the value, not a default.
        self.cache.write_text(self.cache.read_text(encoding='utf-8').replace(
            'PULP_DEV_BRIDGE_EXEC:BOOL=OFF\n', 'PULP_DEV_BRIDGE_EXEC:BOOL=ON\n'), encoding='utf-8')
        self.assertTrue(self.inspect()['bridge_exec'])

    def test_build_profile_reads_the_cache_and_treats_absence_as_dev(self):
        # The fixture cache predates PULP_PROFILE: nothing enforced a release
        # option set, so the honest answer is dev.
        self.assertEqual(self.inspect()['build_profile'], 'dev')

        with self.cache.open('a', encoding='utf-8') as stream:
            stream.write('PULP_PROFILE:STRING=release\n')
        self.assertEqual(self.inspect()['build_profile'], 'release')

        # Control: an explicit dev is reported verbatim, so the default above
        # is a default and not the only value the reader can produce.
        self.cache.write_text(self.cache.read_text(encoding='utf-8').replace(
            'PULP_PROFILE:STRING=release\n', 'PULP_PROFILE:STRING=dev\n'), encoding='utf-8')
        self.assertEqual(self.inspect()['build_profile'], 'dev')

    def test_build_profile_reads_an_overridden_release_as_dev(self):
        # Control: release with the override flag OFF is still release.
        with self.cache.open('a', encoding='utf-8') as stream:
            stream.write('PULP_PROFILE:STRING=release\nPULP_PROFILE_OVERRIDDEN:INTERNAL=OFF\n')
        self.assertEqual(self.inspect()['build_profile'], 'release')

        self.cache.write_text(self.cache.read_text(encoding='utf-8').replace(
            'PULP_PROFILE_OVERRIDDEN:INTERNAL=OFF\n', 'PULP_PROFILE_OVERRIDDEN:INTERNAL=ON\n'), encoding='utf-8')
        self.assertEqual(self.inspect()['build_profile'], 'dev')

    def test_release_eligibility_rejected(self):
        for field, value in [('kind', 'release'), ('distribution_eligible', True)]:
            doc = self.inspect()
            doc[field] = value
            with self.assertRaisesRegex(tool.ProvenanceError, 'release eligibility'):
                tool.publish(self.prefix, doc)
        self.assertFalse((self.prefix / 'sdk-provenance.json').exists())


if __name__ == '__main__':
    unittest.main()
