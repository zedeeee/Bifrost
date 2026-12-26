# -*- coding: utf-8 -*-
# Copyright (c) 2026 zedeeee
# SPDX-License-Identifier: Apache-2.0
"""Live read-only multi-instance CATIA V5 test for the Python Bifrost binding.

Enumerates all visible CNEXT.exe instances, connects to each one without ever
modifying documents, and verifies:
  - probe_refcount + error-state clear
  - get_by_pid connect + cache hit
  - invalidate_pid + get_by_hwnd reconnect
  - cross-instance isolation when >= 2 instances exist
  - clear_dead() preserving live cache entries

Vendor-neutral: target DLL/symbol/flags come from CLI args, environment variables
(BIFROST_CATIA_MODULE / BIFROST_CATIA_SYMBOL / BIFROST_CATIA_FLAGS), or
examples/targets.local.ini. No proprietary DLL names or factory symbols are baked in.

Exit codes:
  0 = all live checks passed
  1 = one or more live checks failed
  2 = prerequisite/config error (missing target config, DLL, pywin32, or no CNEXT.exe)
"""

from __future__ import annotations

import argparse
import configparser
import ctypes
from ctypes import wintypes
import os
import sys
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
BINDING_DIR = ROOT_DIR / "bindings" / "python"
DEFAULT_DLL = ROOT_DIR / "build" / "Bifrost64.dll"
LOCAL_INI = ROOT_DIR / "examples" / "targets.local.ini"


def _load_target_ini(section: str = "catia") -> dict[str, str]:
    if not LOCAL_INI.is_file():
        return {}
    cp = configparser.ConfigParser(interpolation=None)
    cp.read(LOCAL_INI, encoding="utf-8-sig")
    if not cp.has_section(section):
        return {}
    return {k: v.strip() for k, v in cp.items(section)}


_INI_CFG = _load_target_ini("catia")

if str(BINDING_DIR) not in sys.path:
    sys.path.insert(0, str(BINDING_DIR))

from bifrost import (  # noqa: E402
    BIFROST_FLAG_ADDREFED_PTR,
    BIFROST_FLAG_BORROWED_PTR,
    BifrostBridge,
)

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.QueryFullProcessImageNameW.argtypes = [
    wintypes.HANDLE,
    wintypes.DWORD,
    wintypes.LPWSTR,
    ctypes.POINTER(wintypes.DWORD),
]
kernel32.QueryFullProcessImageNameW.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CloseHandle.restype = wintypes.BOOL

user32 = ctypes.WinDLL("user32", use_last_error=True)
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.IsWindowVisible.restype = wintypes.BOOL
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD
user32.GetWindowTextLengthW.argtypes = [wintypes.HWND]
user32.GetWindowTextLengthW.restype = ctypes.c_int
user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
user32.GetWindowTextW.restype = ctypes.c_int
user32.EnumWindows.restype = wintypes.BOOL
user32.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
user32.GetWindow.restype = wintypes.HWND
user32.GetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
user32.GetWindowLongPtrW.restype = ctypes.c_ssize_t

GW_OWNER = 4
GWL_EXSTYLE = -20
WS_EX_TOOLWINDOW = 0x80

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


class Reporter:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.skipped = 0

    def info(self, msg: str) -> None:
        print(f"[INFO] {msg}")

    def check(self, name: str, condition: bool, detail: str = "") -> bool:
        ok = bool(condition)
        suffix = f" - {detail}" if detail else ""
        print(f"[{'PASS' if ok else 'FAIL'}] {name}{suffix}")
        if ok:
            self.passed += 1
        else:
            self.failed += 1
        return ok

    def skip(self, msg: str) -> None:
        self.skipped += 1
        print(f"[INFO] SKIP: {msg}")

    def summary(self) -> None:
        print(f"[INFO] Summary: passed={self.passed} failed={self.failed} skipped={self.skipped}")
        if self.failed:
            print(f"[FAIL] {self.failed} live check(s) failed")
        else:
            print("[PASS] All live multi-instance checks passed")


def _get_process_basename(pid: int) -> str:
    h_proc = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h_proc:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(512)
        size = wintypes.DWORD(len(buf))
        if kernel32.QueryFullProcessImageNameW(h_proc, 0, buf, ctypes.byref(size)):
            return os.path.basename(buf.value)
        return ""
    finally:
        kernel32.CloseHandle(h_proc)


