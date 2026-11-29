"""Exercise the installed SDK example through its file and process interface."""

from pathlib import Path
import subprocess
import sys
import tempfile

HEADER = "frame\toffset\tframe_bytes\tpayload_bytes\tsysex_id\n"
MAX_FRAME = 1024 * 1024
MAX_FRAMES = 65536


def run(binary, *arguments):
    return subprocess.run(
        [binary, *map(str, arguments)], capture_output=True, text=True, timeout=15
    )


def expect(result, code, output="", error=""):
    actual = (result.returncode, result.stdout, result.stderr)
    expected = (code, output, error)
    if actual != expected:
        raise AssertionError(f"expected {expected!r}, got {actual!r}")


def check(binary, directory):
    path = directory / "dump.syx"

    def inspect(data):
        path.write_bytes(data)
        before = path.read_bytes()
        result = run(binary, path)
        if path.read_bytes() != before:
            raise AssertionError("inspection changed input bytes")
        return result

    expect(
        inspect(bytes.fromhex("f0 41 01 f7 f0 00 20 33 01 f7 f0 7e 7f f7 f0 f7")),
        0,
        HEADER + "1\t0\t4\t2\t41\n2\t4\t6\t4\t002033\n3\t10\t4\t2\t7E\n4\t14\t2\t0\t-\n",
    )
    expect(inspect(b""), 1, error="offset 0: file contains no SysEx frames\n")
    expect(inspect(b"\x01"), 1, error="offset 0: expected SysEx start (F0)\n")
    expect(
        inspect(bytes.fromhex("f0 41 f7 f0 42")),
        1,
        error="offset 5: unexpected end of file inside SysEx frame\n",
    )
    for status in (0xF0, 0x90, 0xF8, 0xFF):
        expect(
            inspect(bytes((0xF0, 0x41, status, 0xF7))),
            1,
            error="offset 2: expected a 7-bit payload byte or SysEx end (F7)\n",
        )
    expect(inspect(bytes.fromhex("f0 41 f7 00")), 1, error="offset 3: expected SysEx start (F0)\n")
    expect(run(binary, directory), 1, error="input must be a readable regular file\n")
    expect(run(binary), 2, error="usage: pulp-sysex-inspect <dump.syx>\n")

    largest = b"\xf0\x41" + b"\x01" * (MAX_FRAME - 3) + b"\xf7"
    expect(inspect(largest), 0, HEADER + f"1\t0\t{MAX_FRAME}\t{MAX_FRAME - 2}\t41\n")
    expect(
        inspect(largest[:-1] + b"\x01\xf7"),
        1,
        error=f"offset {MAX_FRAME}: SysEx frame exceeds byte limit\n",
    )
    expected_frames = "".join(
        f"{index + 1}\t{index * 2}\t2\t0\t-\n" for index in range(MAX_FRAMES)
    )
    smallest = b"\xf0\xf7"
    expect(inspect(smallest * MAX_FRAMES), 0, HEADER + expected_frames)
    expect(
        inspect(smallest * (MAX_FRAMES + 1)),
        1,
        error=f"offset {2 * MAX_FRAMES}: too many SysEx frames\n",
    )
    largest_file = largest * 16
    expected_file = "".join(
        f"{index + 1}\t{index * MAX_FRAME}\t{MAX_FRAME}\t{MAX_FRAME - 2}\t41\n"
        for index in range(16)
    )
    expect(inspect(largest_file), 0, HEADER + expected_file)
    expect(
        inspect(largest_file + smallest),
        1,
        error=f"offset {len(largest_file)}: file exceeds byte limit\n",
    )


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(sys.argv[1], Path(directory))
