# -*- coding: utf-8 -*-
# Copyright (c) 2026 zedeeee
# SPDX-License-Identifier: Apache-2.0
"""Offline + real-DLL unit tests for bindings/python/bifrost.py.

Zero third-party dependencies; run with:
    python -m unittest -v tests/test_python_binding.py
"""

from __future__ import annotations

import builtins
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest import mock

ROOT_DIR = Path(__file__).resolve().parent.parent
BINDING_DIR = ROOT_DIR / "bindings" / "python"
if str(BINDING_DIR) not in sys.path:
    sys.path.insert(0, str(BINDING_DIR))

import bifrost  # noqa: E402

DLL_PATH = ROOT_DIR / "build" / "Bifrost64.dll"


def hresult(code: int) -> int:
    return ctypes.c_int32(code).value


def _out(ref):
    """Return the underlying ctypes object of a byref()/pointer argument."""
    return ref._obj


class FakeFunc:
    def __init__(self, name: str):
        self.name = name
        self.argtypes = None
        self.restype = None
        self.impl = None
        self.calls: list[tuple] = []

    def __call__(self, *args):
        self.calls.append(args)
        if self.impl is None:
            raise AssertionError(f"unexpected call to fake DLL function {self.name}")
        return self.impl(*args)


class FakeDll:
    def __init__(self):
        self.last_error_msg = ""
        self.Bifrost_ConnectByHwnd = FakeFunc("Bifrost_ConnectByHwnd")
        self.Bifrost_ConnectByPid = FakeFunc("Bifrost_ConnectByPid")
        self.Bifrost_ProbeRefCountByPid = FakeFunc("Bifrost_ProbeRefCountByPid")
        self.Bifrost_GetLastErrorMsg = FakeFunc("Bifrost_GetLastErrorMsg")
        self.Bifrost_GetLastErrorMsg.impl = self._get_last_error_msg

    def _get_last_error_msg(self, buf, buf_len):
        msg = self.last_error_msg
        buf.value = msg[: max(0, int(buf_len) - 1)]


class FakeUser32:
    def __init__(self):
        self.is_window = mock.Mock(return_value=True)
        self.get_thread_pid = mock.Mock()

    def IsWindow(self, hwnd):
        return self.is_window(hwnd)

    def GetWindowThreadProcessId(self, hwnd, pid_ref):
        tid, pid = self.get_thread_pid(hwnd)
        _out(pid_ref).value = pid
        return tid


class BifrostTestBase(unittest.TestCase):
    def new_bridge(self, **kwargs):
        fake_dll = FakeDll()
        fd, dll_path = tempfile.mkstemp(suffix=".dll")
        os.close(fd)
        try:
            with mock.patch.object(bifrost.ctypes, "WinDLL", return_value=fake_dll):
                bridge = bifrost.BifrostBridge(
                    kwargs.pop("module_name", "TargetModule.dll"),
                    kwargs.pop("factory_symbol", "GetTargetFactory"),
                    dll_path=dll_path,
                    **kwargs,
                )
        finally:
            try:
                os.unlink(dll_path)
            except OSError:
                pass
        return bridge, fake_dll

    @staticmethod
    def connect_impl(raw_ptr: int, hr: int = 0, last_error_msg: str | None = None, fake: FakeDll | None = None):
        def impl(_arg_val, _spec_ref, _t_ms, p_disp_ref):
            _out(p_disp_ref).value = raw_ptr if hr >= 0 else raw_ptr
            if fake is not None and last_error_msg is not None:
                fake.last_error_msg = last_error_msg
            return hr

        return impl

    @staticmethod
    def probe_impl(values: tuple[int, int, int, int], hr: int = 0):
        def impl(_pid, _spec_ref, _t_ms, p1, p2, p3, p4):
            for ref, value in zip((p1, p2, p3, p4), values):
                _out(ref).value = value
            return hr

        return impl


