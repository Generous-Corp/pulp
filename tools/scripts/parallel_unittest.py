"""Run one unittest file as several processes, with the same cases and verdict.

For files whose cases each build their own temporary repository and spend their
time waiting on git or lsof. `python3 test_x.py` splits the file; naming a case
or passing any other argument runs unittest as usual:

    if __name__ == "__main__":
        parallel_unittest.main(__file__)
"""

from __future__ import annotations

import concurrent.futures
import re
import subprocess
import sys
import unittest

WORKERS = 4


def case_ids(suite: unittest.TestSuite) -> list[str]:
    """Every case as `Class.test`, in the order unittest would run them."""
    ids: list[str] = []
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            ids += case_ids(item)
        else:
            ids.append(item.id().split(".", 1)[1])
    return ids


def ran_count(output: str) -> int:
    """How many cases a worker says it ran; -1 when it never got that far."""
    found = re.findall(r"^Ran (\d+) tests? in ", output, re.M)
    return int(found[-1]) if found else -1


def run(path: str, ids: list[str], workers: int = WORKERS) -> int:
    """0 only when every worker passed and ran exactly the cases it was given."""
    shares = [ids[i::workers] for i in range(workers) if ids[i::workers]]
    if not shares:
        print(f"{path}: no test cases found", file=sys.stderr)
        return 1

    def share(names: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, path, *names], text=True, check=False,
                              encoding="utf-8", errors="replace",
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    with concurrent.futures.ThreadPoolExecutor(max_workers=len(shares)) as pool:
        results = list(pool.map(share, shares))
    failed = False
    for names, result in zip(shares, results):
        sys.stderr.write(result.stdout)
        ran = ran_count(result.stdout)
        if result.returncode != 0 or ran != len(names):
            failed = True
            print(f"worker exited {result.returncode} and ran {ran} of {len(names)} cases",
                  file=sys.stderr)
    print(f"{len(ids)} cases in {len(shares)} processes: {'FAILED' if failed else 'OK'}",
          file=sys.stderr)
    return 1 if failed else 0


def main(path: str) -> None:
    if len(sys.argv) > 1:
        unittest.main(verbosity=2)
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules["__main__"])
    raise SystemExit(run(path, case_ids(suite)))