def _score_window(hwnd: int, title: str) -> int:
    score = 0
    if user32.GetWindow(hwnd, GW_OWNER) == 0:
        score += 50
    if (user32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0:
        score += 20
    if "catia" in title.lower():
        score += 20
    if title:
        score += 10
    return score


def find_cnext_instances() -> list[tuple[int, int, str]]:
    """Return visible CNEXT.exe instances as [(pid, hwnd, title), ...] sorted by PID.

    Prefers top-level main frame windows (no owner, not a tool window, titled
    with CATIA) over floating/owned document windows such as an open .stp file.
    """
    candidates: dict[int, list[tuple[int, int, str]]] = {}
    non_target_pids: set[int] = set()

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def enum_cb(hwnd: int, _lparam: int) -> bool:
        if not user32.IsWindowVisible(hwnd):
            return True
        pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        pid_val = pid.value
        if pid_val == 0:
            return True
        if pid_val in non_target_pids:
            return True
        if pid_val not in candidates:
            if _get_process_basename(pid_val).lower() != "cnext.exe":
                non_target_pids.add(pid_val)
                return True
        length = int(user32.GetWindowTextLengthW(hwnd))
        buf = ctypes.create_unicode_buffer(max(0, length) + 1)
        if length > 0:
            user32.GetWindowTextW(hwnd, buf, length + 1)
        title = buf.value
        candidates.setdefault(pid_val, []).append(
            (_score_window(int(hwnd), title), int(hwnd), title)
        )
        return True

    user32.EnumWindows(enum_cb, 0)
    results: list[tuple[int, int, str]] = []
    for pid, windows in sorted(candidates.items()):
        _score, hwnd, title = max(windows, key=lambda entry: entry[0])
        results.append((pid, hwnd, title))
    return results


def _parse_flags(value) -> int:
    if isinstance(value, int):
        return value
    text = str(value).strip().lower()
    if text in ("borrowed", "borrowed_ptr"):
        return BIFROST_FLAG_BORROWED_PTR
    if text in ("addrefed", "addrefed_ptr"):
        return BIFROST_FLAG_ADDREFED_PTR
    try:
        return int(text, 0)
    except ValueError:
        return BIFROST_FLAG_BORROWED_PTR


def parse_args(argv=None) -> argparse.Namespace:
    default_module = os.environ.get("BIFROST_CATIA_MODULE") or _INI_CFG.get("module", "")
    default_symbol = os.environ.get("BIFROST_CATIA_SYMBOL") or _INI_CFG.get("symbol", "")
    default_flags = os.environ.get("BIFROST_CATIA_FLAGS") or _INI_CFG.get("flags", "1")

    parser = argparse.ArgumentParser(
        description="Live read-only CATIA V5 multi-instance test for Bifrost (Python x64)"
    )
    parser.add_argument("--module", default=default_module, help="Target module DLL name")
    parser.add_argument("--symbol", default=default_symbol, help="Factory export symbol name")
    parser.add_argument(
        "--flags",
        default=default_flags,
        help="Bifrost flags: 1/borrowed (default) or 2/addrefed",
    )
    parser.add_argument("--dll", default=str(DEFAULT_DLL), help="Bifrost64.dll path")
    parser.add_argument("--timeout", type=int, default=1500, help="Connect timeout (ms)")
    parser.add_argument("--cooldown", type=int, default=2000, help="Failure cooldown (ms)")
    args = parser.parse_args(argv)
    args.flags = _parse_flags(args.flags)
    return args


def inspect_readonly(proxy) -> dict:
    """Read-only inspection of a CATIA.Application proxy; never modifies documents."""
    result = {
        "caption": "<unavailable>",
        "workbench": "<unavailable>",
        "doc_count": -1,
        "active_doc": "<none>",
    }
    try:
        result["caption"] = str(proxy.Caption)
    except Exception as exc:
        result["caption"] = f"<error: {exc}>"
    try:
        result["workbench"] = str(proxy.GetWorkbenchId())
    except Exception as exc:
        result["workbench"] = f"<error: {exc}>"
    try:
        result["doc_count"] = int(proxy.Documents.Count)
    except Exception:
        result["doc_count"] = -1
    if result["doc_count"] > 0:
        try:
            result["active_doc"] = str(proxy.ActiveDocument.Name)
        except Exception as exc:
            result["active_doc"] = f"<error: {exc}>"
    return result


def _format_inspection(pid: int, info: dict) -> str:
    return (
        f"PID={pid} | Workbench={info['workbench']} | Docs={info['doc_count']} | "
        f"ActiveDoc={info['active_doc']} | Caption={info['caption']}"
    )


def _refcount_hint(r1: int, r3: int) -> str:
    if r3 == r1:
        return "BORROWED"
    if r3 == r1 + 1:
        return "ADDREFED"
    return "UNKNOWN"


def _run_checks(args, reporter: Reporter, instances: list[tuple[int, int, str]], bridge: BifrostBridge) -> None:
    first_pid, first_hwnd, _first_title = instances[0]

    # 1. probe_refcount + error-state clear
    # Seed a stale global error via the public invalid-PID guard.
    bridge.get_by_pid(0)
    reporter.check(
        "seed_stale_error_before_probe",
        bridge.get_last_hr() == 0x80070057,
        f"hr=0x{bridge.get_last_hr():08X}",
    )
    try:
        r1, r2, r3, r4 = bridge.probe_refcount(first_pid, args.timeout)
        reporter.check(
            "probe_refcount_first_instance",
            True,
            f"PID={first_pid} r1={r1} r2={r2} r3={r3} r4={r4} hint={_refcount_hint(r1, r3)}",
        )
        reporter.check(
            "probe_refcount_clears_global_last_hr",
            bridge.get_last_hr() == 0,
            f"hr=0x{bridge.get_last_hr():08X}",
        )
        reporter.check(
            "probe_refcount_clears_per_pid_error",
            bridge.get_last_error(first_pid) == "" and bridge.get_last_hr(first_pid) == 0,
            f"hr=0x{bridge.get_last_hr(first_pid):08X} err={bridge.get_last_error(first_pid)!r}",
        )
    except OSError as exc:
        pid_hr = bridge.get_last_hr(first_pid)
        if pid_hr == 0x8007139F:
            reporter.check(
                "probe_refcount_first_instance",
                True,
                f"PID={first_pid} non-singleton per-call wrapper factory hr=0x{pid_hr:08X} ({exc})",
            )
            reporter.check(
                "probe_refcount_wrapper_sets_per_pid_error",
                bridge.get_last_error(first_pid) != "",
                f"PID={first_pid} hr=0x{pid_hr:08X} err={bridge.get_last_error(first_pid)!r}",
            )
        else:
            reporter.check(
                "probe_refcount_first_instance",
                False,
                f"PID={first_pid} hr=0x{pid_hr:08X}: {exc}",
            )
    except Exception as exc:
        reporter.check("probe_refcount_first_instance", False, f"PID={first_pid}: {exc}")

    # 2. get_by_pid connect & cache hit
    try:
        proxy1 = bridge.get_by_pid(first_pid, args.timeout)
        ok = reporter.check(
            "get_by_pid_connect",
            proxy1 is not None,
            f"PID={first_pid} hr=0x{bridge.get_last_hr():08X} err={bridge.get_last_error()!r}",
        )
        if ok:
            reporter.info(_format_inspection(first_pid, inspect_readonly(proxy1)))
            proxy1_again = bridge.get_by_pid(first_pid, args.timeout)
            reporter.check(
                "get_by_pid_cache_hit_same_proxy",
                proxy1_again is proxy1,
                f"PID={first_pid}",
            )
            reporter.check(
                "get_by_pid_cache_entry_under_pid",
                first_pid in bridge._cache and bridge._cache[first_pid]["proxy"] is proxy1,
                f"PID={first_pid}",
            )
            reporter.check(
                "get_by_pid_clears_error_state",
                bridge.get_last_hr(first_pid) == 0 and bridge.get_last_error(first_pid) == "",
                f"PID={first_pid}",
            )
    except Exception as exc:
        reporter.check("get_by_pid_connect", False, f"PID={first_pid}: {exc}")

    # 3. invalidate_pid + get_by_hwnd reconnect
    if first_hwnd:
        try:
            removed = bridge.invalidate_pid(first_pid)
            reporter.check(
                "invalidate_pid_removes_cached_entry",
                removed and first_pid not in bridge._cache,
                f"PID={first_pid} removed={removed}",
            )
            proxy_hwnd = bridge.get_by_hwnd(first_hwnd, args.timeout)
            ok = reporter.check(
                "get_by_hwnd_reconnect_after_invalidate",
                proxy_hwnd is not None,
                f"PID={first_pid} HWND=0x{first_hwnd:X} hr=0x{bridge.get_last_hr():08X}",
            )
            if ok:
                reporter.info(_format_inspection(first_pid, inspect_readonly(proxy_hwnd)))
                reporter.check(
                    "get_by_hwnd_cached_under_resolved_pid",
                    first_pid in bridge._cache and bridge._cache[first_pid]["proxy"] is proxy_hwnd,
                    f"PID={first_pid}",
                )
                reporter.check(
                    "get_by_pid_hits_hwnd_cached_proxy",
                    bridge.get_by_pid(first_pid, args.timeout) is proxy_hwnd,
                    f"PID={first_pid}",
                )
        except Exception as exc:
            reporter.check("get_by_hwnd_reconnect_after_invalidate", False, f"PID={first_pid}: {exc}")
    else:
        reporter.skip("get_by_hwnd reconnect (first instance has no HWND)")

    # 4. cross-instance isolation when >= 2 instances exist
    if len(instances) >= 2:
        pid_a = instances[0][0]
        pid_b = instances[1][0]
        try:
            proxy_a = bridge.get_by_pid(pid_a, args.timeout)
            proxy_b = bridge.get_by_pid(pid_b, args.timeout)
            ok = reporter.check(
                "cross_instance_both_connect",
                proxy_a is not None and proxy_b is not None,
                f"PID_A={pid_a} PID_B={pid_b}",
            )
            if ok:
                reporter.check(
                    "cross_instance_distinct_proxies",
                    proxy_a is not proxy_b,
                    f"PID_A={pid_a} PID_B={pid_b}",
                )
                reporter.check(
                    "cross_instance_distinct_cache_entries",
                    bridge._cache.get(pid_a, {}).get("proxy") is proxy_a
                    and bridge._cache.get(pid_b, {}).get("proxy") is proxy_b,
                    f"PID_A={pid_a} PID_B={pid_b}",
                )
                reporter.info(_format_inspection(pid_b, inspect_readonly(proxy_b)))
                removed_a = bridge.invalidate_pid(pid_a, clear_cooldown=True)
                reporter.check(
                    "cross_instance_invalidate_a_keeps_b",
                    removed_a
                    and pid_a not in bridge._cache
                    and pid_b in bridge._cache
                    and bridge._cache[pid_b]["proxy"] is proxy_b,
                    f"PID_A={pid_a} PID_B={pid_b}",
                )
                reporter.check(
                    "cross_instance_b_cache_hit",
                    bridge.get_by_pid(pid_b, args.timeout) is proxy_b,
                    f"PID_B={pid_b}",
                )
                proxy_a2 = bridge.get_by_pid(pid_a, args.timeout)
                reporter.check(
                    "cross_instance_a_reconnect",
                    proxy_a2 is not None,
                    f"PID_A={pid_a} hr=0x{bridge.get_last_hr():08X}",
                )
        except Exception as exc:
            reporter.check("cross_instance_checks", False, f"PID_A={pid_a} PID_B={pid_b}: {exc}")
    else:
        reporter.skip("cross-instance isolation requires >= 2 visible CNEXT.exe instances")

    # 5. clear_dead() preserving live entries across all visible instances
    try:
        live_proxies: dict[int, object] = {}
        connected_all = True
        for pid, _hwnd, _title in instances:
            proxy = bridge.get_by_pid(pid, args.timeout)
            if proxy is None:
                connected_all = False
                reporter.check(
                    f"live_connect_before_clear_dead_pid_{pid}",
                    False,
                    f"hr=0x{bridge.get_last_hr():08X} err={bridge.get_last_error()!r}",
                )
            else:
                live_proxies[pid] = proxy
        reporter.check(
            "all_instances_connected_before_clear_dead",
            connected_all and len(live_proxies) == len(instances),
            f"{len(live_proxies)}/{len(instances)}",
        )
        for pid, proxy in live_proxies.items():
            reporter.info(_format_inspection(pid, inspect_readonly(proxy)))

        dead_pid = 0x7FFFFFFE
        injected = False
        if dead_pid not in live_proxies and BifrostBridge.get_process_creation_time(dead_pid) == 0:
            bridge._cache[dead_pid] = {"proxy": object(), "ctime": 123456}
            bridge._fail_until[dead_pid] = {
                "until": bridge._now64() + 60000,
                "ctime": 123456,
                "hr": 0x80004005,
                "err": "synthetic dead entry",
            }
            bridge._last_err_by_pid[dead_pid] = {
                "hr": 0x80004005,
                "err": "synthetic dead entry",
                "ctime": 123456,
            }
            injected = True
            bridge.clear_dead()
            reporter.check(
                "clear_dead_evicts_dead_entries",
                dead_pid not in bridge._cache
                and dead_pid not in bridge._fail_until
                and dead_pid not in bridge._last_err_by_pid,
                f"dead_pid={dead_pid}",
            )
        else:
            bridge.clear_dead()
            reporter.skip("synthetic dead-entry eviction (no guaranteed-dead PID available)")

        reporter.check(
            "clear_dead_preserves_live_entries",
            all(
                pid in bridge._cache and bridge._cache[pid]["proxy"] is proxy
                for pid, proxy in live_proxies.items()
            ),
            f"live_pids={sorted(live_proxies)} injected={injected}",
        )
        reporter.check(
            "clear_dead_live_cache_hits_unchanged",
            bool(live_proxies)
            and all(
                bridge.get_by_pid(pid, args.timeout) is proxy
                for pid, proxy in live_proxies.items()
            ),
            f"live_pids={sorted(live_proxies)}",
        )
    except Exception as exc:
        reporter.check("clear_dead_checks", False, str(exc))


def main(argv=None) -> int:
    args = parse_args(argv)
    reporter = Reporter()

    if not args.module or not args.symbol:
        reporter.info(
            "Missing --module/--symbol (set BIFROST_CATIA_MODULE/BIFROST_CATIA_SYMBOL, "
            "CLI args, or examples/targets.local.ini)"
        )
        print("[INFO] Summary: skipped (missing target configuration)")
        return 2
    if not os.path.isfile(args.dll):
        reporter.info(f"Bifrost64.dll not found: {args.dll}")
        print("[INFO] Summary: skipped (missing Bifrost64.dll)")
        return 2

    try:
        import pythoncom
        import win32com.client  # noqa: F401
    except ImportError as exc:
        reporter.info(f"pywin32 (pythoncom/win32com) is required for live CATIA tests: {exc}")
        print("[INFO] Summary: skipped (pywin32 unavailable)")
        return 2

    try:
        instances = find_cnext_instances()
    except Exception as exc:
        reporter.info(f"Failed to enumerate CNEXT.exe instances: {exc}")
        print("[INFO] Summary: skipped (enumeration failed)")
        return 2
    if not instances:
        print("[SKIP] No visible CNEXT.exe instances found")
        return 0

    reporter.info(f"Found {len(instances)} visible CNEXT.exe instance(s)")
    for pid, hwnd, title in instances:
        reporter.info(f"Instance: PID={pid} HWND=0x{hwnd:X} Title={title!r}")

    try:
        pythoncom.CoInitialize()
    except Exception as exc:
        reporter.info(f"COM CoInitialize failed: {exc}")
        print("[INFO] Summary: skipped (COM initialization failed)")
        return 2

    bridge = None
    try:
        bridge = BifrostBridge(
            module_name=args.module,
            factory_symbol=args.symbol,
            flags=args.flags,
            dll_path=args.dll,
            timeout_ms=args.timeout,
            cooldown_ms=args.cooldown,
        )
        _run_checks(args, reporter, instances, bridge)
        reporter.summary()
        return 1 if reporter.failed else 0
    except Exception as exc:
        reporter.check("live_test_unexpected_exception", False, repr(exc))
        reporter.summary()
        return 1
    finally:
        if bridge is not None:
            try:
                bridge.close()
            except Exception:
                pass
        try:
            pythoncom.CoUninitialize()
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
