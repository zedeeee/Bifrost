# -*- coding: utf-8 -*-
# Copyright (c) 2026 zedeeee
# SPDX-License-Identifier: Apache-2.0
"""
Bifrost Python x64 Binding (ctypes + optional pywin32).
Acquires isolated per-instance IDispatch proxies across Windows STA apartment boundaries.

pywin32 (pythoncom/win32com) is only required when a successful IDispatch* actually
needs to be wrapped into a Python COM proxy; importing this module and exercising
error/lifecycle paths works without pywin32 installed.
"""

import ctypes
from ctypes import wintypes
import os
import struct

BIFROST_SPEC_SIGNATURE = 0x0054534F52464942  # b"BIFROST\0" little-endian
BIFROST_FLAG_NONE = 0x00000000
BIFROST_FLAG_BORROWED_PTR = 0x00000001
BIFROST_FLAG_ADDREFED_PTR = 0x00000002
BIFROST_FLAG_ALLOW_LOW_IL = 0x00000004

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.GetProcessTimes.argtypes = [
    wintypes.HANDLE,
    ctypes.POINTER(wintypes.FILETIME),
    ctypes.POINTER(wintypes.FILETIME),
    ctypes.POINTER(wintypes.FILETIME),
    ctypes.POINTER(wintypes.FILETIME),
]
kernel32.GetProcessTimes.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CloseHandle.restype = wintypes.BOOL
kernel32.GetTickCount64.argtypes = []
kernel32.GetTickCount64.restype = ctypes.c_uint64

user32 = ctypes.WinDLL("user32", use_last_error=True)
user32.IsWindow.argtypes = [wintypes.HWND]
user32.IsWindow.restype = wintypes.BOOL
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD


