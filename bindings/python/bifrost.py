# -*- coding: utf-8 -*-
# Copyright (c) 2026 zedeeee
# SPDX-License-Identifier: Apache-2.0
"""
Bifrost Python x64 Binding (ctypes + pywin32).
Acquires isolated per-instance IDispatch proxies across Windows STA apartment boundaries.
"""

import ctypes
from ctypes import wintypes
import os
import struct
import pythoncom
import win32com.client

BIFROST_SPEC_SIGNATURE = 0x0054534F52464942  # b"BIFROST\0" little-endian
BIFROST_FLAG_NONE = 0x00000000
BIFROST_FLAG_BORROWED_PTR = 0x00000001
BIFROST_FLAG_ADDREFED_PTR = 0x00000002
BIFROST_FLAG_ALLOW_LOW_IL = 0x00000004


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
    """Thin x64 ctypes wrapper around Bifrost64.dll."""

    def __init__(
        self,
        module_name: str,
        factory_symbol: str,
        flags: int = BIFROST_FLAG_BORROWED_PTR,
        dll_path: str | None = None,
        timeout_ms: int = 1500,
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
        self.default_timeout_ms = timeout_ms

    def get_last_error(self) -> str:
        buf = ctypes.create_unicode_buffer(512)
        self._dll.Bifrost_GetLastErrorMsg(buf, 512)
        return buf.value

    def probe_refcount(self, pid: int, timeout_ms: int | None = None) -> tuple[int, int, int, int]:
        t_ms = self.default_timeout_ms if timeout_ms is None else timeout_ms
        r1, r2, r3, r4 = ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32()
        hr = self._dll.Bifrost_ProbeRefCountByPid(
            pid, ctypes.byref(self._spec), t_ms,
            ctypes.byref(r1), ctypes.byref(r2), ctypes.byref(r3), ctypes.byref(r4),
        )
        if hr < 0:
            raise OSError(f"Bifrost_ProbeRefCountByPid({pid}) failed hr=0x{hr & 0xFFFFFFFF:08X}: {self.get_last_error()}")
        return (r1.value, r2.value, r3.value, r4.value)

    def _wrap_dispatch_ptr(self, ptr_val: int):
        try:
            # pythoncom.ObjectFromAddress calls QueryInterface (+1 ref); release the raw marshal ref.
            disp = pythoncom.ObjectFromAddress(ptr_val, pythoncom.IID_IDispatch)
            return win32com.client.Dispatch(disp)
        finally:
            _release_raw_iunknown(ptr_val)

    def _handle_connect_result(self, api_label: str, hr: int, p_disp: ctypes.c_void_p):
        if hr < 0:
            if p_disp.value:
                _release_raw_iunknown(p_disp.value)
            raise OSError(f"{api_label} failed hr=0x{hr & 0xFFFFFFFF:08X}: {self.get_last_error()}")
        if not p_disp.value:
            raise OSError(f"{api_label} succeeded (hr=0x{hr & 0xFFFFFFFF:08X}) but returned null IDispatch*")
        return self._wrap_dispatch_ptr(p_disp.value)

    def connect_by_pid(self, pid: int, timeout_ms: int | None = None):
        t_ms = self.default_timeout_ms if timeout_ms is None else timeout_ms
        p_disp = ctypes.c_void_p(0)
        hr = self._dll.Bifrost_ConnectByPid(pid, ctypes.byref(self._spec), t_ms, ctypes.byref(p_disp))
        return self._handle_connect_result(f"Bifrost_ConnectByPid({pid})", hr, p_disp)

    def connect_by_hwnd(self, hwnd: int, timeout_ms: int | None = None):
        t_ms = self.default_timeout_ms if timeout_ms is None else timeout_ms
        p_disp = ctypes.c_void_p(0)
        hr = self._dll.Bifrost_ConnectByHwnd(hwnd, ctypes.byref(self._spec), t_ms, ctypes.byref(p_disp))
        return self._handle_connect_result(f"Bifrost_ConnectByHwnd(0x{hwnd:X})", hr, p_disp)
