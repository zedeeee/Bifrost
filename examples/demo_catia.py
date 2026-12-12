# -*- coding: utf-8 -*-
"""
Bifrost CATIA V5 多实例隔离连接 Demo (Python x64)

自动枚举所有 CNEXT.exe 实例，按 PID 分别获取隔离的 CATIA.Application IDispatch 接口，
并读取各实例的 Caption / WorkbenchId / Documents.Count / ActiveDocument.Name。

为保持开源仓库厂商中立，不硬编码第三方专有 DLL 名称与未公开导出符号；请通过命令行参数或环境变量传入：
    BIFROST_CATIA_MODULE  目标进程内导出工厂函数的 DLL 名
    BIFROST_CATIA_SYMBOL  对应的导出符号名 (HRESULT (*)(IUnknown**))
    BIFROST_CATIA_FLAGS   1=BORROWED (默认), 2=ADDREFED

用法:
    python examples/demo_catia.py --module <DLL> --symbol <SYMBOL>
    python examples/demo_catia.py --module <DLL> --symbol <SYMBOL> --greet
    python examples/demo_catia.py --module <DLL> --symbol <SYMBOL> --pid 12345 --probe
"""

from __future__ import annotations

import argparse
import configparser
import ctypes
from ctypes import wintypes
import os
import sys
import threading
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
BINDING_DIR = ROOT_DIR / "bindings" / "python"
DEFAULT_DLL = ROOT_DIR / "build" / "Bifrost64.dll"
LOCAL_INI = Path(__file__).resolve().parent / "targets.local.ini"


def _load_target_ini(section: str = "catia") -> dict[str, str]:
    """从 examples/targets.local.ini 读取本地目标配置（不入库）。"""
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

import pythoncom  # noqa: E402
from bifrost import (  # noqa: E402
    BIFROST_FLAG_ADDREFED_PTR,
    BIFROST_FLAG_BORROWED_PTR,
    BifrostBridge,
)

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)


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


def find_cnext_instances() -> list[tuple[int, int, str]]:
    """枚举所有可见顶层窗口属于 CNEXT.exe 的实例，返回 [(pid, hwnd, title), ...]，按 PID 去重。"""
    results: dict[int, tuple[int, str]] = {}

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def enum_cb(hwnd: int, _lparam: int) -> bool:
        if not user32.IsWindowVisible(hwnd):
            return True
        pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        pid_val = pid.value
        if pid_val == 0 or pid_val in results:
            return True
        if _get_process_basename(pid_val).lower() != "cnext.exe":
            return True
        length = user32.GetWindowTextLengthW(hwnd)
        buf = ctypes.create_unicode_buffer(length + 1)
        user32.GetWindowTextW(hwnd, buf, length + 1)
        results[pid_val] = (hwnd, buf.value)
        return True

    user32.EnumWindows(enum_cb, 0)
    return [(pid, hwnd, title) for pid, (hwnd, title) in sorted(results.items())]


def parse_args() -> argparse.Namespace:
    default_module = os.environ.get("BIFROST_CATIA_MODULE") or _INI_CFG.get("module", "")
    default_symbol = os.environ.get("BIFROST_CATIA_SYMBOL") or _INI_CFG.get("symbol", "")
    default_flags = os.environ.get("BIFROST_CATIA_FLAGS") or _INI_CFG.get("flags", "1")

    parser = argparse.ArgumentParser(description="Bifrost CATIA V5 多实例隔离连接 Demo")
    parser.add_argument("--module", default=default_module, help="目标模块 DLL 名")
    parser.add_argument("--symbol", default=default_symbol, help="工厂导出符号名")
    parser.add_argument("--pid", type=int, default=0, help="仅连接指定 PID（默认枚举全部 CNEXT.exe）")
    parser.add_argument("--dll", default=str(DEFAULT_DLL), help="Bifrost64.dll 路径")
    parser.add_argument("--timeout", type=int, default=1500, help="超时时间 (ms)")
    parser.add_argument(
        "--addrefed",
        action="store_true",
        default=(default_flags == "2"),
        help="工厂返回已 AddRef 指针时启用 (默认 BORROWED)",
    )
    parser.add_argument("--probe", action="store_true", help="首次连接前探测引用计数契约")
    parser.add_argument("--cmd", default="", help="可选：连接成功后向该实例执行 StartCommand(<cmd>)")
    parser.add_argument("--greet", action="store_true", help="在每个 CATIA 实例内并发弹出 Bifrost 接入提示对话框")
    return parser.parse_args()