class TestProcessCreationTime(BifrostTestBase):
    def test_real_current_process_and_invalid_pids(self):
        t1 = bifrost.BifrostBridge.get_process_creation_time(os.getpid())
        t2 = bifrost.BifrostBridge.get_process_creation_time(os.getpid())
        self.assertGreater(t1, 0)
        self.assertEqual(t1, t2)
        for pid in (0, -1, -123, 999999):
            with self.subTest(pid=pid):
                self.assertEqual(bifrost.BifrostBridge.get_process_creation_time(pid), 0)

    def test_open_process_failure_closes_nothing(self):
        fake_kernel32 = mock.Mock()
        fake_kernel32.OpenProcess.return_value = 0
        with mock.patch.object(bifrost, "kernel32", fake_kernel32):
            self.assertEqual(bifrost.BifrostBridge.get_process_creation_time(4242), 0)
        fake_kernel32.OpenProcess.assert_called_once_with(0x1000, False, 4242)
        fake_kernel32.GetProcessTimes.assert_not_called()
        fake_kernel32.CloseHandle.assert_not_called()

    def test_get_process_times_failure_returns_zero_and_closes_handle(self):
        fake_kernel32 = mock.Mock()
        fake_kernel32.OpenProcess.return_value = 0x1234
        fake_kernel32.GetProcessTimes.return_value = 0

        def fill(_h, p_create, p_exit, p_kernel, p_user):
            _out(p_create).dwLowDateTime = 0x11111111
            _out(p_create).dwHighDateTime = 0x22222222
            return 0

        fake_kernel32.GetProcessTimes.side_effect = fill
        with mock.patch.object(bifrost, "kernel32", fake_kernel32):
            self.assertEqual(bifrost.BifrostBridge.get_process_creation_time(4242), 0)
        fake_kernel32.CloseHandle.assert_called_once_with(0x1234)

    def test_exited_process_returns_zero(self):
        fake_kernel32 = mock.Mock()
        fake_kernel32.OpenProcess.return_value = 0x1234

        def fill(_h, p_create, p_exit, p_kernel, p_user):
            _out(p_create).dwLowDateTime = 0x11111111
            _out(p_create).dwHighDateTime = 0x22222222
            _out(p_exit).dwLowDateTime = 1
            _out(p_exit).dwHighDateTime = 0
            return 1

        fake_kernel32.GetProcessTimes.side_effect = fill
        with mock.patch.object(bifrost, "kernel32", fake_kernel32):
            self.assertEqual(bifrost.BifrostBridge.get_process_creation_time(4242), 0)
        fake_kernel32.CloseHandle.assert_called_once_with(0x1234)

    def test_success_combines_high_and_low_filetime(self):
        fake_kernel32 = mock.Mock()
        fake_kernel32.OpenProcess.return_value = 0x1234

        def fill(_h, p_create, p_exit, p_kernel, p_user):
            _out(p_create).dwLowDateTime = 0x89ABCDEF
            _out(p_create).dwHighDateTime = 0x01234567
            _out(p_exit).dwLowDateTime = 0
            _out(p_exit).dwHighDateTime = 0
            return 1

        fake_kernel32.GetProcessTimes.side_effect = fill
        with mock.patch.object(bifrost, "kernel32", fake_kernel32):
            self.assertEqual(
                bifrost.BifrostBridge.get_process_creation_time(4242),
                0x0123456789ABCDEF,
            )
        fake_kernel32.OpenProcess.assert_called_once_with(0x1000, False, 4242)
        fake_kernel32.CloseHandle.assert_called_once_with(0x1234)


class TestModuleImportAndWrap(BifrostTestBase):
    def test_wrap_dispatch_raises_clear_import_error_without_pywin32(self):
        bridge, _fake = self.new_bridge()
        orig_import = builtins.__import__

        def fake_import(name, *args, **kwargs):
            if name in ("pythoncom", "win32com", "win32com.client"):
                raise ImportError(f"no module {name}")
            return orig_import(name, *args, **kwargs)

        with mock.patch("builtins.__import__", side_effect=fake_import), mock.patch.object(
            bifrost, "_release_raw_iunknown"
        ) as release_mock:
            with self.assertRaises(ImportError) as cm:
                bridge._wrap_dispatch_ptr(0xDEADBEEF)
        self.assertIn(
            "pywin32 (pythoncom/win32com) is required to wrap IDispatch proxies",
            str(cm.exception),
        )
        release_mock.assert_not_called()

    def test_wrap_dispatch_uses_lazy_pywin32_and_releases_raw_pointer(self):
        bridge, _fake = self.new_bridge()
        pycom = types.ModuleType("pythoncom")
        pycom.IID_IDispatch = "IID_IDispatch"
        pycom.ObjectFromAddress = mock.Mock(return_value="disp")
        win32com = types.ModuleType("win32com")
        win32com_client = types.ModuleType("win32com.client")
        win32com_client.Dispatch = mock.Mock(return_value="wrapped-proxy")
        win32com.client = win32com_client
        with mock.patch.dict(
            sys.modules,
            {"pythoncom": pycom, "win32com": win32com, "win32com.client": win32com_client},
        ), mock.patch.object(bifrost, "_release_raw_iunknown") as release_mock:
            result = bridge._wrap_dispatch_ptr(0x1234)
        self.assertEqual(result, "wrapped-proxy")
        pycom.ObjectFromAddress.assert_called_once_with(0x1234, "IID_IDispatch")
        win32com_client.Dispatch.assert_called_once_with("disp")
        release_mock.assert_called_once_with(0x1234)


