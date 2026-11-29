"""Exercise the installed SDK example through its file and process interface."""

from pathlib import Path
import os
import signal
import stat
import subprocess
import sys
import tempfile

HEADER = "frame\toffset\tframe_bytes\tpayload_bytes\tsysex_id\n"
COMPARE_HEADER = "frame\tstatus\tleft_offset\tright_offset\tfirst_differing_byte\n"
USAGE = (
    "usage: pulp-sysex-inspect <dump.syx>\n"
    "       pulp-sysex-inspect --compare <left.syx> <right.syx>\n"
    "       pulp-sysex-inspect --extract <dump.syx> <frame> <output.syx>\n"
)
PUBLISH_ERROR = "could not publish the extracted frame without replacing the destination\n"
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


def expect_with_closed_stderr(binary, *arguments, code, setup_child=None):
    def child_setup():
        signal.signal(signal.SIGPIPE, signal.SIG_DFL)
        if setup_child is not None:
            setup_child()

    read_end, write_end = os.pipe()
    os.close(read_end)
    try:
        result = subprocess.run(
            [binary, *map(str, arguments)], stdout=subprocess.PIPE, stderr=write_end,
            text=True, timeout=15, preexec_fn=child_setup,
        )
        expect(result, code, error=None)
    finally:
        os.close(write_end)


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
    expect(run(binary), 2, error=USAGE)
    expect(run(binary, "--compare"), 2, error=USAGE)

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


def check_compare(binary, directory):
    left = directory / "left bank.syx"
    right = directory / "right bank.syx"
    first = bytes.fromhex("f0 41 02 f7")
    second = bytes.fromhex("f0 00 20 33 00 7f f7")
    changed = bytes.fromhex("f0 00 20 33 01 f7")
    third = bytes.fromhex("f0 7e f7")

    original = first + second + third
    alternate = first + changed
    left.write_bytes(original)
    right.write_bytes(original)
    expect(run(binary, "--compare", left, right), 0, COMPARE_HEADER)
    right.write_bytes(alternate)
    expect(
        run(binary, "--compare", left, right),
        3,
        COMPARE_HEADER + "2\tchanged\t4\t4\t4\n3\tleft-only\t11\t-\t-\n",
    )
    expect(
        run(binary, "--compare", right, left),
        3,
        COMPARE_HEADER + "2\tchanged\t4\t4\t4\n3\tright-only\t-\t11\t-\n",
    )
    right.write_bytes(first + changed + third)
    expect(
        run(binary, "--compare", left, right),
        3,
        COMPARE_HEADER + "2\tchanged\t4\t4\t4\n",
    )
    right.write_bytes(first + changed + bytes.fromhex("f0 7d f7"))
    expect(
        run(binary, "--compare", left, right),
        3,
        COMPARE_HEADER + "2\tchanged\t4\t4\t4\n3\tchanged\t11\t10\t1\n",
    )
    right.write_bytes(first + second + b"\xf0\x41")
    expect(
        run(binary, "--compare", left, right),
        1,
        error="right: offset 13: unexpected end of file inside SysEx frame\n",
    )
    expect(
        run(binary, "--compare", right, left),
        1,
        error="left: offset 13: unexpected end of file inside SysEx frame\n",
    )
    if left.read_bytes() != original:
        raise AssertionError("comparison changed the input")


