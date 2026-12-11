"""Deterministic Apple driver transport for closure fixtures, never export code."""
import json
import runpy
import subprocess
import sys
from pathlib import Path
from unittest.mock import patch

PULP_APPLE_FLAGS = ('-Werror=reorder-init-list -Werror=initializer-overrides '
                    '-Wno-gnu-zero-variadic-macro-arguments -ffp-contract=on')
_REAL_RUN = subprocess.run


def make_sdk(path, canonical=None):
    """An SDK directory whose own settings name it, as Apple's SDKs do."""
    path = Path(path)
    path.mkdir(parents=True, exist_ok=True)
    name = path.name.lower().removesuffix('.sdk')
    (path / 'SDKSettings.json').write_text(json.dumps({'CanonicalName': canonical or name}), encoding='utf-8')
    return path


def fixture_driver(command, **kwargs):
    if command[:2] != ['/usr/bin/clang++', '-###']:
        return _REAL_RUN(command, **kwargs)
    assert command[-4:] == ['-x', 'c++', '-c', '/dev/null']
    args = command[2:-4]
    root = args[args.index('-isysroot') + 1] if '-isysroot' in args else next(
        arg[len('-isysroot'):] for arg in args if arg.startswith('-isysroot'))
    suffix = '-simulator' if Path(root).name.lower().startswith('iphonesimulator') else ''
    frontend = ['/fixture/clang', '-cc1', '-triple', 'arm64-apple-ios16.0' + suffix,
                '-isysroot', root]
    output = 'Apple clang version 17.0.0\n' + ' '.join(map(json.dumps, frontend))
    return subprocess.CompletedProcess(command, 0, '', output)


if __name__ == '__main__':
    sys.argv = sys.argv[1:]
    if sys.argv[0] == '-I':
        sys.argv.pop(0)
    with patch('subprocess.run', side_effect=fixture_driver):
        if sys.argv[0] == '-':
            exec(compile(sys.stdin.read(), '<fixture-stdin>', 'exec'), {'__name__': '__main__'})
        else:
            runpy.run_path(sys.argv[0], run_name='__main__')