class TestInitAndErrorTracking(BifrostTestBase):
    def test_init_defaults_and_spec(self):
        bridge, _fake = self.new_bridge(
            timeout_ms=321,
            cooldown_ms=654,
            flags=bifrost.BIFROST_FLAG_ADDREFED_PTR,
        )
        self.assertEqual(bridge.default_timeout_ms, 321)
        self.assertEqual(bridge.fail_cooldown_ms, 654)
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertEqual(bridge._cache, {})
        self.assertEqual(bridge._fail_until, {})
        self.assertEqual(bridge._last_err_by_pid, {})
        self.assertEqual(bridge._spec.signature, bifrost.BIFROST_SPEC_SIGNATURE)
        self.assertEqual(bridge._spec.structSize, ctypes.sizeof(bifrost.BifrostTargetSpec))
        self.assertEqual(bridge._spec.flags, bifrost.BIFROST_FLAG_ADDREFED_PTR)
        self.assertEqual(bridge._spec.moduleName, "TargetModule.dll")
        self.assertEqual(bridge._spec.factorySymbol, b"GetTargetFactory")

    def test_init_default_flags_and_cooldown_backward_compatible(self):
        bridge, _fake = self.new_bridge()
        self.assertEqual(bridge.default_timeout_ms, 1500)
        self.assertEqual(bridge.fail_cooldown_ms, 2000)
        self.assertEqual(bridge._spec.flags, bifrost.BIFROST_FLAG_BORROWED_PTR)

    def test_read_dll_last_error_and_get_last_error(self):
        bridge, fake = self.new_bridge()
        fake.last_error_msg = "dll detail"
        self.assertEqual(bridge._read_dll_last_error(), "dll detail")
        self.assertEqual(len(fake.Bifrost_GetLastErrorMsg.calls), 1)
        self.assertEqual(bridge.get_last_error(), "dll detail")
        self.assertEqual(len(fake.Bifrost_GetLastErrorMsg.calls), 2)
        bridge._last_err_text = "cached global"
        self.assertEqual(bridge.get_last_error(), "cached global")
        self.assertEqual(len(fake.Bifrost_GetLastErrorMsg.calls), 2)

        bridge._last_err_by_pid[77] = {"hr": 0x80004005, "err": "pid err", "ctime": 1}
        self.assertEqual(bridge.get_last_error(77), "pid err")
        self.assertEqual(bridge.get_last_error(78), "")
        self.assertEqual(bridge.get_last_hr(77), 0x80004005)
        self.assertEqual(bridge.get_last_hr(78), 0)
        bridge.last_hr = 0x80070057
        self.assertEqual(bridge.get_last_hr(), 0x80070057)