def check_extract(binary, directory):
    source = directory / "extract input.syx"
    destination = directory / "new patch.syx"
    frame = bytes.fromhex("f0 00 20 33 00 0a 0d 7f f7")
    source_bytes = bytes.fromhex("f0 41 04 f7") + frame + bytes.fromhex("f0 7e f7")
    source.write_bytes(source_bytes)

    for operands in ((), (source,), (source, 1)):
        expect(run(binary, "--extract", *operands), 2, error=USAGE)
        if os.name == "posix":
            expect_with_closed_stderr(binary, "--extract", *operands, code=2)

    for bad_number in ("0", "-1", "1x", "1 ", "9" * 40):
        expect(
            run(binary, "--extract", source, bad_number, destination),
            2,
            error="frame must be a positive decimal number\n",
        )
    expect(
        run(binary, "--extract", source, 4, destination),
        1,
        error="frame 4 is outside the dump (3 frames)\n",
    )
    if destination.exists():
        raise AssertionError("invalid frame request created output")

    if sys.platform == "win32":
        expect(
            run(binary, "--extract", source, 2, destination),
            1,
            error="frame extraction requires a POSIX filesystem and is unavailable on Windows\n",
        )
        if destination.exists():
            raise AssertionError("unsupported extraction created output")
        return

    if not (sys.platform == "darwin" or sys.platform.startswith("linux")):
        expect(
            run(binary, "--extract", source, 2, destination),
            1,
            error="extraction requires a destination whose permissions can be verified, "
                  "which this platform cannot do\n",
        )
        if destination.exists():
            raise AssertionError("unsupported extraction created output")
        return

    shared = directory / "shared"
    shared.mkdir()
    shared.chmod(0o777)
    expect(
        run(binary, "--extract", source, 2, shared / "refused.syx"),
        1,
        error="extraction requires a destination directory owned and writable only by you\n",
    )
    if list(shared.iterdir()):
        raise AssertionError("extraction created files in a shared destination directory")

    def permissive_umask():
        os.umask(0)

    result = subprocess.run(
        [binary, "--extract", str(source), "2", str(destination)],
        capture_output=True, text=True, timeout=15, preexec_fn=permissive_umask,
    )
    expect(result, 0)
    if stat.S_IMODE(destination.stat().st_mode) != 0o600:
        raise AssertionError("a permissive umask exposed the staged file")
    if destination.read_bytes() != frame:
        raise AssertionError("selected frame changed")
    expect(run(binary, destination), 0, HEADER + "1\t0\t9\t7\t002033\n")
    expect(run(binary, "--extract", source, 1, destination), 1, error=PUBLISH_ERROR)
    expect(run(binary, "--extract", source, 1, source), 1, error=PUBLISH_ERROR)
    if destination.read_bytes() != frame or source.read_bytes() != source_bytes:
        raise AssertionError("extraction replaced an existing file")

    late_failure = directory / "late failure.syx"
    late_failure.write_bytes(source_bytes + b"\xf0\x41")
    unused = directory / "must not appear.syx"
    expect(
        run(binary, "--extract", late_failure, 1, unused),
        1,
        error="offset 18: unexpected end of file inside SysEx frame\n",
    )
    if unused.exists():
        raise AssertionError("late corruption left an extracted frame")

    alias = directory / "linked destination.syx"
    alias.symlink_to(unused)
    expect(run(binary, "--extract", source, 1, alias), 1, error=PUBLISH_ERROR)
    if not alias.is_symlink() or unused.exists():
        raise AssertionError("extraction followed or replaced a dangling symlink")

    processes = [
        subprocess.Popen(
            [binary, "--extract", str(source), str(ordinal), str(unused)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        for ordinal in (1, 2)
    ]
    outcomes = [(process, process.communicate(timeout=15)) for process in processes]
    if sorted(process.returncode for process, _ in outcomes) != [0, 1]:
        raise AssertionError("exactly one extraction must claim the destination")
    for index, (process, (output, error)) in enumerate(outcomes):
        expected = ("", "") if process.returncode == 0 else ("", PUBLISH_ERROR)
        if (output, error) != expected:
            raise AssertionError(f"unexpected concurrent extraction output: {(output, error)!r}")
        if process.returncode == 0:
            expected_bytes = source_bytes[:4] if index == 0 else frame
            if unused.read_bytes() != expected_bytes:
                raise AssertionError("the unsuccessful extraction changed the winner's file")
    unused.unlink()

    if hasattr(signal, "SIGXFSZ"):
        import resource

        def limit_file_size():
            signal.signal(signal.SIGXFSZ, signal.SIG_DFL)
            resource.setrlimit(resource.RLIMIT_FSIZE, (1, 1))

        result = subprocess.run(
            [binary, "--extract", str(source), "2", str(unused)],
            capture_output=True, text=True, timeout=15, preexec_fn=limit_file_size,
        )
        expect(result, 1, error="could not write the extracted frame\n")
        if unused.exists():
            raise AssertionError("failed write left a partial destination")

        expect_with_closed_stderr(
            binary, "--extract", source, 2, unused, code=1, setup_child=limit_file_size
        )
        if unused.exists():
            raise AssertionError("failed write with closed stderr left a partial destination")

    if any(directory.glob(".pulp-sysex-*")):
        raise AssertionError("extraction left a staging file")


def check_parent_acl(binary, directory):
    source = directory / "acl input.syx"
    source.write_bytes(bytes.fromhex("f0 41 01 f7"))
    parent = directory / "acl destination"
    parent.mkdir(mode=0o700)
    destination = parent / "output.syx"

    for entry in ("everyone allow write,file_inherit,only_inherit", "everyone allow add_file"):
        subprocess.run(["chmod", "+a", entry, parent], check=True)
        try:
            if stat.S_IMODE(parent.stat().st_mode) != 0o700:
                raise AssertionError("ACL fixture changed permission bits")
            expect(
                run(binary, "--extract", source, 1, destination),
                1,
                error="extraction cannot safely stage files under the destination directory ACL\n",
            )
            if list(parent.iterdir()):
                raise AssertionError("extraction wrote files under an unsafe destination ACL")
        finally:
            subprocess.run(["chmod", "-N", parent], check=True)

    subprocess.run(["chmod", "+a", "everyone allow read", parent], check=True)
    try:
        expect(run(binary, "--extract", source, 1, destination), 0)
        if destination.read_bytes() != source.read_bytes():
            raise AssertionError("an unrelated directory read permission changed the output")
    finally:
        subprocess.run(["chmod", "-N", parent], check=True)

    destination.unlink()
    expect(run(binary, "--extract", source, 1, destination), 0)
    if destination.read_bytes() != source.read_bytes():
        raise AssertionError("extraction changed the frame in a directory without an ACL")


def check_refused_filesystem(binary, directory, volume, diagnostic):
    source = directory / "ownership input.syx"
    source.write_bytes(bytes.fromhex("f0 41 01 f7"))
    with tempfile.TemporaryDirectory(dir=volume) as temporary:
        parent = Path(temporary)
        expect(
            run(binary, "--extract", source, 1, parent / "output.syx"),
            1,
            error=diagnostic + "\n",
        )
        if list(parent.iterdir()):
            raise AssertionError("extraction wrote files on a refused volume")


def check_cleanup_failure(binary, directory):
    source = directory / "cleanup input.syx"
    source.write_bytes(bytes.fromhex("f0 41 01 f7"))
    parent = directory / "deny delete"
    parent.mkdir()
    destination = parent / "published.syx"

    # Deny deletion of directory entries while allowing the hard-link commit.
    subprocess.run(["chmod", "+a", "everyone deny delete_child", parent], check=True)
    try:
        published = run(binary, "--extract", source, 1, destination)
        stages = list(parent.glob(".pulp-sysex-*"))
        if len(stages) != 1 or destination.read_bytes() != source.read_bytes():
            raise AssertionError("cleanup error discarded or corrupted the committed output")
        expect(
            published, 4,
            error=f"output was published. Could not remove staging file {stages[0].name}\n",
        )

        unpublished = run(binary, "--extract", source, 1, destination)
        remaining = set(parent.glob(".pulp-sysex-*")) - set(stages)
        if len(remaining) != 1 or destination.read_bytes() != source.read_bytes():
            raise AssertionError("unpublished extraction replaced the existing output")
        expect(
            unpublished, 1,
            error=PUBLISH_ERROR
            + f"output was not published. Could not remove staging file {remaining.pop().name}\n",
        )

        closed_stderr_destination = parent / "published with closed stderr.syx"
        expect_with_closed_stderr(binary, "--extract", source, 1, closed_stderr_destination, code=4)
        if closed_stderr_destination.read_bytes() != source.read_bytes():
            raise AssertionError("a closed stderr reader changed the committed bytes")
    finally:
        subprocess.run(["chmod", "-N", parent], check=True)


if __name__ == "__main__":
    # Extraction accepts only local filesystems it can verify; overlayfs often backs /tmp in
    # containers, so extraction tests prefer tmpfs on Linux. Large inspection fixtures stay
    # in the normal temporary directory.
    base = os.environ.get("PULP_SYSEX_TEST_DIR")
    if not base and sys.platform.startswith("linux") and os.access("/dev/shm", os.W_OK | os.X_OK):
        base = "/dev/shm"
    with tempfile.TemporaryDirectory() as directory, \
            tempfile.TemporaryDirectory(dir=base) as extract_directory:
        path = Path(directory)
        extract_path = Path(extract_directory)
        check(sys.argv[1], path)
        check_compare(sys.argv[1], path)
        check_extract(sys.argv[1], extract_path)
        if sys.platform == "darwin":
            check_parent_acl(sys.argv[1], extract_path)
            check_cleanup_failure(sys.argv[1], extract_path)
            volume = os.environ.get("PULP_SYSEX_TEST_NOOWNERS_DIR")
            if volume:
                check_refused_filesystem(
                    sys.argv[1], path, volume,
                    "extraction requires a destination filesystem that enforces ownership",
                )
            volume = os.environ.get("PULP_SYSEX_TEST_HFS_DIR")
            if volume:
                check_refused_filesystem(
                    sys.argv[1], path, volume,
                    "extraction requires a destination outside HFS volumes",
                )
        elif sys.platform.startswith("linux"):
            volume = os.environ.get("PULP_SYSEX_TEST_REMOTE_DIR")
            if volume:
                check_refused_filesystem(
                    sys.argv[1], path, volume,
                    "extraction requires a destination on a local ext4, xfs, btrfs or tmpfs "
                    "filesystem whose permissions can be verified",
                )
