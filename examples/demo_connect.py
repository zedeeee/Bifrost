# -*- coding: utf-8 -*-
"""
Bifrost Python x64 最小测试 Demo
按 PID 获取目标 STA 进程的隔离 IDispatch COM 接口。

用法:
    python examples/demo_connect.py <PID> <MODULE_NAME> <FACTORY_SYMBOL> [--addrefed] [--probe] [--timeout 1500]

示例:
    python examples/demo_connect.py 12345 RealmCore.dll GetRealmSingleton
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
BINDING_DIR = ROOT_DIR / "bindings" / "python"
DEFAULT_DLL = ROOT_DIR / "build" / "Bifrost64.dll"

if str(BINDING_DIR) not in sys.path:
    sys.path.insert(0, str(BINDING_DIR))

import pythoncom  # noqa: E402
from bifrost import (  # noqa: E402
    BIFROST_FLAG_ADDREFED_PTR,
    BIFROST_FLAG_BORROWED_PTR,
    BifrostBridge,
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Bifrost Python x64 COM 桥接测试 Demo")
    parser.add_argument("pid", type=int, help="目标进程 PID")
    parser.add_argument("module_name", help="目标进程内导出工厂函数的模块名，例如 RealmCore.dll")
    parser.add_argument("factory_symbol", help="目标工厂导出符号名，例如 GetRealmSingleton")
    parser.add_argument("--dll", default=str(DEFAULT_DLL), help="Bifrost64.dll 路径")
    parser.add_argument("--timeout", type=int, default=1500, help="超时时间 (ms)")
    parser.add_argument("--addrefed", action="store_true", help="工厂返回已 AddRef 指针时启用 (默认 BORROWED)")
    parser.add_argument("--probe", action="store_true", help="连接前先探测引用计数契约")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if args.pid <= 0:
        print(f"[ERROR] 非法 PID: {args.pid}", file=sys.stderr)
        return 2
    if not os.path.isfile(args.dll):
        print(f"[ERROR] 找不到 Bifrost64.dll: {args.dll}", file=sys.stderr)
        return 2

    flags = BIFROST_FLAG_ADDREFED_PTR if args.addrefed else BIFROST_FLAG_BORROWED_PTR

    pythoncom.CoInitialize()
    try:
        bridge = BifrostBridge(
            module_name=args.module_name,
            factory_symbol=args.factory_symbol,
            flags=flags,
            dll_path=args.dll,
            timeout_ms=args.timeout,
        )

        if args.probe:
            r1, r2, r3, r4 = bridge.probe_refcount(args.pid, args.timeout)
            hint = "BORROWED" if r3 == r1 else ("ADDREFED" if r3 == r1 + 1 else "UNKNOWN")
            print(f"[PROBE] pid={args.pid} r1={r1} r2={r2} r3={r3} r4={r4} -> {hint}")

        proxy = bridge.connect_by_pid(args.pid, args.timeout)
        print(f"[OK] 成功获取 COM 接口: {proxy!r}")

        try:
            oleobj = proxy._oleobj_
            type_name = oleobj.GetTypeInfo(0).GetDocumentation(-1)[0]
            print(f"[INFO] TypeInfo: {type_name}")
        except Exception:
            print("[INFO] 目标 IDispatch 未暴露 TypeInfo，但代理对象可用")

        return 0
    except Exception as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1
    finally:
        pythoncom.CoUninitialize()


if __name__ == "__main__":
    raise SystemExit(main())
