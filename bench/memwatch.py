#!/usr/bin/env python3
"""Peak RSS of a child process on Windows, via PSAPI.

``GetProcessMemoryInfo`` fills ``PROCESS_MEMORY_COUNTERS``; ``PeakWorkingSetSize``
is the high-water mark of the process working set, i.e. its peak resident set.
The handle is taken from the ``subprocess.Popen`` object after the process has
been reaped: Windows keeps the process object (and its peak counters) alive as
long as a handle is open, which Popen does until it is closed.

On non-Windows platforms the function returns ``None`` and the harness simply
records no memory numbers.
"""

from __future__ import annotations

import ctypes
import os
import sys

if sys.platform == "win32":  # pragma: no branch - platform switch
    from ctypes import wintypes

    class _ProcessMemoryCounters(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    _get_process_memory_info = ctypes.WinDLL("psapi").GetProcessMemoryInfo
    _get_process_memory_info.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(_ProcessMemoryCounters),
        wintypes.DWORD,
    ]
    _get_process_memory_info.restype = wintypes.BOOL


def peak_rss_bytes(popen) -> int | None:
    """Peak working set of a finished ``subprocess.Popen``, in bytes."""
    if sys.platform != "win32":
        return None
    handle = getattr(popen, "_handle", None)
    if not handle:
        return None
    counters = _ProcessMemoryCounters()
    counters.cb = ctypes.sizeof(_ProcessMemoryCounters)
    if not _get_process_memory_info(
        ctypes.c_void_p(handle), ctypes.byref(counters), counters.cb
    ):
        return None
    return int(counters.PeakWorkingSetSize)


def peak_rss_mib(popen) -> float | None:
    value = peak_rss_bytes(popen)
    return None if value is None else value / (1024.0 * 1024.0)