class TestCachingAndCooldown(BifrostTestBase):
    def test_get_by_pid_caches_and_cache_hit_clears_errors(self):
        bridge, fake = self.new_bridge()
        proxy = object()
        wrap = mock.Mock(return_value=proxy)
        bridge._wrap_dispatch_ptr = wrap
        bridge.get_process_creation_time = mock.Mock(return_value=1111)
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0xABC)

        result = bridge.get_by_pid(123, 777)
        self.assertIs(result, proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        args = fake.Bifrost_ConnectByPid.calls[0]
        self.assertEqual(args[0], 123)
        self.assertIs(args[1]._obj, bridge._spec)
        self.assertEqual(args[2], 777)
        self.assertEqual(_out(args[3]).value, 0xABC)
        wrap.assert_called_once_with(0xABC)
        self.assertEqual(bridge._cache[123], {"proxy": proxy, "ctime": 1111})
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertNotIn(123, bridge._last_err_by_pid)

        bridge.last_hr = 0x80004005
        bridge._last_err_text = "stale"
        bridge._last_err_by_pid[123] = {"hr": 0x80004005, "err": "stale", "ctime": 1111}
        result2 = bridge.get_by_pid(123, 999)
        self.assertIs(result2, proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertNotIn(123, bridge._last_err_by_pid)
        wrap.assert_called_once()

    def test_get_by_pid_uses_default_timeout_when_none(self):
        bridge, fake = self.new_bridge(timeout_ms=432)
        bridge.get_process_creation_time = mock.Mock(return_value=1111)
        bridge._wrap_dispatch_ptr = mock.Mock(return_value=object())
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x111)
        bridge.get_by_pid(123)
        self.assertEqual(fake.Bifrost_ConnectByPid.calls[0][2], 432)

    def test_pid_reuse_ctime_change_invalidates_cache(self):
        bridge, fake = self.new_bridge()
        ctimes = {123: 1000}
        bridge.get_process_creation_time = mock.Mock(side_effect=lambda pid: ctimes.get(pid, 0))
        proxy1, proxy2 = object(), object()
        bridge._wrap_dispatch_ptr = mock.Mock(side_effect=[proxy1, proxy2])
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x111)

        self.assertIs(bridge.get_by_pid(123), proxy1)
        self.assertEqual(bridge._cache[123]["ctime"], 1000)

        ctimes[123] = 2000
        self.assertIs(bridge.get_by_pid(123), proxy2)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 2)
        self.assertEqual(bridge._cache[123], {"proxy": proxy2, "ctime": 2000})
        self.assertIsNot(proxy1, proxy2)

    def test_pid_reuse_ctime_change_invalidates_cooldown(self):
        bridge, fake = self.new_bridge(cooldown_ms=2000)
        bridge.get_process_creation_time = mock.Mock(return_value=2000)
        bridge._now64 = mock.Mock(return_value=1000)
        bridge._fail_until[123] = {
            "until": 10**12,
            "ctime": 1000,
            "hr": 0x80004005,
            "err": "old failure",
        }
        bridge._last_err_by_pid[123] = {"hr": 0x80004005, "err": "old failure", "ctime": 1000}
        fake.last_error_msg = "new error"
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0, hresult(0x80070005))

        result = bridge.get_by_pid(123)
        self.assertIsNone(result)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        self.assertEqual(bridge.last_hr, 0x80070005)
        self.assertEqual(bridge._last_err_text, "new error")
        self.assertEqual(bridge.get_last_error(123), "new error")
        self.assertEqual(bridge._last_err_by_pid[123]["ctime"], 2000)
        self.assertEqual(bridge._fail_until[123]["ctime"], 2000)
        self.assertEqual(bridge._fail_until[123]["hr"], 0x80070005)

    def test_cooldown_suppression_sync_and_expiry_retry(self):
        bridge, fake = self.new_bridge(cooldown_ms=2000)
        bridge.get_process_creation_time = mock.Mock(return_value=5000)
        now = [10000]
        bridge._now64 = mock.Mock(side_effect=lambda: now[0])
        fake.last_error_msg = "boom"
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0, hresult(0x80004005))

        self.assertIsNone(bridge.get_by_pid(123))
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        self.assertEqual(bridge.last_hr, 0x80004005)
        self.assertEqual(bridge._last_err_text, "boom")
        self.assertEqual(
            bridge._last_err_by_pid[123],
            {"hr": 0x80004005, "err": "boom", "ctime": 5000},
        )
        self.assertEqual(
            bridge._fail_until[123],
            {"until": 12000, "ctime": 5000, "hr": 0x80004005, "err": "boom"},
        )

        # Wipe visible error state; active cooldown must resync it and skip DLL call.
        bridge.last_hr = 0
        bridge._last_err_text = ""
        bridge._last_err_by_pid.clear()
        self.assertIsNone(bridge.get_by_pid(123))
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        self.assertEqual(bridge.last_hr, 0x80004005)
        self.assertEqual(bridge._last_err_text, "boom")
        self.assertEqual(
            bridge._last_err_by_pid[123],
            {"hr": 0x80004005, "err": "boom", "ctime": 5000},
        )

        # Expiry deletes cooldown and retries.
        now[0] = 12000
        proxy = object()
        bridge._wrap_dispatch_ptr = mock.Mock(return_value=proxy)
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x222)
        self.assertIs(bridge.get_by_pid(123), proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 2)
        self.assertNotIn(123, bridge._fail_until)
        self.assertNotIn(123, bridge._last_err_by_pid)
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")

    def test_zero_cooldown_disables_fail_cooldown(self):
        bridge, fake = self.new_bridge(cooldown_ms=0)
        bridge.get_process_creation_time = mock.Mock(return_value=5000)
        bridge._now64 = mock.Mock(return_value=10000)
        fake.last_error_msg = "boom"
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0, hresult(0x80004005))
        self.assertIsNone(bridge.get_by_pid(123))
        self.assertNotIn(123, bridge._fail_until)

        proxy = object()
        bridge._wrap_dispatch_ptr = mock.Mock(return_value=proxy)
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x333)
        self.assertIs(bridge.get_by_pid(123), proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 2)
        self.assertEqual(bridge.last_hr, 0)

    def test_per_pid_error_and_hr_isolation_between_pids(self):
        bridge, fake = self.new_bridge()
        ctimes = {101: 111, 202: 222, 303: 333}
        bridge.get_process_creation_time = mock.Mock(side_effect=lambda pid: ctimes.get(pid, 0))
        proxy_c = object()
        bridge._wrap_dispatch_ptr = mock.Mock(return_value=proxy_c)

        def connect_isolated(pid, _spec_ref, _t_ms, p_disp_ref):
            if pid == 101:
                fake.last_error_msg = "denied A"
                _out(p_disp_ref).value = 0
                return hresult(0x80070005)
            if pid == 202:
                fake.last_error_msg = "missing B"
                _out(p_disp_ref).value = 0
                return hresult(0x80040154)
            _out(p_disp_ref).value = 0x777
            return 0

        fake.Bifrost_ConnectByPid.impl = connect_isolated

        self.assertIsNone(bridge.get_by_pid(101))
        self.assertEqual(bridge.get_last_hr(101), 0x80070005)
        self.assertEqual(bridge.get_last_error(101), "denied A")

        self.assertIsNone(bridge.get_by_pid(202))
        self.assertEqual(bridge.last_hr, 0x80040154)
        self.assertEqual(bridge._last_err_text, "missing B")
        self.assertEqual(bridge.get_last_hr(101), 0x80070005)
        self.assertEqual(bridge.get_last_error(101), "denied A")
        self.assertEqual(bridge.get_last_hr(202), 0x80040154)
        self.assertEqual(bridge.get_last_error(202), "missing B")
        self.assertEqual(bridge.get_last_hr(999), 0)
        self.assertEqual(bridge.get_last_error(999), "")

        # A later success on another PID must not erase the other PIDs' error records.
        self.assertIs(bridge.get_by_pid(303), proxy_c)
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertEqual(bridge.get_last_hr(101), 0x80070005)
        self.assertEqual(bridge.get_last_error(101), "denied A")
        self.assertEqual(bridge.get_last_hr(202), 0x80040154)
        self.assertEqual(bridge.get_last_error(202), "missing B")
        self.assertIn(303, bridge._cache)


