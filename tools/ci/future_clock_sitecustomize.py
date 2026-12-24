"""Shift wall-clock APIs for the future-clock tools test canary."""

from __future__ import annotations

import datetime as _datetime
import os
import time as _time
import types

_OFFSET = float(os.environ.get("PULP_TEST_CLOCK_OFFSET_SECONDS", "0"))
_REAL_DATETIME = _datetime.datetime
_REAL_DATE = _datetime.date
_REAL_TIME = _time.time


def _shifted_timestamp() -> float:
    return _REAL_TIME() + _OFFSET


class ShiftedDateTime(_REAL_DATETIME):
    @classmethod
    def now(cls, tz=None):
        timestamp = _shifted_timestamp()
        if tz is None:
            return _REAL_DATETIME.fromtimestamp(timestamp)
        return _REAL_DATETIME.fromtimestamp(timestamp, tz)

    @classmethod
    def utcnow(cls):
        return _REAL_DATETIME.utcfromtimestamp(_shifted_timestamp())


class ShiftedDate(_REAL_DATE):
    @classmethod
    def today(cls):
        return ShiftedDateTime.now().date()


_datetime_proxy = types.ModuleType("datetime")
_datetime_proxy.__dict__.update(_datetime.__dict__)
_datetime_proxy.datetime = ShiftedDateTime
_datetime_proxy.date = ShiftedDate
import sys

sys.modules["datetime"] = _datetime_proxy
_time.time = _shifted_timestamp
_time.time_ns = lambda: int(_shifted_timestamp() * 1_000_000_000)
