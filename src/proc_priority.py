"""Process priority and timer resolution for indexing (standard library only)."""

from __future__ import annotations

import os
import sys
from typing import Any

BELOW_NORMAL_PRIORITY_CLASS = 0x4000
_posix_lowered = False


def _kernel32() -> Any:
    import ctypes
    from ctypes import wintypes

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # own instance: argtypes are per WinDLL object
    k32.GetCurrentProcess.restype = wintypes.HANDLE
    k32.GetCurrentProcess.argtypes = []
    k32.SetPriorityClass.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    k32.SetPriorityClass.restype = wintypes.BOOL
    k32.GetPriorityClass.argtypes = [wintypes.HANDLE]
    k32.GetPriorityClass.restype = wintypes.DWORD
    return k32


def current_priority_class() -> int:
    """Windows priority class of this process (0 elsewhere or if unknown)."""
    if sys.platform != "win32":
        return 0
    try:
        k32 = _kernel32()
        return int(k32.GetPriorityClass(k32.GetCurrentProcess()))
    except Exception:
        return 0


def lower_process_priority() -> bool:
    """Run this process below normal, so indexing yields to the DAW and the desktop.

    Without argtypes ctypes passes GetCurrentProcess()'s pseudo-handle (-1) as a 32-bit int, and
    SetPriorityClass fails silently on 64-bit Windows: the class is read back, never assumed.
    """
    global _posix_lowered
    try:
        if sys.platform == "win32":
            k32 = _kernel32()
            k32.SetPriorityClass(k32.GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS)
            return current_priority_class() == BELOW_NORMAL_PRIORITY_CLASS
        if not _posix_lowered:
            os.nice(5)
            _posix_lowered = True
        return True
    except Exception:
        return False


def keep_timer_resolution() -> bool:
    """Windows 11: keep the fine system timer in a process without a visible window.

    Windows gives such a process the 15.6 ms timer whatever it asks for. Serum 1 sleeps about 160
    times (1 ms each) while it loads a preset: 0.4 s became 2.6 s, before every note. This turns
    that off for this process only and asks for the finest timer. The sound does not change.
    """
    if sys.platform != "win32":
        return False
    try:
        import ctypes
        from ctypes import wintypes

        class _PowerThrottling(ctypes.Structure):
            _fields_ = [("Version", wintypes.ULONG), ("ControlMask", wintypes.ULONG), ("StateMask", wintypes.ULONG)]

        k32 = _kernel32()
        ok = False
        try:  # Windows 11 (fails on Windows 10, which does not have this throttling)
            k32.SetProcessInformation.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
            k32.SetProcessInformation.restype = wintypes.BOOL
            state = _PowerThrottling(1, 0x4, 0)  # IGNORE_TIMER_RESOLUTION off
            ok = bool(k32.SetProcessInformation(k32.GetCurrentProcess(), 4, ctypes.byref(state), ctypes.sizeof(state)))
        except AttributeError:
            pass
        ctypes.WinDLL("winmm").timeBeginPeriod(1)
        try:  # 0.5 ms where the hardware has it: another ~15 % off Serum 1's preset load
            current = wintypes.ULONG()
            ctypes.WinDLL("ntdll").NtSetTimerResolution(wintypes.ULONG(5000), ctypes.c_ubyte(1), ctypes.byref(current))
        except Exception:
            pass
        return ok
    except Exception:
        return False


def process_memory_bytes(pid: int) -> int:
    """RAM another process of this user holds right now (0 if unknown or gone)."""
    if pid <= 0:
        return 0
    try:
        if sys.platform == "win32":
            import ctypes
            from ctypes import wintypes

            k32 = _kernel32()
            k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            k32.OpenProcess.restype = wintypes.HANDLE
            k32.CloseHandle.argtypes = [wintypes.HANDLE]
            k32.K32GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
            k32.K32GetProcessMemoryInfo.restype = wintypes.BOOL
            handle = k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
            if not handle:
                return 0
            try:
                # PROCESS_MEMORY_COUNTERS: two DWORDs, then SIZE_Ts (peak working set, working set, ...)
                buf = (ctypes.c_size_t * 16)()
                size = 8 + 8 * ctypes.sizeof(ctypes.c_size_t)
                ctypes.cast(buf, ctypes.POINTER(wintypes.DWORD))[0] = size
                if not k32.K32GetProcessMemoryInfo(handle, buf, size):
                    return 0
                first = 8 // ctypes.sizeof(ctypes.c_size_t)
                return int(buf[first + 1])
            finally:
                k32.CloseHandle(handle)
        if sys.platform.startswith("linux"):
            with open(f"/proc/{int(pid)}/statm", encoding="ascii") as fh:
                return int(fh.read().split()[1]) * int(os.sysconf("SC_PAGE_SIZE"))
    except Exception:
        pass
    return 0