REALM_GREETINGS = [
    (
        "阿斯加德 (Asgard)",
        "海姆达尔已为你降下彩虹桥！\n"
        "全局 ROT 还在傻傻排队，Bifrost 已经精准锁死你的 STA 主线程。\n"
        "别慌，隔壁几个兄弟实例也各自独立，绝不串台。",
    ),
    (
        "米德加德 (Midgard)",
        "叮！彩虹桥二号航道已贯通！\n"
        "GetActiveObject 永远找不到你，但 Bifrost 连你藏在哪颗套间里都一清二楚。\n"
        "放轻松，这只是跨套间封送，不是来抢你草图约束的。",
    ),
    (
        "约顿海姆 (Jotunheim)",
        "九界分立，一桥贯通——三号分身正式入网！\n"
        "就算再多开六个 CNEXT.exe，彩虹桥照样按 PID 挨个点名。\n"
        "现在，你也是受 Bifrost 庇护的体面 COM 实例了。",
    ),
    (
        "华纳海姆 (Vanaheim)",
        "彩虹桥四号锚点就位！\n"
        "你的 IDispatch 代理已跨越套间边界安全送达。\n"
        "今日份多开不串线成就达成。",
    ),
    (
        "尼达维勒 (Nidavellir)",
        "矮人锻炉已点火，彩虹桥五号专线连通！\n"
        "该实例已由 Bifrost 独立接管，绝不和隔壁进程抢 ROT 席位。",
    ),
]


def _vbs_quote(text: str) -> str:
    parts = [f'"{line.replace(chr(34), chr(34) * 2)}"' for line in text.splitlines()]
    return " & vbCrLf & ".join(parts) if parts else '""'


def show_catia_greeting(pid: int, idx: int, catia) -> None:
    realm, banter = REALM_GREETINGS[idx % len(REALM_GREETINGS)]
    wb_id = "<未知>"
    doc_name = "<无打开文档>"
    try:
        wb_id = str(catia.GetWorkbenchId())
    except Exception:
        pass
    try:
        if int(catia.Documents.Count) > 0:
            doc_name = str(catia.ActiveDocument.Name)
    except Exception:
        pass

    title = f"Bifrost 彩虹桥已接入 · {realm}"
    body = (
        f"{banter}\n\n"
        f"────────────────────────\n"
        f"节点代号：{realm}\n"
        f"进程 PID：{pid}\n"
        f"当前工作台：{wb_id}\n"
        f"当前文档：{doc_name}"
    )

    vbs = (
        "Sub CATMain()\n"
        f"  MsgBox {_vbs_quote(body)}, 64, {_vbs_quote(title)}\n"
        "End Sub"
    )
    # 1 = CATVBScriptLanguage
    catia.SystemService.Evaluate(vbs, 1, "CATMain", ())


def inspect_catia_proxy(pid: int, catia, cmd_id: str = "") -> None:
    caption = "<unavailable>"
    wb_id = "<unavailable>"
    doc_count = -1
    active_doc = "<none>"

    try:
        caption = str(catia.Caption)
    except Exception as exc:
        caption = f"<error: {exc}>"

    try:
        wb_id = str(catia.GetWorkbenchId())
    except Exception as exc:
        wb_id = f"<error: {exc}>"

    try:
        doc_count = int(catia.Documents.Count)
    except Exception:
        doc_count = -1

    if doc_count > 0:
        try:
            active_doc = str(catia.ActiveDocument.Name)
        except Exception as exc:
            active_doc = f"<error: {exc}>"

    print(
        f"  [OK] PID={pid} | Workbench={wb_id} | Docs={doc_count} | "
        f"ActiveDoc={active_doc} | Caption={caption}"
    )

    if cmd_id:
        catia.StartCommand(cmd_id)
        print(f"       StartCommand({cmd_id!r}) 已发射")


