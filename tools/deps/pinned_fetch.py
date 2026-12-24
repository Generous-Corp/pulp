"""Read one file at a pinned commit over HTTPS, from a local cache when possible.

A file at a full commit SHA never changes, so once read it is kept and later
reads need no network. A rate limit or server error (429, 5xx) is retried with
growing pauses inside one time budget. What still cannot be read raises
PinnedFetchError: the caller could not check, which is not a pass.
"""

from __future__ import annotations

import contextlib
import datetime
import email.utils
import hashlib
import http.client
import os
import re
import tempfile
import time
import urllib.error
import urllib.request
from collections.abc import Iterator
from pathlib import Path


CACHE_ENV = "PULP_PINNED_FILE_CACHE"
# One read, with every retry and pause, stays inside this many seconds.
TIME_BUDGET = 90.0
REQUEST_TIMEOUT = 30.0
PAUSES = (2.0, 4.0, 8.0, 16.0, 32.0)
COMMIT_RE = re.compile(r"[0-9a-f]{40}")

_failures: dict[str, PinnedFetchError] | None = None


class PinnedFetchError(RuntimeError):
    """The file was not read. `status` is the HTTP status, or None without a response."""

    def __init__(self, message: str, status: int | None = None) -> None:
        super().__init__(message)
        self.status = status


@contextlib.contextmanager
def failures_remembered() -> Iterator[None]:
    """Inside this block a URL that failed is not tried again.

    Two checks that read the same file then share one time budget.
    """
    global _failures
    previous, _failures = _failures, {}
    try:
        yield
    finally:
        _failures = previous


def cache_dir() -> Path:
    configured = os.environ.get(CACHE_ENV)
    if configured:
        return Path(configured).expanduser()
    base = os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache"
    return Path(base) / "pulp" / "pinned-files"


def cache_entry(url: str, commit: str) -> Path | None:
    """Where the file is kept: by commit, then by its URL (repository, commit, path)."""
    if not COMMIT_RE.fullmatch(commit):
        return None  # a branch or tag can move, so it is never kept
    return cache_dir() / commit / hashlib.sha256(url.encode("utf-8")).hexdigest()


def read_entry(entry: Path, sha256: str | None) -> bytes | None:
    """The kept bytes, or None when absent, damaged, or not the known digest."""
    try:
        recorded, _, data = entry.read_bytes().partition(b"\n")
    except OSError:
        return None
    actual = hashlib.sha256(data).hexdigest()
    if recorded != actual.encode("ascii") or (sha256 and sha256.lower() != actual):
        return None
    return data


def write_entry(entry: Path, data: bytes) -> None:
    """Keep the bytes behind their digest. An unwritable cache only costs a later read."""
    temporary = None
    try:
        entry.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=entry.parent, delete=False) as handle:
            temporary = handle.name
            handle.write(hashlib.sha256(data).hexdigest().encode("ascii") + b"\n" + data)
        os.replace(temporary, entry)
    except OSError:
        if temporary:
            with contextlib.suppress(OSError):
                os.unlink(temporary)


def retry_after(value: str | None) -> float:
    """Seconds a Retry-After header asks for (a number or an HTTP date), else 0."""
    if not value:
        return 0.0
    if value.strip().isdecimal():
        return float(value)
    try:
        when = email.utils.parsedate_to_datetime(value)
    except (TypeError, ValueError):
        return 0.0
    if when.tzinfo is None:
        when = when.replace(tzinfo=datetime.timezone.utc)
    return max(0.0, (when - datetime.datetime.now(datetime.timezone.utc)).total_seconds())


def download(url: str, context=None) -> bytes:
    started = time.monotonic()
    pauses = iter(PAUSES)
    tries = 0
    while True:
        tries += 1
        remaining = TIME_BUDGET - (time.monotonic() - started)
        try:
            with urllib.request.urlopen(url, timeout=max(1.0, min(REQUEST_TIMEOUT, remaining)),
                                        context=context) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            status, asked = error.code, retry_after(error.headers.get("Retry-After"))
            error.close()
        except (OSError, http.client.HTTPException) as error:
            raise PinnedFetchError(f"{url}: {error}") from error
        elapsed = time.monotonic() - started
        message = f"{url}: HTTP {status} after {tries} {'try' if tries == 1 else 'tries'} in {elapsed:.0f} s"
        if status != 429 and status < 500:
            raise PinnedFetchError(message, status)
        pause = next(pauses, None)
        if pause is None:
            raise PinnedFetchError(message, status)
        pause = max(pause, asked)
        if elapsed + pause >= TIME_BUDGET:
            raise PinnedFetchError(
                f"{message}; the next try was due in {pause:.0f} s, past the "
                f"{TIME_BUDGET:.0f} s limit", status)
        time.sleep(pause)


def fetch(url: str, commit: str, *, sha256: str | None = None, context=None) -> bytes:
    """The bytes at `url`, which must name a file at `commit`.

    `sha256`, when known, decides whether a kept copy may be used. Downloaded
    bytes are returned even when they do not match, so the caller can report
    the difference, but they are not kept.
    """
    entry = cache_entry(url, commit)
    if entry is not None:
        kept = read_entry(entry, sha256)
        if kept is not None:
            return kept
    if _failures is not None and url in _failures:
        raise _failures[url]
    try:
        data = download(url, context)
    except PinnedFetchError as error:
        if _failures is not None:
            _failures[url] = error
        raise
    if entry is not None and (not sha256 or hashlib.sha256(data).hexdigest() == sha256.lower()):
        write_entry(entry, data)
    return data