class BifrostTargetSpec(ctypes.Structure):
    _fields_ = [
        ("signature", ctypes.c_uint64),
        ("structSize", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
        ("moduleName", ctypes.c_wchar_p),
        ("factorySymbol", ctypes.c_char_p),
    ]


def _release_raw_iunknown(ptr_val: int) -> int:
    """Call IUnknown::Release() (vtable index 2) on a raw COM interface pointer."""
    vtable = ctypes.cast(ptr_val, ctypes.POINTER(ctypes.c_void_p))[0]
    release_addr = ctypes.cast(vtable, ctypes.POINTER(ctypes.c_void_p))[2]
    release_fn = ctypes.WINFUNCTYPE(wintypes.ULONG, ctypes.c_void_p)(release_addr)
    return int(release_fn(ptr_val))


class BifrostBridge:
    """Thin x64 ctypes wrapper around Bifrost64.dll with AHK-identical caching."""

    def __init__(
        self,
        module_name: str,
        factory_symbol: str,
        flags: int = BIFROST_FLAG_BORROWED_PTR,
        dll_path: str | None = None,
        timeout_ms: int = 1500,
        cooldown_ms: int = 2000,
    ):
        if struct.calcsize("P") != 8:
            raise RuntimeError("Bifrost64.dll requires 64-bit Python")

        if dll_path is None:
            dll_path = os.path.abspath(
                os.path.join(os.path.dirname(__file__), "..", "..", "build", "Bifrost64.dll")
            )
        if not os.path.isfile(dll_path):
            raise FileNotFoundError(f"Bifrost64.dll not found: {dll_path}")

        self._dll = ctypes.WinDLL(dll_path)
        self._dll.Bifrost_ConnectByHwnd.argtypes = [
            wintypes.HWND,
            ctypes.POINTER(BifrostTargetSpec),
            wintypes.DWORD,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        self._dll.Bifrost_ConnectByHwnd.restype = ctypes.c_long

        self._dll.Bifrost_ConnectByPid.argtypes = [
            wintypes.DWORD,
            ctypes.POINTER(BifrostTargetSpec),
            wintypes.DWORD,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        self._dll.Bifrost_ConnectByPid.restype = ctypes.c_long

        self._dll.Bifrost_ProbeRefCountByPid.argtypes = [
            wintypes.DWORD,
            ctypes.POINTER(BifrostTargetSpec),
            wintypes.DWORD,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_uint32),
        ]
        self._dll.Bifrost_ProbeRefCountByPid.restype = ctypes.c_long

        self._dll.Bifrost_GetLastErrorMsg.argtypes = [ctypes.c_wchar_p, ctypes.c_int]
        self._dll.Bifrost_GetLastErrorMsg.restype = None

        self._module_name = module_name
        self._factory_symbol = factory_symbol.encode("ascii")
        self._spec = BifrostTargetSpec(
            signature=BIFROST_SPEC_SIGNATURE,
            structSize=ctypes.sizeof(BifrostTargetSpec),
            flags=flags,
            moduleName=self._module_name,
            factorySymbol=self._factory_symbol,
        )

        self.default_timeout_ms = timeout_ms if timeout_ms > 0 else 1500
        self.fail_cooldown_ms = cooldown_ms if cooldown_ms >= 0 else 2000
        self.last_hr = 0
        self._last_err_text = ""
        self._cache: dict[int, dict] = {}
        self._fail_until: dict[int, dict] = {}
        self._last_err_by_pid: dict[int, dict] = {}

    @staticmethod
    def get_process_creation_time(pid: int) -> int:
        """Return process creation FILETIME as a 64-bit int, or 0 if unavailable/exited."""
        if pid <= 0:
            return 0
        h_proc = kernel32.OpenProcess(0x1000, False, pid)
        if not h_proc:
            return 0
        ft_create = wintypes.FILETIME()
        ft_exit = wintypes.FILETIME()
        ft_kernel = wintypes.FILETIME()
        ft_user = wintypes.FILETIME()
        try:
            ok = kernel32.GetProcessTimes(
                h_proc,
                ctypes.byref(ft_create),
                ctypes.byref(ft_exit),
                ctypes.byref(ft_kernel),
                ctypes.byref(ft_user),
            )
        finally:
            kernel32.CloseHandle(h_proc)
        if not ok:
            return 0
        if ft_exit.dwLowDateTime != 0 or ft_exit.dwHighDateTime != 0:
            return 0
        return (ft_create.dwHighDateTime << 32) | ft_create.dwLowDateTime

    @staticmethod
    def _now64() -> int:
        return int(kernel32.GetTickCount64())

    def _read_dll_last_error(self) -> str:
        buf = ctypes.create_unicode_buffer(512)
        self._dll.Bifrost_GetLastErrorMsg(buf, 512)
        return buf.value

    def get_last_error(self, pid: int = 0) -> str:
        if pid > 0:
            entry = self._last_err_by_pid.get(pid)
            return entry["err"] if entry else ""
        return self._last_err_text if self._last_err_text != "" else self._read_dll_last_error()

    def get_last_hr(self, pid: int = 0) -> int:
        if pid > 0:
            entry = self._last_err_by_pid.get(pid)
            return entry["hr"] if entry else 0
        return self.last_hr

    def invalidate_pid(self, pid: int, clear_cooldown: bool = True) -> bool:
        removed = False
        if pid in self._cache:
            del self._cache[pid]
            removed = True
        if clear_cooldown:
            if pid in self._fail_until:
                del self._fail_until[pid]
                removed = True
            if pid in self._last_err_by_pid:
                del self._last_err_by_pid[pid]
                removed = True
        return removed

    def clear_dead(self) -> None:
        ctime_map: dict[int, int] = {}

        def _ctime(pid: int) -> int:
            if pid not in ctime_map:
                ctime_map[pid] = self.get_process_creation_time(pid)
            return ctime_map[pid]

        dead_cache = []
        for pid, entry in list(self._cache.items()):
            ctime = _ctime(pid)
            if not ctime or ctime != entry["ctime"]:
                dead_cache.append(pid)
        for pid in dead_cache:
            self._cache.pop(pid, None)

        now = self._now64()
        dead_fail = []
        for pid, entry in list(self._fail_until.items()):
            ctime = _ctime(pid)
            if not ctime or (entry["ctime"] and ctime != entry["ctime"]) or now >= entry["until"]:
                dead_fail.append(pid)
        for pid in dead_fail:
            self._fail_until.pop(pid, None)

        dead_err = []
        for pid, entry in list(self._last_err_by_pid.items()):
            ctime = _ctime(pid)
            if not ctime or (entry["ctime"] and ctime != entry["ctime"]):
                dead_err.append(pid)
        for pid in dead_err:
            self._last_err_by_pid.pop(pid, None)

    def evict_dead(self) -> None:
        self.clear_dead()

    def close(self) -> None:
        self._cache.clear()
        self._fail_until.clear()
        self._last_err_by_pid.clear()
        self.last_hr = 0
        self._last_err_text = ""

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    def _in_cooldown(self, pid: int, ctime: int = 0) -> bool:
        entry = self._fail_until.get(pid)
        if entry is None:
            return False
        if not ctime or (entry["ctime"] and entry["ctime"] != ctime):
            self._fail_until.pop(pid, None)
            self._last_err_by_pid.pop(pid, None)
            return False
        if self._now64() < entry["until"]:
            self.last_hr = entry["hr"]
            self._last_err_text = entry["err"]
            self._last_err_by_pid[pid] = {
                "hr": entry["hr"],
                "err": entry["err"],
                "ctime": entry["ctime"],
            }
            return True
        self._fail_until.pop(pid, None)
        return False

    def _wrap_dispatch_ptr(self, ptr_val: int):
        try:
            import pythoncom
            import win32com.client
        except ImportError as exc:
            raise ImportError(
                "pywin32 (pythoncom/win32com) is required to wrap IDispatch proxies"
            ) from exc
        try:
            # pythoncom.ObjectFromAddress calls QueryInterface (+1 ref); release the raw marshal ref.
            disp = pythoncom.ObjectFromAddress(ptr_val, pythoncom.IID_IDispatch)
            return win32com.client.Dispatch(disp)
        finally:
            _release_raw_iunknown(ptr_val)

    def probe_refcount(self, pid: int, timeout_ms: int | None = None) -> tuple[int, int, int, int]:
        if pid <= 0:
            self.last_hr = 0x80070057
            self._last_err_text = "Invalid PID"
            raise OSError(
                f"Bifrost_ProbeRefCountByPid({pid}) failed hr=0x{0x80070057:08X}: Invalid PID"
            )
        t_ms = self.default_timeout_ms if timeout_ms is None else timeout_ms
        r1, r2, r3, r4 = ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32()
        hr = self._dll.Bifrost_ProbeRefCountByPid(
            pid,
            ctypes.byref(self._spec),
            t_ms,
            ctypes.byref(r1),
            ctypes.byref(r2),
            ctypes.byref(r3),
            ctypes.byref(r4),
        )
        if hr < 0:
            hr_u = hr & 0xFFFFFFFF
            err = self._read_dll_last_error()
            self.last_hr = hr_u
            self._last_err_text = err
            self._last_err_by_pid[pid] = {
                "hr": hr_u,
                "err": err,
                "ctime": self.get_process_creation_time(pid),
            }
            raise OSError(f"Bifrost_ProbeRefCountByPid({pid}) failed hr=0x{hr_u:08X}: {err}")
        self.last_hr = 0
        self._last_err_text = ""
        self._last_err_by_pid.pop(pid, None)
        return (r1.value, r2.value, r3.value, r4.value)

    def _connect_and_cache(
        self,
        pid: int,
        fn,
        arg_val: int,
        timeout_ms: int | None,
        verify_hwnd: int = 0,
    ):
        ctime = self.get_process_creation_time(pid)
        if not ctime:
            self._cache.pop(pid, None)
            self._fail_until.pop(pid, None)
            self.last_hr = 0x80070006
            self._last_err_text = "Target process is not alive"
            self._last_err_by_pid[pid] = {
                "hr": 0x80070006,
                "err": self._last_err_text,
                "ctime": 0,
            }
            return None

        if pid in self._cache:
            entry = self._cache[pid]
            if entry["ctime"] == ctime:
                self.last_hr = 0
                self._last_err_text = ""
                self._last_err_by_pid.pop(pid, None)
                return entry["proxy"]
            del self._cache[pid]

        if self._in_cooldown(pid, ctime):
            return None

        t_ms = self.default_timeout_ms if timeout_ms is None else timeout_ms
        p_disp = ctypes.c_void_p(0)
        hr = fn(arg_val, ctypes.byref(self._spec), t_ms, ctypes.byref(p_disp))

        if hr < 0 or not p_disp.value:
            if p_disp.value:
                _release_raw_iunknown(p_disp.value)
            hr_u = hr & 0xFFFFFFFF
            err = self._read_dll_last_error()
            self.last_hr = hr_u
            self._last_err_text = err
            self._last_err_by_pid[pid] = {"hr": hr_u, "err": err, "ctime": ctime}
            if self.fail_cooldown_ms > 0:
                self._fail_until[pid] = {
                    "until": self._now64() + self.fail_cooldown_ms,
                    "ctime": ctime,
                    "hr": hr_u,
                    "err": err,
                }
            return None

        proxy = self._wrap_dispatch_ptr(p_disp.value)

        after_ctime = self.get_process_creation_time(pid)
        if not after_ctime or after_ctime != ctime:
            proxy = None
            self.last_hr = 0x80070006
            self._last_err_text = "Target process exited during connect"
            self._last_err_by_pid[pid] = {
                "hr": 0x80070006,
                "err": self._last_err_text,
                "ctime": after_ctime,
            }
            return None

        if verify_hwnd:
            after_pid = wintypes.DWORD(0)
            vtid = 0
            if user32.IsWindow(verify_hwnd):
                vtid = user32.GetWindowThreadProcessId(verify_hwnd, ctypes.byref(after_pid))
            if not vtid or after_pid.value != pid:
                proxy = None
                self.last_hr = 0x80070057
                self._last_err_text = "Target HWND PID changed during connect"
                self._last_err_by_pid[pid] = {
                    "hr": 0x80070057,
                    "err": self._last_err_text,
                    "ctime": ctime,
                }
                return None

        self._cache[pid] = {"proxy": proxy, "ctime": ctime}
        self._fail_until.pop(pid, None)
        self._last_err_by_pid.pop(pid, None)
        self.last_hr = 0
        self._last_err_text = ""
        return proxy

    def get_by_pid(self, pid: int, timeout_ms: int | None = None):
        if pid <= 0:
            self.last_hr = 0x80070057
            self._last_err_text = "Invalid PID"
            return None
        return self._connect_and_cache(pid, self._dll.Bifrost_ConnectByPid, pid, timeout_ms, 0)

    def get_by_hwnd(self, hwnd: int, timeout_ms: int | None = None):
        if hwnd <= 0 or not user32.IsWindow(hwnd):
            self.last_hr = 0x80070057
            self._last_err_text = "Invalid HWND"
            return None
        pid = wintypes.DWORD(0)
        tid = user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if not tid or not pid.value:
            self.last_hr = 0x80070057
            self._last_err_text = "Invalid HWND"
            return None
        return self._connect_and_cache(
            pid.value, self._dll.Bifrost_ConnectByHwnd, hwnd, timeout_ms, hwnd
        )

    def connect_by_pid(self, pid: int, timeout_ms: int | None = None):
        proxy = self.get_by_pid(pid, timeout_ms)
        if proxy is None:
            if pid > 0 and pid in self._last_err_by_pid:
                hr = self._last_err_by_pid[pid]["hr"]
                err = self._last_err_by_pid[pid]["err"]
            else:
                hr = self.last_hr
                err = self._last_err_text if self._last_err_text != "" else self.get_last_error()
            raise OSError(f"Bifrost_ConnectByPid({pid}) failed hr=0x{hr:08X}: {err}")
        return proxy

    def connect_by_hwnd(self, hwnd: int, timeout_ms: int | None = None):
        proxy = self.get_by_hwnd(hwnd, timeout_ms)
        if proxy is None:
            hr = self.get_last_hr()
            err = self.get_last_error()
            raise OSError(f"Bifrost_ConnectByHwnd(0x{hwnd:X}) failed hr=0x{hr:08X}: {err}")
        return proxy

    def _handle_connect_result(self, api_label: str, hr: int, p_disp: ctypes.c_void_p):
        if hr < 0:
            if p_disp.value:
                _release_raw_iunknown(p_disp.value)
            raise OSError(f"{api_label} failed hr=0x{hr & 0xFFFFFFFF:08X}: {self.get_last_error()}")
        if not p_disp.value:
            raise OSError(f"{api_label} succeeded (hr=0x{hr & 0xFFFFFFFF:08X}) but returned null IDispatch*")
        return self._wrap_dispatch_ptr(p_disp.value)