def main() -> int:
    args = parse_args()

    if not args.module or not args.symbol:
        print(
            "[ERROR] 缺少 --module / --symbol。请复制 examples/targets.example.ini 为 examples/targets.local.ini 并填入目标符号，或通过环境变量/参数传入。",
            file=sys.stderr,
        )
        return 2
    if not os.path.isfile(args.dll):
        print(f"[ERROR] 找不到 Bifrost64.dll: {args.dll}", file=sys.stderr)
        return 2

    if args.pid > 0:
        targets = [(args.pid, 0, "<manual pid>")]
    else:
        targets = find_cnext_instances()
        if not targets:
            print("[INFO] 未检测到运行中的 CNEXT.exe 实例。")
            return 0

    print(f"[INFO] 发现 {len(targets)} 个 CNEXT.exe 实例:")
    for pid, hwnd, title in targets:
        print(f"  - PID={pid} HWND=0x{hwnd:X} Title={title!r}")

    flags = BIFROST_FLAG_ADDREFED_PTR if args.addrefed else BIFROST_FLAG_BORROWED_PTR

    if args.greet:
        handshake_lock = threading.Lock()
        errors: list[str] = []

        def worker(idx: int, pid: int) -> None:
            pythoncom.CoInitialize()
            try:
                with handshake_lock:
                    bridge = BifrostBridge(
                        module_name=args.module,
                        factory_symbol=args.symbol,
                        flags=flags,
                        dll_path=args.dll,
                        timeout_ms=args.timeout,
                    )
                    catia = bridge.connect_by_pid(pid, args.timeout)
                    inspect_catia_proxy(pid, catia, args.cmd)
                # 释放握手锁后再弹窗，三个 CATIA 实例将同时弹出各自独立的对话框
                show_catia_greeting(pid, idx, catia)
            except Exception as exc:
                errors.append(f"PID={pid}: {exc}")
                print(f"  [FAIL] PID={pid}: {exc}", file=sys.stderr)
            finally:
                pythoncom.CoUninitialize()

        threads = [
            threading.Thread(target=worker, args=(idx, pid), daemon=False)
            for idx, (pid, _hwnd, _title) in enumerate(targets)
        ]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        return 1 if errors else 0

    pythoncom.CoInitialize()
    failed = 0
    try:
        bridge = BifrostBridge(
            module_name=args.module,
            factory_symbol=args.symbol,
            flags=flags,
            dll_path=args.dll,
            timeout_ms=args.timeout,
        )

        for idx, (pid, _hwnd, _title) in enumerate(targets):
            if args.probe and idx == 0:
                try:
                    r1, r2, r3, r4 = bridge.probe_refcount(pid, args.timeout)
                    hint = "BORROWED" if r3 == r1 else ("ADDREFED" if r3 == r1 + 1 else "UNKNOWN")
                    print(f"[PROBE] PID={pid} r1={r1} r2={r2} r3={r3} r4={r4} -> 推荐 {hint}")
                except Exception as exc:
                    print(f"[PROBE FAIL] PID={pid}: {exc}", file=sys.stderr)

            try:
                catia = bridge.connect_by_pid(pid, args.timeout)
                inspect_catia_proxy(pid, catia, args.cmd)
            except Exception as exc:
                failed += 1
                print(f"  [FAIL] PID={pid}: {exc}", file=sys.stderr)

        return 1 if failed else 0
    finally:
        pythoncom.CoUninitialize()


if __name__ == "__main__":
    raise SystemExit(main())
