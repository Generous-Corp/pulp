#!/usr/bin/env python3
"""Validate/adopt an existing Release SDK for local experiments, never distribution.

No compilation, release tags, or forge-dev profile claims. Check is read-only;
stamp exclusively creates a new marker and refuses to replace existing identity.
Archive comparison ignores only the symbol-index member's timestamp.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from sdk_provenance import ProvenanceError, parse_build_info, verify_build_info_text


# Explicit feature metadata only. Never serialize arbitrary cache values:
# checkout-specific cache entries may carry authentication material.
FEATURE_KEYS = (
    'PULP_ENABLE_GPU', 'PULP_HAS_SKIA', 'PULP_BUILD_WEBVIEW',
    'PULP_ENABLE_DESIGN_IMPORT', 'PULP_ENABLE_AUDIO_PROBES',
    'PULP_ENABLE_INSPECTOR', 'PULP_DEV_BRIDGE_EXEC', 'PULP_TRACING', 'PULP_HAS_VST3',
    'PULP_HAS_AUSDK', 'PULP_HAS_CLAP',
    'PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF',
    'PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER',
    'PULP_GPU_AUDIO_HAS_EXPERIMENTAL_SHARED_IO_CONVOLVER',
)

def require(value, message):
    if not value:
        raise ProvenanceError(message)


def bridge_exec_compiled_in(cache):
    """Whether the build carries the shell exec/execAsync JS bridge.

    A cache without PULP_DEV_BRIDGE_EXEC comes from a source tree that predates
    the option and compiled the bridge in unconditionally, so absence reads as
    present rather than as safe.
    """
    value = cache.get('PULP_DEV_BRIDGE_EXEC')
    if value is None:
        return True
    return value.strip().upper() in ('ON', 'TRUE', '1', 'YES', 'Y')


def digest(data):
    return hashlib.sha256(data).hexdigest()


def archive_identity(data):
    require(data.startswith(b'!<arch>\n'), 'not a regular ar archive')
    normalized = bytearray(data)
    offset, objects = 8, 0
    while offset < len(data):
        header = data[offset:offset + 60]
        require(len(header) == 60 and header[58:60] == b'`\n', 'invalid ar header')
        size = int(header[48:58].strip())
        require(size >= 0 and offset + 60 + size <= len(data), 'truncated ar member')
        name = header[:16].rstrip()
        if name.startswith(b'#1/'):
            length = int(name[3:])
            require(length <= size, 'invalid extended ar name')
            name = data[offset + 60:offset + 60 + length].rstrip(b'\0')
        if name in (b'/', b'/SYM64/', b'__.SYMDEF', b'__.SYMDEF SORTED',
                    b'__.SYMDEF_64', b'__.SYMDEF_64 SORTED'):
            normalized[offset + 16:offset + 28] = b' ' * 12
        elif name != b'//':
            objects += 1
        offset += 60 + size + size % 2
    require(offset == len(data) and objects > 0, 'empty or malformed archive')
    return digest(normalized)


def gpu_archive_path(root):
    """Return the platform's built or installed GPU archive.

    Unix SDKs use ``.a`` while MSVC exports the same static library as
    ``.lib``. Both are archive containers and are checked with the same
    identity normalization below.
    """
    for directory in ('core/gpu_audio', 'lib'):
        for stem in ('libpulp-gpu-audio', 'pulp-gpu-audio'):
            for suffix in ('.a', '.lib'):
                candidate = root / directory / (stem + suffix)
                if candidate.is_file():
                    return candidate
    raise FileNotFoundError(f'GPU archive not found under {root}')


def git(source, *args):
    return subprocess.check_output(['git', '-C', str(source), *args], text=True).strip()


def build_profile_of(cache):
    """The PULP_PROFILE the build was configured under.

    A cache without PULP_PROFILE comes from a source tree that predates the
    profile; nothing enforced a release option set there, so it is `dev`. A
    release profile with PULP_PROFILE_OVERRIDDEN=ON kept an enforced option on
    (PULP_PROFILE_ALLOW_OVERRIDE), so it is `dev` too.
    """
    value = cache.get('PULP_PROFILE')
    if value is None:
        return 'dev'
    overridden = cache.get('PULP_PROFILE_OVERRIDDEN', 'OFF').strip().upper()
    if overridden in ('ON', 'TRUE', '1', 'YES', 'Y'):
        return 'dev'
    return value.strip()


def platform_of(build):
    """Return the SDK platform the install's own source-install stamp names.

    `cmake --install` writes it from PulpStampSourceInstall.cmake, configured
    into the build directory with the target's OS and architecture list. The
    same two values are read here and normalized by the same rules, so a
    development marker names the platform exactly as the source-install marker
    it replaces did. Consumers check it against their own platform.
    """
    script = build / 'PulpStampSourceInstall.cmake'
    require(script.is_file(), 'build has no configured PulpStampSourceInstall.cmake')
    text = script.read_text(encoding='utf-8')
    values = dict(re.findall(r'^set\(_(os|arch_list) "([^"]*)"\)\s*$', text, re.M))
    require('os' in values and 'arch_list' in values,
            'PulpStampSourceInstall.cmake names no OS or architecture')
    archs = []
    for arch in values['arch_list'].split(';'):
        arch = arch.lower()
        if re.fullmatch('x86_64|amd64|x64', arch):
            arch = 'x64'
        elif re.fullmatch('aarch64|arm64', arch):
            arch = 'arm64'
        arch = re.sub('[^a-z0-9-]', '-', arch)
        if arch and arch not in archs:
            archs.append(arch)
    suffix = archs[0] if len(archs) == 1 else ('universal' if archs else 'unknown')
    platform = f"{values['os']}-{suffix}"
    require(re.fullmatch('(android|darwin|ios|linux|windows)-[a-z0-9-]+', platform),
            f'unrecognized SDK platform {platform!r}')
    return platform


def inspect(source, build, prefix, sha):
    source, build, prefix = (p.resolve(strict=True) for p in (source, build, prefix))
    require(re.fullmatch('(?:[0-9a-f]{64}|[0-9a-f]{40})', sha), 'expected exact source SHA')
    require(git(source, 'rev-parse', 'HEAD') == sha, 'source HEAD drift')
    require(not git(source, 'status', '--porcelain', '--untracked-files=no'), 'dirty source')
    cache_bytes = (build / 'CMakeCache.txt').read_bytes()
    # CMake writes CRLF on Windows. Normalize before parsing so path values do
    # not retain a trailing ``\r`` and fail the exact source/build identity
    # checks below. The raw cache bytes remain hashed unchanged for provenance.
    cache_text = cache_bytes.decode().replace('\r\n', '\n')
    cache = dict(re.findall(r'^([A-Za-z_][A-Za-z0-9_]*):[^=\n]+=(.*)$', cache_text, re.M))
    require(Path(cache['CMAKE_HOME_DIRECTORY']).resolve() == source, 'cache source mismatch')
    require(Path(cache['CMAKE_CACHEFILE_DIR']).resolve() == build, 'cache build mismatch')
    require(cache['CMAKE_BUILD_TYPE'] == 'Release', 'Release build required')
    generated = (build / 'core/runtime/generated/Release/pulp/runtime/build_info.hpp').read_bytes()
    installed = (prefix / 'include/pulp/runtime/build_info.hpp').read_bytes()
    require(generated == installed, 'installed/generated build header drift')
    info = parse_build_info(installed.decode())
    verify_build_info_text(installed.decode(), expected_version=info['kSdkVersion'],
                           expected_source_sha=sha)
    require((prefix / 'version.txt').read_text().strip() == info['kSdkVersion'],
            'installed version marker drift')
    require((prefix / 'sdk_build_type.txt').read_text().strip() == info['kBuildType'],
            'installed build type marker drift')
    require((build / 'PulpConfig.cmake').read_bytes() ==
            (prefix / 'lib/cmake/Pulp/PulpConfig.cmake').read_bytes(),
            'installed/generated package config drift')
    built_archive_path = gpu_archive_path(build)
    installed_archive_path = gpu_archive_path(prefix)
    built_archive = built_archive_path.read_bytes()
    installed_archive = installed_archive_path.read_bytes()
    require(archive_identity(built_archive) == archive_identity(installed_archive),
            'installed/build GPU archive drift')
    artifacts = {}
    installed_archive_name = installed_archive_path.relative_to(prefix).as_posix()
    for name in (installed_archive_name, 'include/pulp/runtime/build_info.hpp',
                 'lib/cmake/Pulp/PulpConfig.cmake', 'lib/cmake/Pulp/PulpTargets.cmake',
                 'version.txt', 'sdk_build_type.txt'):
        artifacts[name] = digest((prefix / name).read_bytes())
    require(git(source, 'rev-parse', 'HEAD') == sha and
            not git(source, 'status', '--porcelain', '--untracked-files=no'),
            'source changed during inspection')
    return {'schema': 'pulp.sdk-provenance.v1', 'kind': 'development',
            'profile': 'existing-build-experiment', 'distribution_eligible': False,
            'source_git_sha': sha, 'source_git_dirty': False,
            'platform': platform_of(build),
            'sdk_version': info['kSdkVersion'], 'build_type': 'Release',
            'scope': 'GPU archive identity and installed consumer metadata; not full SDK certification',
            'source_dir': str(source), 'build_dir': str(build),
            'cache_sha256': digest(cache_bytes),
            'cache_features': {k: cache[k] for k in FEATURE_KEYS if k in cache},
            'bridge_exec': bridge_exec_compiled_in(cache),
            'build_profile': build_profile_of(cache),
            'artifacts_sha256': artifacts,
            'build_gpu_archive_sha256': digest(built_archive),
            'gpu_archive_identity_sha256': archive_identity(built_archive)}


def publish(prefix, document):
    require(document.get('kind') == 'development' and
            document.get('distribution_eligible') is False,
            'release eligibility is forbidden')
    target = prefix / 'sdk-provenance.json'
    # Hard-link publication is atomic and cannot replace an existing identity.
    fd, temporary = tempfile.mkstemp(prefix='.development-provenance-', dir=prefix)
    try:
        with os.fdopen(fd, 'w') as stream:
            stream.write(json.dumps(document, indent=2, sort_keys=True) + '\n')
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(temporary, 0o644)
        os.link(temporary, target)
    finally:
        os.unlink(temporary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=['check', 'stamp'])
    for name in ('source-dir', 'build-dir', 'prefix'):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--source-sha', required=True)
    args = parser.parse_args()
    try:
        document = inspect(args.source_dir, args.build_dir, args.prefix, args.source_sha)
        if args.command == 'stamp':
            publish(args.prefix, document)
        print(json.dumps(document, indent=2, sort_keys=True))
    except (ProvenanceError, OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print(f'development SDK provenance: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