class TestLifecycle(BifrostTestBase):
    def test_invalidate_pid_clear_cooldown_false_and_true(self):
        bridge, _fake = self.new_bridge()
        bridge._cache[5] = {"proxy": object(), "ctime": 1}
        bridge._fail_until[5] = {"until": 999, "ctime": 1, "hr": 1, "err": "e"}
        bridge._last_err_by_pid[5] = {"hr": 1, "err": "e", "ctime": 1}

        self.assertTrue(bridge.invalidate_pid(5, clear_cooldown=False))
        self.assertNotIn(5, bridge._cache)
        self.assertIn(5, bridge._fail_until)
        self.assertIn(5, bridge._last_err_by_pid)
        self.assertFalse(bridge.invalidate_pid(5, clear_cooldown=False))

        self.assertTrue(bridge.invalidate_pid(5, clear_cooldown=True))
        self.assertNotIn(5, bridge._cache)
        self.assertNotIn(5, bridge._fail_until)
        self.assertNotIn(5, bridge._last_err_by_pid)
        self.assertFalse(bridge.invalidate_pid(5))

        bridge._fail_until[6] = {"until": 999, "ctime": 1, "hr": 1, "err": "e"}
        bridge._last_err_by_pid[6] = {"hr": 1, "err": "e", "ctime": 1}
        self.assertTrue(bridge.invalidate_pid(6, clear_cooldown=True))
        self.assertNotIn(6, bridge._fail_until)
        self.assertNotIn(6, bridge._last_err_by_pid)
        self.assertFalse(bridge.invalidate_pid(7))

    def test_clear_dead_evicts_dead_reused_and_expired_with_memoized_ctime(self):
        bridge, _fake = self.new_bridge()
        calls: dict[int, int] = {}
        ctimes = {
            1: 0,      # dead cache
            2: 999,    # reused cache (entry ctime 111)
            3: 333,    # live cache/fail/err
            4: 0,      # dead fail
            5: 555,    # expired fail (entry ctime 555, until 100 <= now 200)
            6: 666,    # live fail with future until
            7: 777,    # live err
            8: 888,    # reused err (entry ctime 777)
            9: 0,      # dead err
            10: 1010,  # live fail with entry ctime 0
            11: 1111,  # live err with entry ctime 0
        }

        def fake_ctime(pid):
            calls[pid] = calls.get(pid, 0) + 1
            return ctimes.get(pid, 0)

        bridge.get_process_creation_time = mock.Mock(side_effect=fake_ctime)
        bridge._now64 = mock.Mock(return_value=200)
        bridge._cache = {
            1: {"proxy": "c1", "ctime": 111},
            2: {"proxy": "c2", "ctime": 111},
            3: {"proxy": "c3", "ctime": 333},
        }
        bridge._fail_until = {
            3: {"until": 1000, "ctime": 333, "hr": 3, "err": "e3"},
            4: {"until": 1000, "ctime": 444, "hr": 4, "err": "e4"},
            5: {"until": 100, "ctime": 555, "hr": 5, "err": "e5"},
            6: {"until": 1000, "ctime": 666, "hr": 6, "err": "e6"},
            10: {"until": 1000, "ctime": 0, "hr": 10, "err": "e10"},
        }
        bridge._last_err_by_pid = {
            3: {"hr": 3, "err": "e3", "ctime": 333},
            7: {"hr": 7, "err": "e7", "ctime": 777},
            8: {"hr": 8, "err": "e8", "ctime": 777},
            9: {"hr": 9, "err": "e9", "ctime": 444},
            11: {"hr": 11, "err": "e11", "ctime": 0},
        }

        bridge.clear_dead()

        self.assertEqual(set(bridge._cache), {3})
        self.assertEqual(set(bridge._fail_until), {3, 6, 10})
        self.assertEqual(set(bridge._last_err_by_pid), {3, 7, 11})
        self.assertEqual(set(calls), set(range(1, 12)))
        self.assertTrue(all(count == 1 for count in calls.values()), calls)
        self.assertEqual(bridge.get_process_creation_time.call_count, 11)

    def test_evict_dead_is_alias_and_evicts_dead_entries(self):
        bridge, _fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=0)
        bridge._now64 = mock.Mock(return_value=0)
        bridge._cache[42] = {"proxy": object(), "ctime": 1}
        bridge._fail_until[42] = {"until": 100, "ctime": 1, "hr": 1, "err": "e"}
        bridge._last_err_by_pid[42] = {"hr": 1, "err": "e", "ctime": 1}
        bridge.evict_dead()
        self.assertNotIn(42, bridge._cache)
        self.assertNotIn(42, bridge._fail_until)
        self.assertNotIn(42, bridge._last_err_by_pid)

        bridge.clear_dead = mock.Mock()
        bridge.evict_dead()
        bridge.clear_dead.assert_called_once_with()

    def test_close_and_del_clear_all_state(self):
        bridge, _fake = self.new_bridge()
        for closer in (bridge.close, bridge.__del__):
            with self.subTest(closer=getattr(closer, "__name__", repr(closer))):
                bridge._cache[1] = {"proxy": object(), "ctime": 1}
                bridge._fail_until[1] = {"until": 1, "ctime": 1, "hr": 1, "err": "e"}
                bridge._last_err_by_pid[1] = {"hr": 1, "err": "e", "ctime": 1}
                bridge.last_hr = 0x80004005
                bridge._last_err_text = "err"
                closer()
                self.assertEqual(bridge._cache, {})
                self.assertEqual(bridge._fail_until, {})
                self.assertEqual(bridge._last_err_by_pid, {})
                self.assertEqual(bridge.last_hr, 0)
                self.assertEqual(bridge._last_err_text, "")

        partial = object.__new__(bifrost.BifrostBridge)
        partial.__del__()


class TestConnectGuards(BifrostTestBase):
    def test_post_connect_ctime_exit_guard_zero_and_changed(self):
        for after_ctime in (0, 2000):
            with self.subTest(after_ctime=after_ctime):
                bridge, fake = self.new_bridge(cooldown_ms=1000)
                bridge.get_process_creation_time = mock.Mock(side_effect=[1000, after_ctime])
                fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x555)
                wrap = mock.Mock(return_value=object())
                bridge._wrap_dispatch_ptr = wrap

                self.assertIsNone(bridge.get_by_pid(123))
                self.assertEqual(bridge.get_process_creation_time.call_count, 2)
                wrap.assert_called_once_with(0x555)
                self.assertEqual(bridge.last_hr, 0x80070006)
                self.assertEqual(bridge._last_err_text, "Target process exited during connect")
                self.assertEqual(bridge.get_last_hr(123), 0x80070006)
                self.assertEqual(
                    bridge.get_last_error(123), "Target process exited during connect"
                )
                self.assertEqual(bridge._last_err_by_pid[123]["ctime"], after_ctime)
                self.assertNotIn(123, bridge._cache)
                self.assertNotIn(123, bridge._fail_until)

    def test_verify_hwnd_toctou_pid_changed_rejects_proxy(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        fake.Bifrost_ConnectByHwnd.impl = self.connect_impl(0x777)
        wrap = mock.Mock(return_value=object())
        bridge._wrap_dispatch_ptr = wrap
        fake_u = FakeUser32()
        fake_u.get_thread_pid.side_effect = [(7, 123), (8, 999)]

        with mock.patch.object(bifrost, "user32", fake_u):
            result = bridge.get_by_hwnd(0x1234)

        self.assertIsNone(result)
        self.assertEqual(fake_u.is_window.call_count, 2)
        self.assertEqual(fake_u.get_thread_pid.call_count, 2)
        self.assertEqual(len(fake.Bifrost_ConnectByHwnd.calls), 1)
        wrap.assert_called_once_with(0x777)
        self.assertEqual(bridge.last_hr, 0x80070057)
        self.assertEqual(bridge._last_err_text, "Target HWND PID changed during connect")
        self.assertEqual(bridge.get_last_hr(123), 0x80070057)
        self.assertEqual(bridge.get_last_error(123), "Target HWND PID changed during connect")
        self.assertEqual(bridge._last_err_by_pid[123]["ctime"], 1000)
        self.assertNotIn(123, bridge._cache)

    def test_verify_hwnd_window_gone_during_connect_rejects_proxy(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        fake.Bifrost_ConnectByHwnd.impl = self.connect_impl(0x777)
        bridge._wrap_dispatch_ptr = mock.Mock(return_value=object())
        fake_u = FakeUser32()
        fake_u.is_window.side_effect = [True, False]
        fake_u.get_thread_pid.return_value = (7, 123)

        with mock.patch.object(bifrost, "user32", fake_u):
            result = bridge.get_by_hwnd(0x1234)

        self.assertIsNone(result)
        self.assertEqual(fake_u.is_window.call_count, 2)
        self.assertEqual(fake_u.get_thread_pid.call_count, 1)
        self.assertEqual(bridge.last_hr, 0x80070057)
        self.assertEqual(bridge._last_err_text, "Target HWND PID changed during connect")
        self.assertNotIn(123, bridge._cache)

    def test_get_by_hwnd_success_verifies_pid_and_caches_by_pid(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        proxy = object()
        wrap = mock.Mock(return_value=proxy)
        bridge._wrap_dispatch_ptr = wrap
        fake.Bifrost_ConnectByHwnd.impl = self.connect_impl(0x888)
        fake_u = FakeUser32()
        fake_u.get_thread_pid.return_value = (7, 123)

        with mock.patch.object(bifrost, "user32", fake_u):
            result = bridge.get_by_hwnd(0x5555, 600)
            result2 = bridge.get_by_hwnd(0x5555, 600)

        self.assertIs(result, proxy)
        self.assertIs(result2, proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByHwnd.calls), 1)
        self.assertEqual(fake.Bifrost_ConnectByHwnd.calls[0][0], 0x5555)
        self.assertEqual(fake.Bifrost_ConnectByHwnd.calls[0][2], 600)
        wrap.assert_called_once_with(0x888)
        self.assertEqual(bridge._cache[123], {"proxy": proxy, "ctime": 1000})
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertNotIn(123, bridge._last_err_by_pid)


class TestInvalidInputsAndProbe(BifrostTestBase):
    def test_get_by_pid_non_positive_overwrites_stale_error(self):
        bridge, fake = self.new_bridge()
        for pid in (0, -1, -999):
            with self.subTest(pid=pid):
                bridge.last_hr = 0x80004005
                bridge._last_err_text = "stale"
                result = bridge.get_by_pid(pid)
                self.assertIsNone(result)
                self.assertEqual(bridge.last_hr, 0x80070057)
                self.assertEqual(bridge._last_err_text, "Invalid PID")
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 0)

    def test_get_by_hwnd_invalid_overwrites_stale_error(self):
        bridge, fake = self.new_bridge()

        # hwnd 0 / negative short-circuits before IsWindow
        fake_u = FakeUser32()
        fake_u.is_window.return_value = False
        for hwnd in (0, -1):
            with self.subTest(hwnd=hwnd):
                bridge.last_hr = 0x80004005
                bridge._last_err_text = "stale"
                with mock.patch.object(bifrost, "user32", fake_u):
                    self.assertIsNone(bridge.get_by_hwnd(hwnd))
                self.assertEqual(bridge.last_hr, 0x80070057)
                self.assertEqual(bridge._last_err_text, "Invalid HWND")
        fake_u.is_window.assert_not_called()

        # IsWindow false
        bridge.last_hr = 0x80004005
        bridge._last_err_text = "stale"
        with mock.patch.object(bifrost, "user32", fake_u):
            self.assertIsNone(bridge.get_by_hwnd(0x123456))
        self.assertEqual(bridge.last_hr, 0x80070057)
        self.assertEqual(bridge._last_err_text, "Invalid HWND")
        self.assertEqual(fake_u.is_window.call_count, 1)

        # IsWindow true but thread id or PID invalid
        for tid, pid in ((0, 123), (7, 0)):
            with self.subTest(tid=tid, pid=pid):
                bridge.last_hr = 0x80004005
                bridge._last_err_text = "stale"
                fake_u2 = FakeUser32()
                fake_u2.get_thread_pid.return_value = (tid, pid)
                with mock.patch.object(bifrost, "user32", fake_u2):
                    self.assertIsNone(bridge.get_by_hwnd(0x2222))
                self.assertEqual(bridge.last_hr, 0x80070057)
                self.assertEqual(bridge._last_err_text, "Invalid HWND")
                self.assertEqual(len(fake.Bifrost_ConnectByHwnd.calls), 0)

    def test_probe_refcount_success_clears_stale_error_state(self):
        bridge, fake = self.new_bridge(timeout_ms=777)
        fake.Bifrost_ProbeRefCountByPid.impl = self.probe_impl((10, 20, 21, 30), 0)
        bridge.last_hr = 0x80004005
        bridge._last_err_text = "stale"
        bridge._last_err_by_pid[123] = {"hr": 0x80004005, "err": "stale", "ctime": 1}

        self.assertEqual(bridge.probe_refcount(123), (10, 20, 21, 30))
        self.assertEqual(bridge.last_hr, 0)
        self.assertEqual(bridge._last_err_text, "")
        self.assertNotIn(123, bridge._last_err_by_pid)
        args = fake.Bifrost_ProbeRefCountByPid.calls[0]
        self.assertEqual(args[0], 123)
        self.assertIs(args[1]._obj, bridge._spec)
        self.assertEqual(args[2], 777)

        self.assertEqual(bridge.probe_refcount(123, 321), (10, 20, 21, 30))
        self.assertEqual(fake.Bifrost_ProbeRefCountByPid.calls[1][2], 321)

    def test_probe_refcount_failure_records_per_pid_error(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=4444)
        fake.last_error_msg = "element not found"
        fake.Bifrost_ProbeRefCountByPid.impl = self.probe_impl(
            (0, 0, 0, 0), hresult(0x80070490)
        )

        with self.assertRaises(OSError) as cm:
            bridge.probe_refcount(123, 321)
        msg = str(cm.exception)
        self.assertIn("Bifrost_ProbeRefCountByPid(123)", msg)
        self.assertIn("0x80070490", msg)
        self.assertIn("element not found", msg)
        self.assertEqual(bridge.last_hr, 0x80070490)
        self.assertEqual(bridge._last_err_text, "element not found")
        self.assertEqual(bridge.get_last_hr(), 0x80070490)
        self.assertEqual(bridge.get_last_hr(123), 0x80070490)
        self.assertEqual(bridge.get_last_error(123), "element not found")
        self.assertEqual(
            bridge._last_err_by_pid[123],
            {"hr": 0x80070490, "err": "element not found", "ctime": 4444},
        )
        bridge.get_process_creation_time.assert_called_once_with(123)

    def test_probe_refcount_non_positive_pid_raises_and_sets_invalid_arg(self):
        bridge, fake = self.new_bridge()
        for pid in (0, -1):
            with self.subTest(pid=pid):
                bridge.last_hr = 0x80004005
                bridge._last_err_text = "stale"
                with self.assertRaises(OSError) as cm:
                    bridge.probe_refcount(pid)
                self.assertIn("0x80070057", str(cm.exception))
                self.assertEqual(bridge.last_hr, 0x80070057)
                self.assertEqual(bridge._last_err_text, "Invalid PID")
        self.assertEqual(len(fake.Bifrost_ProbeRefCountByPid.calls), 0)


class TestBackwardCompatibleThrowingMethods(BifrostTestBase):
    def test_connect_by_pid_failure_raises_and_respects_cooldown(self):
        bridge, fake = self.new_bridge(cooldown_ms=2000)
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        bridge._now64 = mock.Mock(return_value=50)
        fake.last_error_msg = "Access is denied"
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0, hresult(0x80070005))

        with self.assertRaises(OSError) as cm:
            bridge.connect_by_pid(123, 500)
        msg = str(cm.exception)
        self.assertIn("Bifrost_ConnectByPid(123)", msg)
        self.assertIn("hr=0x80070005", msg)
        self.assertIn("Access is denied", msg)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        self.assertEqual(fake.Bifrost_ConnectByPid.calls[0][2], 500)
        self.assertEqual(bridge.get_last_hr(123), 0x80070005)
        self.assertEqual(bridge.get_last_error(123), "Access is denied")
        self.assertEqual(bridge.get_last_hr(), 0x80070005)
        self.assertEqual(bridge._last_err_text, "Access is denied")

        with self.assertRaises(OSError) as cm2:
            bridge.connect_by_pid(123, 500)
        self.assertIn("hr=0x80070005", str(cm2.exception))
        self.assertIn("Access is denied", str(cm2.exception))
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)

    def test_connect_by_pid_invalid_pid_raises(self):
        bridge, fake = self.new_bridge()
        bridge.last_hr = 0x80004005
        bridge._last_err_text = "stale"
        with self.assertRaises(OSError) as cm:
            bridge.connect_by_pid(0)
        msg = str(cm.exception)
        self.assertIn("hr=0x80070057", msg)
        self.assertIn("Invalid PID", msg)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 0)

    def test_connect_by_pid_returns_cached_proxy_on_success(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        proxy = object()
        wrap = mock.Mock(return_value=proxy)
        bridge._wrap_dispatch_ptr = wrap
        fake.Bifrost_ConnectByPid.impl = self.connect_impl(0x333)

        self.assertIs(bridge.connect_by_pid(123), proxy)
        self.assertIs(bridge.connect_by_pid(123), proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByPid.calls), 1)
        wrap.assert_called_once_with(0x333)

    def test_connect_by_hwnd_invalid_raises(self):
        bridge, fake = self.new_bridge()
        fake_u = FakeUser32()
        fake_u.is_window.return_value = False
        bridge.last_hr = 0x80004005
        bridge._last_err_text = "stale"
        with mock.patch.object(bifrost, "user32", fake_u):
            with self.assertRaises(OSError) as cm:
                bridge.connect_by_hwnd(0x123456)
        msg = str(cm.exception)
        self.assertIn("Bifrost_ConnectByHwnd(0x123456)", msg)
        self.assertIn("hr=0x80070057", msg)
        self.assertIn("Invalid HWND", msg)
        self.assertEqual(len(fake.Bifrost_ConnectByHwnd.calls), 0)

    def test_connect_by_hwnd_dll_failure_raises(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        fake.last_error_msg = "Timed out waiting for target"
        fake.Bifrost_ConnectByHwnd.impl = self.connect_impl(0, hresult(0x8001011F))
        fake_u = FakeUser32()
        fake_u.get_thread_pid.return_value = (7, 123)

        with mock.patch.object(bifrost, "user32", fake_u):
            with self.assertRaises(OSError) as cm:
                bridge.connect_by_hwnd(0xABCD)
        msg = str(cm.exception)
        self.assertIn("Bifrost_ConnectByHwnd(0xABCD)", msg)
        self.assertIn("hr=0x8001011F", msg)
        self.assertIn("Timed out waiting for target", msg)
        self.assertEqual(bridge.get_last_hr(123), 0x8001011F)

    def test_connect_by_hwnd_returns_cached_proxy_on_success(self):
        bridge, fake = self.new_bridge()
        bridge.get_process_creation_time = mock.Mock(return_value=1000)
        proxy = object()
        wrap = mock.Mock(return_value=proxy)
        bridge._wrap_dispatch_ptr = wrap
        fake.Bifrost_ConnectByHwnd.impl = self.connect_impl(0x444)
        fake_u = FakeUser32()
        fake_u.get_thread_pid.return_value = (7, 123)

        with mock.patch.object(bifrost, "user32", fake_u):
            self.assertIs(bridge.connect_by_hwnd(0xABCD), proxy)
            self.assertIs(bridge.connect_by_hwnd(0xABCD), proxy)
        self.assertEqual(len(fake.Bifrost_ConnectByHwnd.calls), 1)
        wrap.assert_called_once_with(0x444)
        self.assertEqual(bridge._cache[123], {"proxy": proxy, "ctime": 1000})


@unittest.skipUnless(DLL_PATH.is_file(), f"build/Bifrost64.dll not found at {DLL_PATH}")
class TestRealDllIntegration(unittest.TestCase):
    def setUp(self):
        self.bridge = bifrost.BifrostBridge(
            module_name="NonExistentRealm.dll",
            factory_symbol="GetRealmSingleton",
            flags=bifrost.BIFROST_FLAG_BORROWED_PTR,
            dll_path=str(DLL_PATH),
            timeout_ms=200,
        )

    def tearDown(self):
        self.bridge.close()

    def test_real_dll_loading_and_pre_dll_guards(self):
        self.assertIsNotNone(self.bridge._dll)

        self.assertIsNone(self.bridge.get_by_pid(999999))
        self.assertEqual(self.bridge.get_last_hr(), 0x80070006)
        self.assertEqual(self.bridge.get_last_hr(999999), 0x80070006)
        self.assertEqual(self.bridge.get_last_error(999999), "Target process is not alive")
        self.assertNotIn(999999, self.bridge._cache)

        self.assertIsNone(self.bridge.get_by_hwnd(0x123456))
        self.assertEqual(self.bridge.get_last_hr(), 0x80070057)
        self.assertEqual(self.bridge._last_err_text, "Invalid HWND")

    def test_real_dll_probe_invalid_pid_raises_and_records_error(self):
        with self.assertRaises(OSError) as cm:
            self.bridge.probe_refcount(999999, timeout_ms=200)
        msg = str(cm.exception)
        self.assertIn("0x80070490", msg)
        self.assertEqual(self.bridge.get_last_hr(), 0x80070490)
        self.assertEqual(self.bridge.get_last_hr(999999), 0x80070490)
        err = self.bridge.get_last_error(999999)
        self.assertTrue(err)
        self.assertEqual(self.bridge.get_last_error(), err)


if __name__ == "__main__":
    unittest.main()
